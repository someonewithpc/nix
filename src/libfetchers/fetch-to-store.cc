#include "nix/fetchers/fetch-to-store.hh"
#include "nix/fetchers/fetchers.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/util/environment-variables.hh"
#include "nix/store/globals.hh"
#include "nix/util/hash.hh"

#include <unordered_map>

#include <boost/unordered/concurrent_flat_map.hpp>

namespace nix {

struct SrcToStore
{
    boost::concurrent_flat_map<
        std::tuple<SourcePath, ContentAddressMethod::Raw, std::string>,
        std::tuple<StorePath, Hash, FetchMode>>
        cache;
};

ref<SrcToStore> fetchers::Settings::createSrcToStore()
{
    return make_ref<SrcToStore>();
}

fetchers::Cache::Key
makeSourcePathToHashCacheKey(std::string_view fingerprint, ContentAddressMethod method, const CanonPath & path)
{
    return fetchers::Cache::Key{
        "sourcePathToHash",
        {{"fingerprint", std::string(fingerprint)}, {"method", std::string{method.render()}}, {"path", path.abs()}}};
}

StorePath fetchToStore(
    const fetchers::Settings & settings,
    Store & store,
    const SourcePath & path,
    FetchMode mode,
    std::string_view name,
    ContentAddressMethod method,
    PathFilter * filter,
    RepairFlag repair)
{
    return fetchToStore2(settings, store, path, mode, name, method, filter, repair).first;
}

std::pair<StorePath, Hash> fetchToStore2(
    const fetchers::Settings & settings,
    Store & store,
    const SourcePath & path,
    FetchMode mode,
    std::string_view name,
    ContentAddressMethod method,
    PathFilter * filter,
    RepairFlag repair)
{
    auto srcToStoreKey = std::make_tuple(path, method.raw, std::string(name));

    if (!filter) {
        auto dstPathCached = getConcurrent(settings.srcToStore->cache, srcToStoreKey);
        if (dstPathCached && (mode == FetchMode::DryRun || std::get<2>(*dstPathCached) == FetchMode::Copy))
            return std::make_pair(std::get<0>(*dstPathCached), std::get<1>(*dstPathCached));
    }

    /* A filtered copy of a tree with a fingerprint is a function of the
       fingerprint and the filter's answers. Ask the filter once, in dump
       order, and look the copy up by those answers. A miss replays them,
       so the filter runs once either way */
    std::optional<fetchers::Cache::Key> filteredKey;
    std::unordered_map<std::string, bool> answers;
    PathFilter * userFilter = filter;
    PathFilter replay = [&](const std::string & p) {
        if (auto i = answers.find(p); i != answers.end())
            return i->second;
        return (*userFilter)(p);
    };
    if (filter && method == ContentAddressMethod::Raw::NixArchive && !nix::settings.warnLargePathThreshold) {
        auto [subpath, fingerprint] = path.accessor->getFingerprint(path.path);
        if (fingerprint) {
            HashSink manifest(HashAlgorithm::SHA256);
            PathFilter record = [&](const std::string & p) {
                bool include = (*userFilter)(p);
                answers.insert_or_assign(p, include);
                manifest << p << (include ? "1" : "0");
                return include;
            };
            path.accessor->walkFiltered(path.path, record);
            filteredKey = fetchers::Cache::Key{
                "filteredSourcePathToHash",
                {{"fingerprint", *fingerprint},
                 {"method", std::string{method.render()}},
                 {"path", subpath.abs()},
                 {"answers", manifest.finish().hash.to_string(HashFormat::Base16, false)}}};
            filter = &replay;

            if (auto res = settings.getCache()->lookup(*filteredKey); res && !repair) {
                auto hash = Hash::parseSRI(fetchers::getStrAttr(*res, "hash"));
                auto storePath =
                    store.makeFixedOutputPathFromCA(name, ContentAddressWithReferences::fromParts(method, hash, {}));
                bool valid = mode == FetchMode::DryRun || ({
                    store.addTempRoot(storePath);
                    store.isValidPath(storePath);
                });
                if (valid) {
                    Activity act(
                        *logger,
                        lvlChatty,
                        actFetchToStore,
                        fmt(mode == FetchMode::DryRun ? "hashing '%s'" : "copying '%s' to the store", path),
                        std::to_array<Logger::Field>({path.to_string(), (uint64_t) (mode == FetchMode::DryRun)}));
                    debug("filtered source path '%s' cache hit in '%s'", path, store.printStorePath(storePath));
                    act.result(resFetchToStore, store.printStorePath(storePath));
                    return {storePath, hash};
                }
            }
        }
    }

    std::optional<fetchers::Cache::Key> cacheKey;

    auto [subpath, fingerprint] = filter ? std::pair<CanonPath, std::optional<std::string>>{path.path, std::nullopt}
                                         : path.accessor->getFingerprint(path.path);

    if (fingerprint) {
        cacheKey = makeSourcePathToHashCacheKey(*fingerprint, method, subpath);
        if (auto res = settings.getCache()->lookup(*cacheKey)) {
            auto hash = Hash::parseSRI(fetchers::getStrAttr(*res, "hash"));
            auto storePath =
                store.makeFixedOutputPathFromCA(name, ContentAddressWithReferences::fromParts(method, hash, {}));

            auto valid = [&] {
                if (mode == FetchMode::DryRun)
                    return true;
                /* The store checks the path when it flushes its queue, and
                   copies the source then if the path is gone */
                if (!repair && store.queueSourceCheck(storePath, path, name, method))
                    return true;
                /* Add a temproot before the call to isValidPath to prevent accidental GC in case the
                   input is cached. Note that this must be done before to avoid races. */
                store.addTempRoot(storePath);
                return store.isValidPath(storePath);
            };

            if (valid()) {
                debug(
                    "source path '%s' cache hit in '%s' (hash '%s')",
                    path,
                    store.printStorePath(storePath),
                    hash.to_string(HashFormat::SRI, true));
                settings.srcToStore->cache.insert_or_assign(srcToStoreKey, std::make_tuple(storePath, hash, mode));
                return {storePath, hash};
            }
            debug("source path '%s' not in store", path);
        }
    } else {
        static auto barf = getEnv("_NIX_TEST_BARF_ON_UNCACHEABLE").value_or("") == "1";
        if (barf && !filter)
            throw Error("source path '%s' is uncacheable (filter=%d)", path, (bool) filter);
        debug("source path '%s' is uncacheable", path);
    }

    Activity act(
        *logger,
        lvlChatty,
        actFetchToStore,
        fmt(mode == FetchMode::DryRun ? "hashing '%s'" : "copying '%s' to the store", path),
        std::to_array<Logger::Field>({path.to_string(), (uint64_t) (mode == FetchMode::DryRun)}));

    auto filter2 = filter ? *filter : defaultPathFilter;

    auto [storePath, hash] =
        mode == FetchMode::DryRun
            ? [&]() {
                  // FIXME: we may have already computed this above.
                  auto [storePath, hash] =
                      store.computeStorePath(name, path, method, HashAlgorithm::SHA256, {}, filter2);
                  debug(
                      "hashed '%s' to '%s' (hash '%s')",
                      path,
                      store.printStorePath(storePath),
                      hash.to_string(HashFormat::SRI, true));
                  return std::make_pair(storePath, hash);
              }()
            : [&]() {
                  if (!repair)
                      if (auto queued = store.queueSourceCopy(name, path, method, filter2)) {
                          printMsg(
                              lvlChatty,
                              "copied source '%s' -> '%s' (hash '%s')",
                              path,
                              store.printStorePath(queued->first),
                              queued->second.to_string(HashFormat::SRI, true));
                          return *queued;
                      }
                  // FIXME: ideally addToStore() would return the hash
                  // right away (like computeStorePath()).
                  auto storePath = store.addToStore(name, path, method, HashAlgorithm::SHA256, {}, filter2, repair);
                  auto info = store.queryPathInfo(storePath);
                  assert(info->references.empty());
                  auto hash = method == ContentAddressMethod::Raw::NixArchive ? info->narHash : ({
                      if (!info->ca || info->ca->method != method)
                          throw Error("path '%s' lacks a CA field", store.printStorePath(storePath));
                      info->ca->hash;
                  });
                  printMsg(
                      lvlChatty,
                      "copied source '%s' -> '%s' (hash '%s')",
                      path,
                      store.printStorePath(storePath),
                      hash.to_string(HashFormat::SRI, true));
                  return std::make_pair(storePath, hash);
              }();

    act.result(resFetchToStore, store.printStorePath(storePath));

    if (cacheKey)
        settings.getCache()->upsert(*cacheKey, {{"hash", hash.to_string(HashFormat::SRI, true)}});
    if (filteredKey)
        settings.getCache()->upsert(*filteredKey, {{"hash", hash.to_string(HashFormat::SRI, true)}});

    if (!filter)
        settings.srcToStore->cache.insert_or_assign(srcToStoreKey, std::make_tuple(storePath, hash, mode));

    return {storePath, hash};
}

} // namespace nix
