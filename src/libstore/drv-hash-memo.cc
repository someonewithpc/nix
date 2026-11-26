#include "drv-hash-memo.hh"
#include "nix/store/globals.hh"
#include "nix/util/logging.hh"
#include "nix/util/strings.hh"

#include <sqlite3.h>

namespace nix {

using derivation::masked::MaskedHash;

static const char * drvHashMemoSchema = R"(
create table if not exists MaskedHashesV1 (
    path     text primary key not null,
    value    text not null,
    checksum text not null
) without rowid;
)";

static std::optional<std::string> encode(const MaskedHash & hash)
{
    return std::visit(
        overloaded{
            [](const MaskedHash::DrvHash & h) -> std::optional<std::string> {
                return "d " + h.to_string(HashFormat::Base16, true);
            },
            [](const MaskedHash::CaOutputHashes & hs) -> std::optional<std::string> {
                std::string s = "c";
                for (auto & [name, h] : hs) {
                    if (name.empty() || name.find_first_of(" =") != name.npos)
                        return std::nullopt;
                    s += " " + name + "=" + h.to_string(HashFormat::Base16, true);
                }
                return s;
            },
            [](const MaskedHash::DeferredDrv &) -> std::optional<std::string> { return "x"; },
        },
        hash.raw);
}

static std::optional<MaskedHash> decode(std::string_view s)
{
    try {
        if (s == "x")
            return MaskedHash{MaskedHash::DeferredDrv{}};
        if (s.starts_with("d "))
            return MaskedHash{Hash::parseAnyPrefixed(s.substr(2))};
        if (s.starts_with("c")) {
            MaskedHash::CaOutputHashes hs;
            for (auto & item : tokenizeString<std::vector<std::string>>(s.substr(1), " ")) {
                auto eq = item.find('=');
                if (eq == 0 || eq == item.npos)
                    return std::nullopt;
                hs.insert_or_assign(item.substr(0, eq), Hash::parseAnyPrefixed(item.substr(eq + 1)));
            }
            return MaskedHash{std::move(hs)};
        }
    } catch (Error &) {
    }
    return std::nullopt;
}

static std::string checksum(std::string_view key, std::string_view value)
{
    return hashString(HashAlgorithm::SHA256, std::string(key) + "\n" + std::string(value))
        .to_string(HashFormat::Base16, false)
        .substr(0, 16);
}

DrvHashMemo::DrvHashMemo(const StoreDirConfig & store, std::filesystem::path path)
    : store(store)
    , path(std::move(path))
{
}

DrvHashMemo::~DrvHashMemo()
{
    flushForgotten();
}

void DrvHashMemo::State::close()
{
    query.reset();
    insert.reset();
    remove.reset();
    db.reset();
}

void DrvHashMemo::prepare(State & state)
{
    auto & db = *state.db;
    /* Never make a store operation wait long on a cache. */
    sqlite3_busy_timeout(db, 1000);
    db.exec("pragma synchronous = off");
    if (settings.useSQLiteWAL)
        db.exec("pragma main.journal_mode = wal");
    db.exec(drvHashMemoSchema);
    state.query.emplace(db, "select value, checksum from MaskedHashesV1 where path = ?");
    state.insert.emplace(db, "insert or replace into MaskedHashesV1 (path, value, checksum) values (?, ?, ?)");
    state.remove.emplace(db, "delete from MaskedHashesV1 where path = ?");
}

bool DrvHashMemo::usable(State & state) noexcept
{
    if (state.failed)
        return false;
    if (state.opened)
        return true;
    state.opened = true;
    try {
        state.db.emplace(path, SQLite::Settings{.mode = SQLiteOpenMode::Normal, .useWAL = settings.useSQLiteWAL});
        prepare(state);
        return true;
    } catch (SQLiteError & e) {
        handleError(state, e);
    } catch (Error & e) {
        debug("not using the derivation hash memo %s: %s", PathFmt(path), e.message());
    }
    if (!state.query || !state.insert || !state.remove) {
        state.failed = true;
        state.close();
    }
    return !state.failed;
}

void DrvHashMemo::handleError(State & state, const SQLiteError & e) noexcept
{
    if (dynamic_cast<const SQLiteBusy *>(&e))
        return;
    int err = state.db ? sqlite3_errcode(*state.db) : SQLITE_ERROR;
    if ((err == SQLITE_CORRUPT || err == SQLITE_NOTADB) && !state.reset) {
        /* SQLite's documented way to empty a damaged database in place,
           which is safe with other processes that have it open. */
        state.reset = true;
        warn("resetting the derivation hash memo %s: %s", PathFmt(path), e.message());
        try {
            state.query.reset();
            state.insert.reset();
            state.remove.reset();
            auto & db = *state.db;
            sqlite3_db_config(db, SQLITE_DBCONFIG_RESET_DATABASE, 1, 0);
            int res = sqlite3_exec(db, "vacuum", 0, 0, 0);
            sqlite3_db_config(db, SQLITE_DBCONFIG_RESET_DATABASE, 0, 0);
            if (res != SQLITE_OK)
                SQLiteError::throw_(db, "resetting");
            prepare(state);
            return;
        } catch (Error & e2) {
            debug("cannot reset the derivation hash memo %s: %s", PathFmt(path), e2.message());
        }
    } else
        debug("not using the derivation hash memo %s: %s", PathFmt(path), e.message());
    state.failed = true;
    state.close();
}

std::optional<MaskedHash> DrvHashMemo::get(const StorePath & drvPath) noexcept
{
    auto state(_state.lock());
    if (!usable(*state))
        return std::nullopt;
    try {
        auto key = store.printStorePath(drvPath);
        auto use(state->query->use().apply(key));
        if (!use.next())
            return std::nullopt;
        auto value = use.getStr(0);
        if (use.getStr(1) != checksum(key, value))
            return std::nullopt;
        return decode(value);
    } catch (SQLiteError & e) {
        handleError(*state, e);
    } catch (...) {
    }
    return std::nullopt;
}

void DrvHashMemo::put(const StorePath & drvPath, const MaskedHash & hash) noexcept
{
    try {
        auto value = encode(hash);
        if (!value)
            return;
        auto key = store.printStorePath(drvPath);
        auto chk = checksum(key, *value);
        _state.lock()->pending.push_back({std::move(key), std::move(*value), std::move(chk)});
    } catch (...) {
    }
}

void DrvHashMemo::flush() noexcept
{
    auto state(_state.lock());
    auto pending = std::move(state->pending);
    state->pending.clear();
    if (pending.empty() || !usable(*state))
        return;
    try {
        SQLiteTxn txn(*state->db);
        for (auto & row : pending)
            state->insert->use().apply(row.path).apply(row.value).apply(row.checksum).exec();
        txn.commit();
    } catch (SQLiteError & e) {
        handleError(*state, e);
    } catch (...) {
    }
}

void DrvHashMemo::discard() noexcept
{
    _state.lock()->pending.clear();
}

void DrvHashMemo::forget(const StorePath & drvPath) noexcept
{
    try {
        auto state(_state.lock());
        state->forgotten.push_back(store.printStorePath(drvPath));
        if (state->forgotten.size() >= 1024)
            flushForgotten(*state);
    } catch (...) {
    }
}

void DrvHashMemo::flushForgotten() noexcept
{
    flushForgotten(*_state.lock());
}

void DrvHashMemo::flushForgotten(State & state) noexcept
{
    auto forgotten = std::move(state.forgotten);
    state.forgotten.clear();
    if (forgotten.empty() || !usable(state))
        return;
    try {
        SQLiteTxn txn(*state.db);
        for (auto & path : forgotten)
            state.remove->use().apply(path).exec();
        txn.commit();
    } catch (SQLiteError & e) {
        handleError(state, e);
    } catch (...) {
    }
}

} // namespace nix
