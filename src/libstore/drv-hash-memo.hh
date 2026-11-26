#pragma once
///@file

#include "nix/store/derivation/masked.hh"
#include "nix/store/sqlite.hh"
#include "nix/util/sync.hh"

#include <filesystem>

namespace nix {

/**
 * Masked hashes of derivations in a SQLite file next to a local store's
 * database, so that a new process (a daemon worker, for one) need not
 * read and hash the whole derivation closure again.
 *
 * Only a cache: a missing, unreadable, corrupt or busy file, a row that
 * fails its checksum or does not parse, all count as misses, and a
 * failed write loses the rows. Rows are keyed by the full derivation
 * path, which `PersistentHashes::put` guarantees to be the content
 * address of the derivation's text, so a row cannot go stale. Other
 * versions of the format use other tables.
 */
struct DrvHashMemo : derivation::masked::PersistentHashes
{
    DrvHashMemo(const StoreDirConfig & store, std::filesystem::path path);
    ~DrvHashMemo();

    std::optional<derivation::masked::MaskedHash> get(const StorePath & drvPath) noexcept override;
    void put(const StorePath & drvPath, const derivation::masked::MaskedHash & hash) noexcept override;
    void flush() noexcept override;
    void discard() noexcept override;

private:
    const StoreDirConfig & store;
    const std::filesystem::path path;

    struct State
    {
        bool opened = false;
        bool failed = false;
        bool reset = false;
        std::optional<SQLite> db;
        std::optional<SQLiteStmt> query, insert;
        struct Row
        {
            std::string path, value, checksum;
        };
        std::vector<Row> pending;

        void close();
    };

    Sync<State> _state;

    bool usable(State & state) noexcept;
    void prepare(State & state);
    void handleError(State & state, const SQLiteError & e) noexcept;
};

} // namespace nix
