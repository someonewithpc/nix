#include "nix/store/build.hh"
#include "nix/store/path.hh"
#include "nix/store/store-api.hh"
#include "nix/util/file-content-address.hh"
#include "nix/util/serialise.hh"
#include "nix/util/util.hh"
#include "nix/store/path-with-outputs.hh"
#include "nix/store/gc-store.hh"
#include "nix/store/remote-fs-accessor.hh"
#include "nix/store/build-result.hh"
#include "nix/store/remote-store.hh"
#include "nix/store/remote-store-connection.hh"
#include "nix/store/worker-protocol.hh"
#include "nix/store/worker-protocol-impl.hh"
#include "nix/util/archive.hh"
#include "nix/store/globals.hh"
#include "nix/store/derivations.hh"
#include "nix/util/pool.hh"
#include "nix/util/finally.hh"
#include "nix/util/logging.hh"
#include "nix/util/callback.hh"
#include "nix/store/filetransfer.hh"
#include "nix/util/signals.hh"
#include "nix/util/socket.hh"

#include <thread>
#include <variant>
#include <utility>

#ifndef _WIN32
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include <nlohmann/json.hpp>

namespace nix {

void RemoteStoreConfig::anchor() {}

/* TODO: Separate these store types into different files, give them better names */
RemoteStore::RemoteStore(const Config & config)
    : Store{config}
    , config{config}
    , connections(
          make_ref<Pool<Connection>>(
              std::max(1, config.maxConnections.get()),
              [this]() {
                  auto ahead = takeConnectionAhead();
                  auto conn = ahead ? ref(ahead) : openConnectionWrapper();
                  try {
                      if (ahead)
                          finishConnection(*conn);
                      else
                          initConnection(*conn);
                  } catch (...) {
                      failed = true;
                      throw;
                  }
                  /* Track the connection FD for shutdownConnections() */
                  connectionFds.lock()->insert(conn->from.fd);
                  return conn;
              },
              [this](const ref<Connection> & r) {
                  return r->to.good() && r->from.good()
                         && std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::steady_clock::now() - r->startTime)
                                    .count()
                                < this->config.maxConnectionAge;
              }))
{
}

struct RemoteStore::ConnectionAhead
{
    std::shared_ptr<Connection> conn;
    std::thread thread;
#ifndef _WIN32
    pid_t pid = getpid();
#endif

    ~ConnectionAhead()
    {
        if (!thread.joinable())
            return;
#ifndef _WIN32
        /* A forked child has no such thread to wait for. */
        if (getpid() != pid) {
            thread.detach();
            return;
        }
#endif
        thread.join();
    }
};

/* Set on the writer thread when the store it writes for is destroyed
   there, as it lets go of the last reference */
static thread_local bool writerStoreGone = false;

RemoteStore::~RemoteStore()
{
    if (derivationWriter.joinable()) {
        pendingDerivations.lock()->stopWriter = true;
        derivationWriterWake.notify_all();
        if (derivationWriter.get_id() == std::this_thread::get_id()) {
            writerStoreGone = true;
            derivationWriter.detach();
        } else
            derivationWriter.join();
    }
    /* Wait for the handshake rather than cut it off, which the daemon
       would log as an error */
    auto ahead = std::move(*connectionAhead.lock());
}

void RemoteStore::runDerivationWriter()
{
    while (true) {
        ActivityId activity;
        {
            auto pending(pendingDerivations.lock());
            pending.wait(derivationWriterWake, [&] {
                return pending->stopWriter || (pending->drvs.size() >= writerBatch && !pending->writerError);
            });
            if (pending->stopWriter)
                return;
            activity = pending->activity;
        }
        /* Keeps the store alive while its connections are in use */
        auto self = weak_from_this().lock();
        if (!self)
            return;
        setCurActivity(activity);
        try {
            flushDerivationWrites();
        } catch (...) {
            auto pending(pendingDerivations.lock());
            if (!pending->writerError)
                pending->writerError = std::current_exception();
            havePendingDerivations = true;
        }
        self.reset();
        if (writerStoreGone)
            return;
    }
}

void RemoteStore::anchor() {}

void RemoteStore::connectAhead(std::function<ref<Connection>()> open)
{
    if (failed || connections->count())
        return;
    auto ahead(connectionAhead.lock());
    if (*ahead)
        return;
    auto a = std::make_unique<ConnectionAhead>();
    a->thread = std::thread([&conn = a->conn, open = std::move(open)]() {
        try {
            conn = open();
        } catch (...) {
        }
    });
    *ahead = std::move(a);
}

std::shared_ptr<RemoteStore::Connection> RemoteStore::takeConnectionAhead()
{
    auto ahead = std::move(*connectionAhead.lock());
    if (!ahead)
        return nullptr;
    ahead->thread.join();
    return std::move(ahead->conn);
}

ref<RemoteStore::Connection> RemoteStore::openConnectionWrapper()
{
    if (failed) {
        checkInterrupt();
        /* Throw Interrupted instead of the following error to silence pesky
           warning messages that ThreadPool prints on shutdown if other threads
           failed. */
        throw Error("opening a connection to remote store '%s' previously failed", config.getHumanReadableURI());
    }
    try {
        return openConnection();
    } catch (...) {
        failed = true;
        throw;
    }
}

void RemoteStore::initConnection(Connection & conn)
{
    try {
        handshake(conn, config);
    } catch (Error & e) {
        throw Error("cannot open connection to remote store '%s': %s", config.getHumanReadableURI(), e.what());
    }
    finishConnection(conn);
}

void RemoteStore::handshake(Connection & conn, const StoreDirConfig & storeDir)
{
    /* Send the magic greeting, check for the reply. */
    conn.from.endOfFileError = "Nix daemon disconnected unexpectedly (maybe it crashed?)";

    StringSink saved;
    TeeSource tee(conn.from, saved);
    try {
        // The following features aren't in the `latest` constant because it is
        // shared with the daemon, which only adds the features under certain conditions.
        // Adding is easier than removing.
        auto localVersion = WorkerProto::latest;
        localVersion.features.insert(std::string{WorkerProto::featureDisableSetOptions});
        localVersion.features.insert(std::string{WorkerProto::featureAddToStoreScanning});
        localVersion.features.insert(std::string{WorkerProto::featureSubmitOutput});

        conn.protoVersion = WorkerProto::BasicClientConnection::handshake(conn.to, tee, localVersion);
        if (conn.protoVersion.number < WorkerProto::minimum.number)
            throw Error("the Nix daemon version is too old");
    } catch (SerialisationError & e) {
        /* In case the other side is waiting for our input, close
           it. */
        conn.closeWrite();
        {
            NullSink nullSink;
            tee.drainInto(nullSink);
        }
        throw Error("protocol mismatch, got '%s'", chomp(saved.s));
    }

    static_cast<WorkerProto::ClientHandshakeInfo &>(conn) = conn.postHandshake(storeDir);
}

void RemoteStore::finishConnection(Connection & conn)
{
    try {
        for (auto & feature : conn.protoVersion.features)
            debug("negotiated feature '%s'", feature);

        auto ex = conn.processStderrReturn();
        if (ex)
            std::rethrow_exception(ex);
    } catch (Error & e) {
        throw Error("cannot open connection to remote store '%s': %s", config.getHumanReadableURI(), e.what());
    }

    if (!conn.protoVersion.features.contains(WorkerProto::featureDisableSetOptions))
        setOptions(conn);
}

void RemoteStore::setOptions(Connection & conn)
{
    conn.to << WorkerProto::Op::SetOptions << settings.keepFailed << settings.getWorkerSettings().keepGoing
            << settings.getWorkerSettings().tryFallback << std::to_underlying(verbosity)
            << settings.getWorkerSettings().maxBuildJobs << settings.getWorkerSettings().maxSilentTime << true
            << std::to_underlying(settings.verboseBuild ? lvlError : lvlVomit) << 0 // obsolete log type
            << 0                                                                    /* obsolete print build trace */
            << settings.getLocalSettings().buildCores << settings.getWorkerSettings().useSubstitutes;

    std::map<std::string, nix::Config::SettingInfo> overrides;
    settings.getSettings(overrides, true); // libstore settings
    fileTransferSettings.getSettings(overrides, true);
    overrides.erase(settings.keepFailed.name);
    overrides.erase(settings.getWorkerSettings().keepGoing.name);
    overrides.erase(settings.getWorkerSettings().tryFallback.name);
    overrides.erase(settings.getWorkerSettings().maxBuildJobs.name);
    overrides.erase(settings.getWorkerSettings().maxSilentTime.name);
    overrides.erase(settings.getLocalSettings().buildCores.name);
    overrides.erase(settings.getWorkerSettings().useSubstitutes.name);
    overrides.erase(loggerSettings.showTrace.name);
    overrides.erase(experimentalFeatureSettings.experimentalFeatures.name);
    overrides.erase(settings.useXDGBaseDirectories.name);
    overrides.erase("plugin-files");
    conn.to << overrides.size();
    for (auto & i : overrides)
        conn.to << i.first << i.second.value;

    auto ex = conn.processStderrReturn();
    if (ex)
        std::rethrow_exception(ex);
}

RemoteStore::ConnectionHandle::~ConnectionHandle()
{
    if (!daemonException && std::uncaught_exceptions()) {
        handle.markBad();
        debug("closing daemon connection because of an exception");
    }
}

void RemoteStore::ConnectionHandle::processStderr(Sink * sink, Source * source, bool flush, bool block)
{
    handle->processStderr(&daemonException, sink, source, flush, block);
}

/**
 * Set by the operations that check their own paths against the queued
 * derivation writes, and need `getConnection` not to flush them all.
 */
static thread_local unsigned int pathsChecked = 0;

namespace {
struct PathsChecked
{
    PathsChecked()
    {
        ++pathsChecked;
    }

    ~PathsChecked()
    {
        --pathsChecked;
    }
};
} // namespace

RemoteStore::ConnectionHandle RemoteStore::getConnection()
{
    if (!pathsChecked)
        flushDerivationWrites();
    return ConnectionHandle(connections->get());
}

void RemoteStore::queueWrite(PendingDerivation && drv)
{
    {
        auto pending(pendingDerivations.lock());
        if (!pending->paths.insert(drv.path).second)
            return;
        pending->bytes += drv.contents.size();
        pending->drvs.push_back(std::move(drv));
        pending->activity = getCurActivity();
        havePendingDerivations = true;
        if (pending->drvs.size() >= writerBatch && !pending->flushing && !pending->writerError) {
            if (!derivationWriter.joinable()) {
                connections->incCapacity();
                derivationWriter = std::thread([this] { runDerivationWriter(); });
            }
            derivationWriterWake.notify_one();
        }
        if (pending->drvs.size() < 4096 && pending->bytes < 32 * 1024 * 1024)
            return;
    }

    flushDerivationWrites();
}

void RemoteStore::writeDerivationText(
    const StorePath & path, std::string_view contents, const StorePathSet & references, RepairFlag repair)
{
    if (repair) {
        flushDerivationWrites();
        Store::writeDerivationText(path, contents, references, repair);
        return;
    }

    queueWrite({.kind = PendingDerivation::Kind::Derivation, .path = path, .contents{contents}, .references = references});
}

StorePath RemoteStore::addTextToStore(
    std::string_view name, std::string_view contents, const StorePathSet & references, RepairFlag repair)
{
    bool canQueue = !repair && ({
        PathsChecked checked;
        getConnection()->protoVersion.number >= WorkerProto::Version::Number{1, 32};
    });
    if (!canQueue)
        return Store::addTextToStore(name, contents, references, repair);

    auto path = makeFixedOutputPathFromCA(
        name,
        TextInfo{
            .hash = hashString(HashAlgorithm::SHA256, contents),
            .references = references,
        });
    queueWrite({.kind = PendingDerivation::Kind::Text, .path = path, .contents{contents}, .references = references});
    return path;
}

bool RemoteStore::queueSourceCheck(
    const StorePath & path, const SourcePath & src, std::string_view name, ContentAddressMethod method)
{
    queueWrite({
        .kind = PendingDerivation::Kind::Source,
        .path = path,
        .contents{name},
        .source = src,
        .method = method,
    });
    return true;
}

std::optional<std::pair<StorePath, Hash>> RemoteStore::queueSourceCopy(
    std::string_view name, const SourcePath & src, ContentAddressMethod method, PathFilter & filter)
{
    if (method != ContentAddressMethod::Raw::NixArchive || ({
            PathsChecked checked;
            getConnection()->protoVersion.number < WorkerProto::Version::Number{1, 32};
        }))
        return std::nullopt;

    /* Larger sources are streamed to the daemon as before, which reads
       them again */
    struct Full
    {};

    struct LimitedSink : Sink
    {
        std::string s;

        void operator()(std::string_view data) override
        {
            if (s.size() + data.size() > 8 * 1024 * 1024)
                throw Full{};
            s.append(data);
        }
    };

    LimitedSink nar;
    try {
        src.dumpPath(nar, filter);
    } catch (Full &) {
        return std::nullopt;
    }

    auto hash = hashString(HashAlgorithm::SHA256, nar.s);
    auto path = makeFixedOutputPathFromCA(
        name,
        FixedOutputInfo{
            .method = FileIngestionMethod::NixArchive,
            .hash = hash,
            .references = {},
        });
    queueWrite({.kind = PendingDerivation::Kind::Nar, .path = path, .contents = std::move(nar.s)});
    return std::pair{path, hash};
}

void RemoteStore::addTextsToStore(const std::vector<const PendingDerivation *> & texts)
{
    if (texts.empty())
        return;

    std::vector<std::pair<ValidPathInfo, std::string>> infos;
    for (auto text : texts) {
        if (text->kind == PendingDerivation::Kind::Nar) {
            auto hash = hashString(HashAlgorithm::SHA256, text->contents);
            auto info = ValidPathInfo::makeFromCA(
                *this,
                text->path.name(),
                FixedOutputInfo{
                    .method = FileIngestionMethod::NixArchive,
                    .hash = hash,
                    .references = {},
                },
                hash);
            info.narSize = text->contents.size();
            assert(info.path == text->path);
            infos.emplace_back(std::move(info), text->contents);
            continue;
        }
        StringSink nar;
        dumpString(text->contents, nar);
        auto info = ValidPathInfo::makeFromCA(
            *this,
            text->path.name(),
            TextInfo{
                .hash = hashString(HashAlgorithm::SHA256, text->contents),
                .references = text->references,
            },
            hashString(HashAlgorithm::SHA256, nar.s));
        info.narSize = nar.s.size();
        assert(info.path == text->path);
        infos.emplace_back(std::move(info), std::move(nar.s));
    }

    try {
        auto conn(getConnection());
        conn->to << WorkerProto::Op::AddMultipleToStore << NoRepair << true;
        conn.withFramedSink([&](Sink & sink) {
            sink << infos.size();
            for (auto & [info, nar] : infos) {
                WorkerProto::Serialise<ValidPathInfo>::write(
                    *this,
                    WorkerProto::WriteConn{
                        .to = sink,
                        .version = {.number = {.major = 1, .minor = 16}},
                    },
                    info);
                sink(nar);
            }
        });
    } catch (Error &) {
        /* Find the failing write with the operation an unqueued write
           sends, so that the error is the one it gives */
        for (auto text : texts) {
            StringSource s{text->contents};
            bool nar = text->kind == PendingDerivation::Kind::Nar;
            addToStoreFromDump(
                s,
                text->path.name(),
                nar ? FileSerialisationMethod::NixArchive : FileSerialisationMethod::Flat,
                nar ? ContentAddressMethod::Raw::NixArchive : ContentAddressMethod::Raw::Text,
                HashAlgorithm::SHA256,
                text->references,
                NoRepair);
        }
    }

    for (auto text : texts)
        invalidatePathInfoCacheFor(text->path);
}

void RemoteStore::copyQueuedSource(const PendingDerivation & src)
{
    auto & source = *src.source;
    debug("source path '%s' not in store", source);
    Activity act(
        *logger,
        lvlChatty,
        actFetchToStore,
        fmt("copying '%s' to the store", source),
        std::to_array<Logger::Field>({source.to_string(), (uint64_t) 0}));
    auto path = Store::addToStore(src.contents, source, src.method, HashAlgorithm::SHA256, {}, defaultPathFilter, NoRepair);
    act.result(resFetchToStore, printStorePath(path));
    if (path != src.path)
        throw Error(
            "source path '%s' was cached as '%s', but its contents give '%s'",
            source,
            printStorePath(src.path),
            printStorePath(path));
}

bool RemoteStore::hasPendingDerivation(const StorePathSet & paths)
{
    if (!havePendingDerivations)
        return false;
    auto pending(pendingDerivations.lock());
    if (pending->flushing)
        return true;
    for (auto & path : paths)
        if (pending->paths.contains(path))
            return true;
    return false;
}

void RemoteStore::flushDerivationWrites(const StorePath & path)
{
    if (hasPendingDerivation({path}))
        flushDerivationWrites();
}

void RemoteStore::flushDerivationWrites()
{
    /* The flush itself uses connections. */
    static thread_local RemoteStore * flushing = nullptr;

    if (!havePendingDerivations || flushing == this)
        return;

    std::lock_guard lock(flushDerivationsMutex);

    flushing = this;
    PendingDerivations batch;
    {
        auto pending(pendingDerivations.lock());
        if (auto e = std::exchange(pending->writerError, nullptr)) {
            flushing = nullptr;
            std::rethrow_exception(e);
        }
        batch.drvs = std::move(pending->drvs);
        batch.paths = std::move(pending->paths);
        pending->drvs.clear();
        pending->paths.clear();
        pending->bytes = 0;
        pending->flushing = true;
    }
    Finally done([&] {
        flushing = nullptr;
        auto pending(pendingDerivations.lock());
        pending->flushing = false;
        if (pending->drvs.empty() && !pending->writerError)
            havePendingDerivations = false;
    });

    if (batch.drvs.empty())
        return;

    /* What `Store::writeDerivationText` does for each, in the same
       order, but with one round trip for all the temp roots and a few
       for the validity checks. These are `IsValidPath` sent without
       waiting for each answer, rather than `QueryValidPaths`, which a
       daemon serving a builder refuses. Chunks keep the answers from
       filling the socket buffer before we read them. */
    addTempRoots(batch.paths);

    /* Text files and source copies the store has are left out too: the
       daemon would drop them, as the temp roots keep them valid */
    StorePathSet toCheck;
    for (auto & drv : batch.drvs)
        toCheck.insert(drv.path);

    StorePathSet valid;
    {
        auto conn(getConnection());
        auto it = toCheck.begin();
        while (it != toCheck.end()) {
            std::vector<StorePath> chunk;
            for (; it != toCheck.end() && chunk.size() < 1024; ++it) {
                conn->to << WorkerProto::Op::IsValidPath;
                WorkerProto::write(*this, *conn, *it);
                chunk.push_back(*it);
            }
            for (auto & path : chunk) {
                conn.processStderr();
                if (readInt(conn->from))
                    valid.insert(path);
            }
        }
    }

    /* In queue order, since a write may reference an earlier one */
    std::vector<const PendingDerivation *> texts;
    for (auto & drv : batch.drvs) {
        if (valid.contains(drv.path)) {
            if (drv.kind == PendingDerivation::Kind::Text || drv.kind == PendingDerivation::Kind::Nar)
                invalidatePathInfoCacheFor(drv.path);
            continue;
        }
        if (drv.kind == PendingDerivation::Kind::Text || drv.kind == PendingDerivation::Kind::Nar) {
            texts.push_back(&drv);
            continue;
        }
        addTextsToStore(texts);
        texts.clear();
        if (drv.kind == PendingDerivation::Kind::Source) {
            copyQueuedSource(drv);
            continue;
        }
        StringSource s{drv.contents};
        auto path2 = addToStoreFromDump(
            s,
            drv.path.name(),
            FileSerialisationMethod::Flat,
            ContentAddressMethod::Raw::Text,
            HashAlgorithm::SHA256,
            drv.references,
            NoRepair);
        assert(path2 == drv.path);
    }
    addTextsToStore(texts);
}

void RemoteStore::setOptions()
{
    setOptions(*(getConnection().handle));
}

bool RemoteStore::isValidPathUncached(const StorePath & path)
{
    flushDerivationWrites(path);
    PathsChecked checked;
    auto conn(getConnection());
    conn->to << WorkerProto::Op::IsValidPath;
    WorkerProto::write(*this, *conn, path);
    conn.processStderr();
    return readInt(conn->from);
}

StorePathSet RemoteStore::queryValidPaths(const StorePathSet & paths, SubstituteFlag maybeSubstitute)
{
    if (hasPendingDerivation(paths))
        flushDerivationWrites();
    PathsChecked checked;
    auto conn(getConnection());
    return conn->queryValidPaths(*this, &conn.daemonException, paths, maybeSubstitute);
}

StorePathSet RemoteStore::queryAllValidPaths()
{
    auto conn(getConnection());
    conn->to << WorkerProto::Op::QueryAllValidPaths;
    conn.processStderr();
    return WorkerProto::Serialise<StorePathSet>::read(*this, *conn);
}

StorePathSet RemoteStore::querySubstitutablePaths(const StorePathSet & paths)
{
    auto conn(getConnection());
    conn->to << WorkerProto::Op::QuerySubstitutablePaths;
    WorkerProto::write(*this, *conn, paths);
    conn.processStderr();
    return WorkerProto::Serialise<StorePathSet>::read(*this, *conn);
}

void RemoteStore::querySubstitutablePathInfos(const StorePathCAMap & pathsMap, SubstitutablePathInfos & infos)
{
    if (pathsMap.empty())
        return;

    auto conn(getConnection());

    conn->to << WorkerProto::Op::QuerySubstitutablePathInfos;
    if (conn->protoVersion.number < WorkerProto::Version::Number{1, 22}) {
        StorePathSet paths;
        for (auto & path : pathsMap)
            paths.insert(path.first);
        WorkerProto::write(*this, *conn, paths);
    } else
        WorkerProto::write(*this, *conn, pathsMap);
    conn.processStderr();
    size_t count = readNum<size_t>(conn->from);
    for (size_t n = 0; n < count; n++) {
        SubstitutablePathInfo & info(infos[WorkerProto::Serialise<StorePath>::read(*this, *conn)]);
        info.deriver = WorkerProto::Serialise<std::optional<StorePath>>::read(*this, *conn);
        info.references = WorkerProto::Serialise<StorePathSet>::read(*this, *conn);
        info.downloadSize = readLongLong(conn->from);
        info.narSize = readLongLong(conn->from);
    }
}

void RemoteStore::queryPathInfoUncached(
    const StorePath & path, Callback<std::shared_ptr<const ValidPathInfo>> callback) noexcept
{
    try {
        flushDerivationWrites(path);
        PathsChecked checked;
        auto info = ({
            auto conn(getConnection());
            conn->queryPathInfo(*this, &conn.daemonException, path);
        });
        if (!info)
            callback(nullptr);
        else
            callback(std::make_shared<ValidPathInfo>(StorePath{path}, *info));
    } catch (...) {
        callback.rethrow();
    }
}

void RemoteStore::queryReferrers(const StorePath & path, StorePathSet & referrers)
{
    auto conn(getConnection());
    conn->to << WorkerProto::Op::QueryReferrers;
    WorkerProto::write(*this, *conn, path);
    conn.processStderr();
    for (auto & i : WorkerProto::Serialise<StorePathSet>::read(*this, *conn))
        referrers.insert(i);
}

StorePathSet RemoteStore::queryValidDerivers(const StorePath & path)
{
    auto conn(getConnection());
    conn->to << WorkerProto::Op::QueryValidDerivers;
    WorkerProto::write(*this, *conn, path);
    conn.processStderr();
    return WorkerProto::Serialise<StorePathSet>::read(*this, *conn);
}

StorePathSet RemoteStore::queryDerivationOutputs(const StorePath & path)
{
    if (WorkerProto::Version::Number::fromWire(getProtocol()) >= WorkerProto::Version::Number{1, 22}) {
        return Store::queryDerivationOutputs(path);
    }
    auto conn(getConnection());
    conn->to << WorkerProto::Op::QueryDerivationOutputs;
    WorkerProto::write(*this, *conn, path);
    conn.processStderr();
    return WorkerProto::Serialise<StorePathSet>::read(*this, *conn);
}

std::map<std::string, std::optional<StorePath>>
RemoteStore::queryPartialDerivationOutputMap(const StorePath & path, Store * evalStore_)
{
    if (WorkerProto::Version::Number::fromWire(getProtocol()) >= WorkerProto::Version::Number{1, 22}) {
        if (!evalStore_) {
            auto conn(getConnection());
            conn->to << WorkerProto::Op::QueryDerivationOutputMap;
            WorkerProto::write(*this, *conn, path);
            conn.processStderr();
            return WorkerProto::Serialise<std::map<std::string, std::optional<StorePath>>>::read(*this, *conn);
        } else {
            auto & evalStore = *evalStore_;
            auto outputs = evalStore.queryStaticPartialDerivationOutputMap(path);
            // union with the first branch overriding the statically-known ones
            // when non-`std::nullopt`.
            for (auto && [outputName, optPath] : queryPartialDerivationOutputMap(path, nullptr)) {
                if (optPath)
                    outputs.insert_or_assign(std::move(outputName), std::move(optPath));
                else
                    outputs.insert({std::move(outputName), std::nullopt});
            }
            return outputs;
        }
    } else {
        auto & evalStore = evalStore_ ? *evalStore_ : *this;
        // Fallback for old daemon versions.
        // For floating-CA derivations (and their co-dependencies) this is an
        // under-approximation as it only returns the paths that can be inferred
        // from the derivation itself (and not the ones that are known because
        // the have been built), but as old stores don't handle floating-CA
        // derivations this shouldn't matter
        return evalStore.queryStaticPartialDerivationOutputMap(path);
    }
}

std::optional<StorePath> RemoteStore::queryPathFromHashPart(const std::string & hashPart)
{
    auto conn(getConnection());
    conn->to << WorkerProto::Op::QueryPathFromHashPart << hashPart;
    conn.processStderr();
    return WorkerProto::Serialise<std::optional<StorePath>>::read(*this, *conn);
}

ref<const ValidPathInfo> RemoteStore::addCAToStore(
    Source & dump,
    std::string_view name,
    ContentAddressMethod caMethod,
    HashAlgorithm hashAlgo,
    const StorePathSet & references,
    RepairFlag repair)
{
    if (hasPendingDerivation(references))
        flushDerivationWrites();
    PathsChecked checked;
    std::optional<ConnectionHandle> conn_(getConnection());
    auto & conn = *conn_;

    if (conn->protoVersion >= WorkerProto::Version{.number = {1, 25}}) {

        conn->to << WorkerProto::Op::AddToStore << name << caMethod.renderWithAlgo(hashAlgo);
        WorkerProto::write(*this, *conn, references);
        conn->to << repair;

        // The dump source may invoke the store, so we need to make some room.
        connections->incCapacity();
        {
            Finally cleanup([&]() { connections->decCapacity(); });
            conn.withFramedSink([&](Sink & sink) { dump.drainInto(sink); });
        }

        return make_ref<ValidPathInfo>(WorkerProto::Serialise<ValidPathInfo>::read(*this, *conn));
    } else {
        if (repair)
            throw Error("repairing is not supported when building through the Nix daemon protocol < 1.25");

        switch (caMethod.raw) {
        case ContentAddressMethod::Raw::Text: {
            if (hashAlgo != HashAlgorithm::SHA256)
                throw UnimplementedError(
                    "When adding text-hashed data called '%s', only SHA-256 is supported but '%s' was given",
                    name,
                    printHashAlgo(hashAlgo));
            std::string s = dump.drain();
            conn->to << WorkerProto::Op::AddTextToStore << name << s;
            WorkerProto::write(*this, *conn, references);
            conn.processStderr();
            break;
        }
        case ContentAddressMethod::Raw::Flat:
        case ContentAddressMethod::Raw::NixArchive:
        case ContentAddressMethod::Raw::Git:
        default: {
            auto fim = caMethod.getFileIngestionMethod();
            conn->to << WorkerProto::Op::AddToStore << name
                     << ((hashAlgo == HashAlgorithm::SHA256 && fim == FileIngestionMethod::NixArchive)
                             ? 0
                             : 1) /* backwards compatibility hack */
                     << (fim == FileIngestionMethod::NixArchive ? 1 : 0) << printHashAlgo(hashAlgo);

            try {
                conn->to.written = 0;
                connections->incCapacity();
                {
                    Finally cleanup([&]() { connections->decCapacity(); });
                    if (fim == FileIngestionMethod::NixArchive) {
                        dump.drainInto(conn->to);
                    } else {
                        std::string contents = dump.drain();
                        dumpString(contents, conn->to);
                    }
                }
                conn.processStderr();
            } catch (SystemError & e) {
                /* Daemon closed while we were sending the path. Probably OOM
                  or I/O error. */
                if (e.is(std::errc::broken_pipe))
                    try {
                        conn.processStderr();
                    } catch (EndOfFile & e) {
                    }
                throw;
            }
            break;
        }
        }
        auto path = WorkerProto::Serialise<StorePath>::read(*this, *conn);
        // Release our connection to prevent a deadlock in queryPathInfo().
        conn_.reset();
        return queryPathInfo(path);
    }
}

StorePath RemoteStore::addToStoreFromDump(
    Source & dump,
    std::string_view name,
    FileSerialisationMethod dumpMethod,
    ContentAddressMethod hashMethod,
    HashAlgorithm hashAlgo,
    const StorePathSet & references,
    RepairFlag repair)
{
    if (hashMethod.getFileSerialisationMethod() != dumpMethod)
        unsupported("RemoteStore::addToStoreFromDump doesn't support this `dumpMethod` `hashMethod` combination");
    auto storePath = addCAToStore(dump, name, hashMethod, hashAlgo, references, repair)->path;
    invalidatePathInfoCacheFor(storePath);
    return storePath;
}

void RemoteStore::addToStore(const ValidPathInfo & info, Source & source, RepairFlag repair, CheckSigsFlag checkSigs)
{
    auto conn(getConnection());

    conn->to << WorkerProto::Op::AddToStoreNar;
    WorkerProto::write(*this, *conn, info.path);
    WorkerProto::write(*this, *conn, info.deriver);
    conn->to << info.narHash.to_string(HashFormat::Base16, false);
    WorkerProto::write(*this, *conn, info.references);
    conn->to << info.registrationTime << info.narSize << info.ultimate;
    WorkerProto::write(*this, *conn, info.sigs);
    conn->to << renderContentAddress(info.ca) << repair << !checkSigs;

    if (conn->protoVersion >= WorkerProto::Version{.number = {1, 23}}) {
        conn.withFramedSink([&](Sink & sink) { copyNAR(source, sink); });
    } else if (conn->protoVersion >= WorkerProto::Version{.number = {1, 21}}) {
        conn.processStderr(0, &source);
    } else {
        copyNAR(source, conn->to);
        conn.processStderr(0, nullptr);
    }
}

void RemoteStore::addMultipleToStore(
    PathsSource && pathsToCopy, Activity & act, RepairFlag repair, CheckSigsFlag checkSigs)
{
    if (getConnection()->protoVersion.number < WorkerProto::Version::Number{1, 32}) {
        Store::addMultipleToStore(std::move(pathsToCopy), act, repair, checkSigs);
        return;
    }

    auto conn(getConnection());

    // `addMultipleToStore` is single threaded
    size_t bytesExpected = 0;
    for (auto & [pathInfo, _] : pathsToCopy) {
        bytesExpected += pathInfo.narSize;
    }
    act.setExpected(actCopyPath, bytesExpected);

    auto source = sinkToSource([&](Sink & sink) {
        size_t nrTotal = pathsToCopy.size();
        sink << nrTotal;
        // Reverse, so we can release memory at the original start
        std::reverse(pathsToCopy.begin(), pathsToCopy.end());
        while (!pathsToCopy.empty()) {
            act.progress(nrTotal - pathsToCopy.size(), nrTotal, size_t(1), size_t(0));

            auto & [pathInfo, pathSource] = pathsToCopy.back();
            WorkerProto::Serialise<ValidPathInfo>::write(
                *this,
                WorkerProto::WriteConn{
                    .to = sink,
                    .version = {.number = {.major = 1, .minor = 16}},
                },
                pathInfo);
            pathSource->drainInto(sink);
            pathsToCopy.pop_back();
        }
    });

    conn->to << WorkerProto::Op::AddMultipleToStore << repair << !checkSigs;
    conn.withFramedSink([&](Sink & sink) { source->drainInto(sink); });
}

void RemoteStore::registerDrvOutputUnchecked(const Realisation & info)
{
    auto conn(getConnection());
    conn->to << WorkerProto::Op::RegisterDrvOutput;
    WorkerProto::write(*this, *conn, info);
    conn.processStderr();
}

void RemoteStore::submitOutput(const SingleDerivedPath & path, const OutputName & output)
{
    auto conn(getConnection());
    if (!conn->protoVersion.features.contains(WorkerProto::featureSubmitOutput))
        throw Error(
            "the daemon does not support SubmitOutput, perhaps this is not in a derivation with the `builder-rpc-v0` feature?");

    conn->to << WorkerProto::Op::SubmitOutput;
    WorkerProto::Serialise<SingleDerivedPath>::write(*this, *conn, path);
    conn->to << output;
    conn.processStderr();
    readInt(conn->from);
}

ref<const ValidPathInfo> RemoteStore::addToStoreScanning(
    Source & dump,
    std::string_view name,
    FileSerialisationMethod dumpMethod,
    ContentAddressMethod hashMethod,
    HashAlgorithm hashAlgo)
{
    if (hashMethod.getFileSerialisationMethod() != dumpMethod)
        unsupported("RemoteStore::addToStoreScanning doesn't support this `dumpMethod` `hashMethod` combination");

    auto conn(getConnection());
    if (!conn->protoVersion.features.contains(WorkerProto::featureAddToStoreScanning))
        throw Error("the daemon does not support AddToStoreScanning, perhaps this is not in a recursive-nix builder?");

    conn->to << WorkerProto::Op::AddToStoreScanning << name << hashMethod.renderWithAlgo(hashAlgo);

    // The dump source may invoke the store, so we need to make some room.
    connections->incCapacity();
    {
        Finally cleanup([&]() { connections->decCapacity(); });
        conn.withFramedSink([&](Sink & sink) { dump.drainInto(sink); });
    }

    return make_ref<ValidPathInfo>(WorkerProto::Serialise<ValidPathInfo>::read(*this, *conn));
}

void RemoteStore::queryRealisationUncached(
    const DrvOutput & id, Callback<std::shared_ptr<const UnkeyedRealisation>> callback) noexcept
{
    try {
        auto conn(getConnection());

        if (!conn->protoVersion.features.contains(WorkerProto::featureRealisationWithPath)) {
            warn(
                "the daemon is missing the '%s' protocol feature, needed to support content-addressing derivations",
                WorkerProto::featureRealisationWithPath);
            return callback(nullptr);
        }

        conn->to << WorkerProto::Op::QueryRealisation;
        WorkerProto::write(*this, *conn, id);
        conn.processStderr();

        callback([&]() -> std::shared_ptr<const UnkeyedRealisation> {
            auto realisation = WorkerProto::Serialise<std::optional<UnkeyedRealisation>>::read(*this, *conn);
            if (!realisation)
                return nullptr;
            return std::make_shared<const UnkeyedRealisation>(*realisation);
        }());
    } catch (...) {
        return callback.rethrow();
    }
}

struct RemoteBuilder : Builder
{
    ref<RemoteStore> store;
    std::shared_ptr<Store> evalStore;

    RemoteBuilder(ref<RemoteStore> store, std::shared_ptr<Store> evalStore)
        : store(store)
        , evalStore(std::move(evalStore))
    {
    }

private:

    void copyDrvsFromEvalStore(const std::vector<DerivedPath> & paths);

public:

    void buildPaths(const std::vector<DerivedPath> & drvPaths, BuildMode buildMode) override;

    std::vector<KeyedBuildResult>
    buildPathsWithResults(const std::vector<DerivedPath> & paths, BuildMode buildMode) override;

    BuildResult buildDerivation(const StorePath & drvPath, const BasicDerivation & drv, BuildMode buildMode) override;

    void ensurePath(const StorePath & path) override;

    /**
     * The default instance would schedule the work on the client side, but
     * for consistency with `buildPaths` and `buildDerivation` it should happen
     * on the remote side.
     *
     * We make this fail for now so we can add implement this properly later
     * without it being a breaking change.
     */
    void repairPath(const StorePath & path) override;
};

void RemoteBuilder::copyDrvsFromEvalStore(const std::vector<DerivedPath> & paths)
{
    if (evalStore && evalStore.get() != &*store) {
        /* The remote doesn't have a way to access evalStore, so copy
           the .drvs. */
        RealisedPath::Set drvPaths;
        for (const auto & i : paths) {
            std::visit(
                overloaded{
                    [&](const DerivedPath::Opaque & bp) {
                        // Do nothing, path is hopefully there already
                    },
                    [&](const DerivedPath::Built & bp) { drvPaths.insert(bp.drvPath->getBaseStorePath()); },
                },
                i.raw());
        }
        copyClosure(*evalStore, *store, drvPaths);
    }
}

void RemoteBuilder::buildPaths(const std::vector<DerivedPath> & drvPaths, BuildMode buildMode)
{
    copyDrvsFromEvalStore(drvPaths);
    auto conn(store->getConnection());
    conn->to << WorkerProto::Op::BuildPaths;
    WorkerProto::write(*store, *conn, drvPaths);
    conn->to << buildMode;
    conn.processStderr();
    readInt(conn->from);
}

std::vector<KeyedBuildResult>
RemoteBuilder::buildPathsWithResults(const std::vector<DerivedPath> & paths, BuildMode buildMode)
{
    copyDrvsFromEvalStore(paths);

    std::optional<RemoteStore::ConnectionHandle> conn_(store->getConnection());
    auto & conn = *conn_;

    if (conn->protoVersion >= WorkerProto::Version{.number = {1, 34}}) {
        conn->to << WorkerProto::Op::BuildPathsWithResults;
        WorkerProto::write(*store, *conn, paths);
        conn->to << buildMode;
        conn.processStderr();
        return WorkerProto::Serialise<std::vector<KeyedBuildResult>>::read(*store, *conn);
    } else {
        // Avoid deadlock.
        conn_.reset();

        // Note: this throws an exception if a build/substitution
        // fails, but meh.
        buildPaths(paths, buildMode);

        std::vector<KeyedBuildResult> results;

        for (auto & path : paths) {
            std::visit(
                overloaded{
                    [&](const DerivedPath::Opaque & bo) {
                        results.push_back(
                            KeyedBuildResult{
                                {.inner{BuildResult::Success{
                                    .status = BuildResult::Success::Substituted,
                                }}},
                                /* .path = */ bo,
                            });
                    },
                    [&](const DerivedPath::Built & bfd) {
                        BuildResult::Success success{
                            .status = BuildResult::Success::Built,
                        };

                        OutputPathMap outputs;
                        auto drvPath = resolveDerivedPath(*store, *bfd.drvPath);
                        auto built = resolveDerivedPath(*store, bfd);
                        for (auto & [output, outputPath] : built) {
                            auto outputId = DrvOutput{drvPath, output};
                            if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations)) {
                                auto realisation = store->queryRealisation(outputId);
                                if (!realisation)
                                    throw MissingRealisation(*store, outputId);
                                success.builtOutputs.emplace(output, *realisation);
                            } else {
                                success.builtOutputs.emplace(
                                    output,
                                    UnkeyedRealisation{
                                        .outPath = outputPath,
                                    });
                            }
                        }

                        results.push_back(
                            KeyedBuildResult{
                                {.inner = std::move(success)},
                                /* .path = */ bfd,
                            });
                    }},
                path.raw());
        }

        return results;
    }
}

BuildResult RemoteBuilder::buildDerivation(const StorePath & drvPath, const BasicDerivation & drv, BuildMode buildMode)
{
    auto conn(store->getConnection());
    conn->putBuildDerivationRequest(*store, &conn.daemonException, drvPath, drv, buildMode);
    conn.processStderr();
    return WorkerProto::Serialise<BuildResult>::read(*store, *conn);
}

void RemoteBuilder::ensurePath(const StorePath & path)
{
    auto conn(store->getConnection());
    conn->to << WorkerProto::Op::EnsurePath;
    WorkerProto::write(*store, *conn, path);
    conn.processStderr();
    readInt(conn->from);
}

void RemoteBuilder::repairPath(const StorePath & path)
{
    throw Unsupported("operation 'repairPath' is not supported by store '%s'", store->config.getHumanReadableURI());
}

ref<Builder> RemoteStore::getBuilder(std::shared_ptr<Store> evalStore)
{
    return make_ref<RemoteBuilder>(
        ref<RemoteStore>(std::dynamic_pointer_cast<RemoteStore>(shared_from_this())), std::move(evalStore));
}

void RemoteStore::addTempRoots(const StorePathSet & paths)
{
    if (paths.empty())
        return;

    /* A temp root needs no store object behind it. */
    PathsChecked checked;
    auto conn(getConnection());

    if (conn->protoVersion.features.contains(WorkerProto::featureAddTempRoots)) {
        StorePathSet newPaths;
        for (auto & path : paths)
            if (!conn->tempRootsPinned.get(path))
                newPaths.insert(path);

        if (newPaths.empty())
            return;

        conn->to << WorkerProto::Op::AddTempRoots;
        WorkerProto::write(*this, *conn, newPaths);
        conn.processStderr();
        readInt(conn->from);

        for (auto & path : newPaths)
            conn->tempRootsPinned.upsert(path, true);
    }
    /* Note: there is no fallback for old daemons to prevent performance regressions. */
}

Roots RemoteStore::findRoots(bool censor)
{
    auto conn(getConnection());
    conn->to << WorkerProto::Op::FindRoots;
    conn.processStderr();
    size_t count = readNum<size_t>(conn->from);
    Roots result;
    while (count--) {
        std::string link = readString(conn->from);
        result[WorkerProto::Serialise<StorePath>::read(*this, *conn)].emplace(link);
    }
    return result;
}

void RemoteStore::collectGarbage(const GCOptions & options, GCResults & results)
{
    auto conn(getConnection());

    bool supportsDeleteSpecificReferrers =
        conn->protoVersion.features.contains(WorkerProto::featureDeleteDeadSpecificReferrers);

    if (supportsDeleteSpecificReferrers) {
        conn->to << WorkerProto::Op::CollectGarbage;
        WorkerProto::write(*this, *conn, options.action);
        WorkerProto::write(*this, *conn, options.pathsToDelete);
    } else {
        auto paths = std::visit(
            overloaded{
                [&](const GCOptions::SpecificPaths & paths) {
                    if (options.action != GCOptions::gcDeleteSpecific)
                        throw Error(
                            "Your daemon version is too old to support garbage collecting a specific set of paths");
                    if (paths.deleteReferrers)
                        throw Error("Your daemon version is too old to support deleting referrers.");
                    return paths.paths;
                },
                [](const GCOptions::WholeStore & _) { return StorePathSet{}; },
            },
            options.pathsToDelete);
        conn->to << WorkerProto::Op::CollectGarbage;
        WorkerProto::write(*this, *conn, options.action);
        WorkerProto::write(*this, *conn, paths);
    }

    conn->to << options.ignoreLiveness
             << options.maxFreed
             /* removed options */
             << 0 << 0 << 0;

    conn.processStderr();

    results.paths = readStrings<StringSet>(conn->from);
    results.bytesFreed = readLongLong(conn->from);
    readLongLong(conn->from); // obsolete

    clearPathInfoCache();
}

void RemoteStore::optimiseStore()
{
    auto conn(getConnection());
    conn->to << WorkerProto::Op::OptimiseStore;
    conn.processStderr();
    readInt(conn->from);
}

bool RemoteStore::verifyStore(bool checkContents, RepairFlag repair)
{
    auto conn(getConnection());
    conn->to << WorkerProto::Op::VerifyStore << checkContents << repair;
    conn.processStderr();
    return readInt(conn->from);
}

void RemoteStore::addSignatures(const StorePath & storePath, const std::set<Signature> & sigs)
{
    auto conn(getConnection());
    conn->to << WorkerProto::Op::AddSignatures;
    WorkerProto::write(*this, *conn, storePath);
    WorkerProto::write(*this, *conn, sigs);
    conn.processStderr();
    readInt(conn->from);
}

MissingPaths RemoteStore::queryMissing(const std::vector<DerivedPath> & targets)
{
    {
        auto conn(getConnection());
        if (conn->protoVersion.number < WorkerProto::Version::Number{1, 19})
            // Don't hold the connection handle in the fallback case
            // to prevent a deadlock.
            goto fallback;
        conn->to << WorkerProto::Op::QueryMissing;
        WorkerProto::write(*this, *conn, targets);
        conn.processStderr();
        MissingPaths res;
        res.willBuild = WorkerProto::Serialise<StorePathSet>::read(*this, *conn);
        res.willSubstitute = WorkerProto::Serialise<StorePathSet>::read(*this, *conn);
        res.unknown = WorkerProto::Serialise<StorePathSet>::read(*this, *conn);
        conn->from >> res.downloadSize >> res.narSize;
        return res;
    }

fallback:
    return Store::queryMissing(targets);
}

void RemoteStore::addBuildLog(const StorePath & drvPath, std::string_view log)
{
    auto conn(getConnection());
    conn->to << WorkerProto::Op::AddBuildLog << drvPath.to_string();
    StringSource source(log);
    conn.withFramedSink([&](Sink & sink) { source.drainInto(sink); });
    readInt(conn->from);
}

std::optional<std::string> RemoteStore::getVersion()
{
    auto conn(getConnection());
    return conn->daemonNixVersion;
}

void RemoteStore::connect()
{
    auto conn(getConnection());
}

unsigned int RemoteStore::getProtocol()
{
    auto conn(connections->get());
    return conn->protoVersion.number.toWire();
}

std::optional<TrustedFlag> RemoteStore::isTrustedClient()
{
    auto conn(getConnection());
    return conn->remoteTrustsUs;
}

void RemoteStore::flushBadConnections()
{
    connections->flushBad();
}

void RemoteStore::shutdownConnections()
{
    auto fds = connectionFds.lock();
    for (auto fd : *fds) {
        /* Use shutdown() instead of close() to signal EOF to any blocking
           reads/writes without actually closing the FD (which would cause
           issues if the connection is still in use). This breaks circular
           waits when the client disconnects during long-running operations. */
        ::shutdown(toSocket(fd), SHUT_RDWR);
    }
}

void RemoteStore::narFromPath(const StorePath & path, Sink & sink)
{
    auto conn(getConnection());
    conn->narFromPath(*this, &conn.daemonException, path, [&](Source & source) { copyNAR(conn->from, sink); });
}

ref<RemoteFSAccessor> RemoteStore::getRemoteFSAccessor(bool requireValidPath)
{
    return make_ref<RemoteFSAccessor>(ref<Store>(shared_from_this()), requireValidPath);
}

ref<SourceAccessor> RemoteStore::getFSAccessor(bool requireValidPath)
{
    return getRemoteFSAccessor(requireValidPath);
}

std::shared_ptr<SourceAccessor> RemoteStore::getFSAccessor(const StorePath & path, bool requireValidPath)
{
    return getRemoteFSAccessor(requireValidPath)->accessObject(path);
}

void RemoteStore::ConnectionHandle::withFramedSink(fun<void(Sink & sink)> sendData)
{
    (*this)->to.flush();

    {
        FramedSink sink((*this)->to, [&]() {
            /* Periodically process stderr messages and exceptions
               from the daemon. */
            processStderr(nullptr, nullptr, false, false);
        });
        sendData(sink);
        sink.flush();
    }

    processStderr(nullptr, nullptr, false);
}

} // namespace nix
