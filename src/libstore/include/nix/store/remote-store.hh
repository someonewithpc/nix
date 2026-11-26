#pragma once
///@file

#include <limits>
#include <set>
#include <functional>
#include <memory>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <string>
#include <thread>

#include "nix/store/store-api.hh"
#include "nix/store/submit-store.hh"
#include "nix/util/sync.hh"
#include "nix/util/file-descriptor.hh"
#include "nix/store/gc-store.hh"
#include "nix/store/log-store.hh"

namespace nix {

class Pipe;
class Pid;
struct FdSink;
struct FdSource;
template<typename T>
class Pool;
class RemoteFSAccessor;

struct RemoteStoreConfig : virtual StoreConfig
{
private:
    void anchor() override;

public:
    RemoteStoreConfig(const Params & params, FilePathType pathType)
        : StoreConfig(params, pathType)
    {
    }

    Setting<int> maxConnections{
        this, 1, "max-connections", "Maximum number of concurrent connections to the Nix daemon."};

    Setting<unsigned int> maxConnectionAge{
        this,
        std::numeric_limits<unsigned int>::max(),
        "max-connection-age",
        "Maximum age of a connection before it is closed."};
};

/**
 * \todo RemoteStore is a misnomer - should be something like
 * DaemonStore.
 */
struct RemoteStore : public virtual Store, public virtual GcStore, public virtual LogStore, public virtual SubmitStore
{
private:
    void anchor() override;

public:
    using Config = RemoteStoreConfig;

    const Config & config;

    RemoteStore(const Config & config);

    ~RemoteStore();

    /* Implementations of abstract store API methods. */

    bool isValidPathUncached(const StorePath & path) override;

    StorePathSet queryValidPaths(const StorePathSet & paths, SubstituteFlag maybeSubstitute = NoSubstitute) override;

    StorePathSet queryAllValidPaths() override;

    void queryPathInfoUncached(
        const StorePath & path, Callback<std::shared_ptr<const ValidPathInfo>> callback) noexcept override;

    void queryReferrers(const StorePath & path, StorePathSet & referrers) override;

    StorePathSet queryValidDerivers(const StorePath & path) override;

    StorePathSet queryDerivationOutputs(const StorePath & path) override;

    std::map<std::string, std::optional<StorePath>>
    queryPartialDerivationOutputMap(const StorePath & path, Store * evalStore = nullptr) override;
    std::optional<StorePath> queryPathFromHashPart(const std::string & hashPart) override;

    StorePathSet querySubstitutablePaths(const StorePathSet & paths) override;

    void querySubstitutablePathInfos(const StorePathCAMap & paths, SubstitutablePathInfos & infos) override;

    /**
     * Add a content-addressable store path. `dump` will be drained.
     */
    ref<const ValidPathInfo> addCAToStore(
        Source & dump,
        std::string_view name,
        ContentAddressMethod caMethod,
        HashAlgorithm hashAlgo,
        const StorePathSet & references,
        RepairFlag repair);

    /**
     * Add a content-addressable store path. `dump` will be drained.
     */
    StorePath addToStoreFromDump(
        Source & dump,
        std::string_view name,
        FileSerialisationMethod dumpMethod = FileSerialisationMethod::NixArchive,
        ContentAddressMethod hashMethod = FileIngestionMethod::NixArchive,
        HashAlgorithm hashAlgo = HashAlgorithm::SHA256,
        const StorePathSet & references = StorePathSet(),
        RepairFlag repair = NoRepair) override;

    void addToStore(const ValidPathInfo & info, Source & nar, RepairFlag repair, CheckSigsFlag checkSigs) override;

    void
    addMultipleToStore(PathsSource && pathsToCopy, Activity & act, RepairFlag repair, CheckSigsFlag checkSigs) override;

    void registerDrvOutputUnchecked(const Realisation & info) override;

    void submitOutput(const SingleDerivedPath & path, const OutputName & output) override;

    ref<const ValidPathInfo> addToStoreScanning(
        Source & dump,
        std::string_view name,
        FileSerialisationMethod dumpMethod,
        ContentAddressMethod hashMethod,
        HashAlgorithm hashAlgo) override;

    void queryRealisationUncached(
        const DrvOutput &, Callback<std::shared_ptr<const UnkeyedRealisation>> callback) noexcept override;

    ref<Builder> getBuilder(std::shared_ptr<Store> evalStore) override;

    void addTempRoots(const StorePathSet & paths) override;

    /**
     * Queues the write. The queue is sent in a few round trips (temp
     * roots, a validity check, the missing derivations in order) when it
     * grows large, before an operation on a queued path, and before any
     * operation that could read one without naming it.
     */
    void writeDerivationText(
        const StorePath & path,
        std::string_view contents,
        const StorePathSet & references,
        RepairFlag repair = NoRepair) override;

    /**
     * Queued like `writeDerivationText`, and sent with the other text
     * files of the queue in one `AddMultipleToStore`, which like
     * `AddToStore` sends the contents even when the path is valid.
     */
    StorePath addTextToStore(
        std::string_view name,
        std::string_view contents,
        const StorePathSet & references,
        RepairFlag repair = NoRepair) override;

    bool queueSourceCheck(
        const StorePath & path, const SourcePath & src, std::string_view name, ContentAddressMethod method) override;

    /**
     * Dumps `src` now, and sends it with the queue's text files when it
     * is small.
     */
    std::optional<std::pair<StorePath, Hash>> queueSourceCopy(
        std::string_view name, const SourcePath & src, ContentAddressMethod method, PathFilter & filter) override;

    void flushDerivationWrites() override;

    void flushDerivationWrites(const StorePath & path) override;

    Roots findRoots(bool censor) override;

    void collectGarbage(const GCOptions & options, GCResults & results) override;

    void deleteBuildTraces(const std::set<DrvOutput> & keys) override
    {
        // TODO support this in the protocol someday
        unsupported("deleteBuildTraces");
    };

    void optimiseStore() override;

    bool verifyStore(bool checkContents, RepairFlag repair) override;

    void addSignatures(const StorePath & storePath, const std::set<Signature> & sigs) override;

    MissingPaths queryMissing(const std::vector<DerivedPath> & targets) override;

    void addBuildLog(const StorePath & drvPath, std::string_view log) override;

    std::optional<std::string> getVersion() override;

    void connect() override;

    unsigned int getProtocol() override;

    std::optional<TrustedFlag> isTrustedClient() override;

    void flushBadConnections();

    /**
     * Shutdown all connections (both idle and in-use) to break any blocking I/O.
     * This is called on interrupt to allow graceful termination when the client
     * disconnects during a long-running operation.
     */
    void shutdownConnections();

    struct Connection;

    ref<Connection> openConnectionWrapper();

protected:

    virtual ref<Connection> openConnection() = 0;

    void initConnection(Connection & conn);

    /**
     * The part of `initConnection()` that needs nothing but the
     * connection, so it can run on another thread.
     */
    static void handshake(Connection & conn, const StoreDirConfig & storeDir);

    /**
     * The rest of `initConnection()` after `handshake()`.
     */
    void finishConnection(Connection & conn);

    /**
     * Run `open` on a helper thread, unless a connection has already
     * been opened. `open` must not use this store. The pool takes the
     * connection it returns as its first one, or opens one as usual if
     * `open` failed.
     */
    void connectAhead(std::function<ref<Connection>()> open);

    ref<Pool<Connection>> connections;

    virtual void setOptions(Connection & conn);

    void setOptions() override;

    struct ConnectionHandle;

    ConnectionHandle getConnection();

    friend struct ConnectionHandle;

    virtual ref<SourceAccessor> getFSAccessor(bool requireValidPath = true) override;

    virtual std::shared_ptr<SourceAccessor>
    getFSAccessor(const StorePath & path, bool requireValidPath = true) override;

    virtual void narFromPath(const StorePath & path, Sink & sink) override;

private:

    /**
     * Same as the default implementation of `RemoteStore::getFSAccessor`, but with a more preceise return type.
     */
    ref<RemoteFSAccessor> getRemoteFSAccessor(bool requireValidPath = true);

    std::atomic_bool failed{false};

    struct PendingDerivation
    {
        enum class Kind {
            Derivation,
            Text,
            /**
             * A source copy, with its NAR in `contents`. Sent like text
             * files
             */
            Nar,
            /**
             * A source path to check, and copy from `source` if missing.
             * `contents` is its name
             */
            Source,
        };

        Kind kind;
        StorePath path;
        std::string contents;
        StorePathSet references;
        std::optional<SourcePath> source = {};
        ContentAddressMethod method = ContentAddressMethod::Raw::Text;
    };

    void queueWrite(PendingDerivation && drv);

    void addTextsToStore(const std::vector<const PendingDerivation *> & texts);

    void copyQueuedSource(const PendingDerivation & src);

    struct PendingDerivations
    {
        std::vector<PendingDerivation> drvs;
        StorePathSet paths;
        size_t bytes = 0;
        /**
         * A batch taken out of `drvs` is being written.
         */
        bool flushing = false;

        /**
         * What the writer thread's last flush threw, for the next flush
         * to rethrow
         */
        std::exception_ptr writerError;

        /**
         * The activity of the last thread that queued a write, for the
         * writer thread to log under
         */
        ActivityId activity = 0;

        bool stopWriter = false;
    };

    /**
     * Whether `paths` has a queued write, or one being written.
     */
    bool hasPendingDerivation(const StorePathSet & paths);

    Sync<PendingDerivations> pendingDerivations;

    /**
     * Set while `pendingDerivations` is not empty or being flushed, so
     * that other threads wait for the flush before using a connection.
     */
    std::atomic_bool havePendingDerivations{false};

    std::mutex flushDerivationsMutex;

    /**
     * Flushes the queue once it holds `writerBatch` entries, so that the
     * daemon's work overlaps with evaluation. It has a connection of its
     * own on top of `max-connections`
     */
    std::thread derivationWriter;

    std::condition_variable derivationWriterWake;

    static constexpr size_t writerBatch = 512;

    void runDerivationWriter();

    /**
     * Track all active connection file descriptors (both idle and in-use).
     * Used by shutdownConnections() to break blocking I/O on interrupt.
     */
    Sync<std::set<Descriptor>> connectionFds;

    struct ConnectionAhead;

    Sync<std::unique_ptr<ConnectionAhead>> connectionAhead;

    std::shared_ptr<Connection> takeConnectionAhead();

    friend struct RemoteBuilder;
};

} // namespace nix
