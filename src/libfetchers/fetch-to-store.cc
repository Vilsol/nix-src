#include "nix/fetchers/fetch-to-store.hh"
#include "nix/fetchers/fetchers.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/store/async-path-writer.hh"
#include "nix/store/globals.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/logging.hh"

#include <boost/unordered/concurrent_flat_map.hpp>

namespace nix {

struct SrcToStore
{
    /* Note: the key identifies the source accessor by its number
       rather than by a reference to it, since the cache must not
       keep accessors (and thus the stores they may refer to) alive:
       it's owned by the global `fetchSettings`, so it's never
       destroyed. */
    boost::concurrent_flat_map<
        std::tuple<size_t, CanonPath, ContentAddressMethod::Raw, std::string>,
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
    RepairFlag repair,
    AsyncPathWriter * writer)
{
    return fetchToStore2(settings, store, path, mode, name, method, filter, repair, writer).first;
}

/**
 * Add a path whose hash is not known, but only send it to the store if
 * it isn't there yet, which it usually is.
 */
static std::pair<StorePath, Hash> addIfMissing(
    Store & store, const SourcePath & path, std::string_view name, PathFilter & filter, AsyncPathWriter * writer)
{
    /* Bigger ones are read again rather than kept in memory. */
    constexpr size_t maxSize = 4 * 1024 * 1024;

    constexpr auto method = ContentAddressMethod::Raw::NixArchive;

    /* The filter may print something, so don't call it twice. */
    std::unordered_map<std::string, bool> filtered;
    PathFilter filterOnce = [&](const std::string & p) {
        auto i = filtered.find(p);
        return i != filtered.end() ? i->second : filtered.emplace(p, filter(p)).first->second;
    };

    std::string nar;
    HashSink hashSink{HashAlgorithm::SHA256};
    LambdaSink sink([&](std::string_view data) {
        hashSink(data);
        if (nar.size() <= maxSize)
            nar.append(data);
    });
    path.dumpPath(sink, filterOnce);
    auto hash = hashSink.finish().hash;
    bool isComplete = nar.size() <= maxSize;

    auto storePath = store.makeFixedOutputPathFromCA(name, ContentAddressWithReferences::fromParts(method, hash, {}));

    auto size = nar.size();
    auto addNar = [&store,
                   nar = std::move(nar),
                   name = std::string(name),
                   method,
                   provenance = path.getProvenance()]() {
        StringSource source(nar);
        return store.addToStoreFromDump(
            source, name, FileSerialisationMethod::NixArchive, method, HashAlgorithm::SHA256, {}, NoRepair, provenance);
    };

    if (isComplete && writer) {
        writer->ensurePath(storePath, std::move(addNar), size);
        return {storePath, hash};
    }

    /* Add a temproot first, so that a path found to be valid cannot be
       garbage-collected. */
    store.addTempRoot(storePath);
    if (store.isValidPath(storePath))
        return {storePath, hash};

    if (isComplete)
        return {addNar(), hash};

    /* It may have changed in the meantime. */
    storePath = store.addToStore(name, path, method, HashAlgorithm::SHA256, {}, filterOnce);
    return {storePath, store.queryPathInfo(storePath)->narHash};
}

std::pair<StorePath, Hash> fetchToStore2(
    const fetchers::Settings & settings,
    Store & store,
    const SourcePath & path,
    FetchMode mode,
    std::string_view name,
    ContentAddressMethod method,
    PathFilter * filter,
    RepairFlag repair,
    AsyncPathWriter * writer)
{
    auto srcToStoreKey = std::make_tuple(path.accessor->number, path.path, method.raw, std::string(name));

    if (!filter) {
        auto dstPathCached = getConcurrent(settings.srcToStore->cache, srcToStoreKey);
        if (dstPathCached
            && (mode == FetchMode::DryRun || std::get<2>(*dstPathCached) == FetchMode::Copy
                || (writer && writer->contains(std::get<0>(*dstPathCached)))))
            return std::make_pair(std::get<0>(*dstPathCached), std::get<1>(*dstPathCached));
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

            if (mode == FetchMode::Copy) {
                if (writer)
                    writer->ensurePath(storePath, [&settings, &store, path, name = std::string(name), method]() {
                        return fetchToStore(settings, store, path, FetchMode::Copy, name, method);
                    });
                else
                    /* Add a temproot before the call to isValidPath to prevent accidental GC in case the
                       input is cached. Note that this must be done before to avoid races. */
                    store.addTempRoot(storePath);
            }

            if (mode == FetchMode::DryRun || writer || store.maybeQueryPathInfo(storePath)) {
                debug(
                    "source path '%s' cache hit in '%s' (hash '%s')",
                    path,
                    store.printStorePath(storePath),
                    hash.to_string(HashFormat::SRI, true));
                settings.srcToStore->cache.insert_or_assign(
                    srcToStoreKey, std::make_tuple(storePath, hash, writer ? FetchMode::DryRun : mode));
                return {storePath, hash};
            }
            debug("source path '%s' not in store", path);
        }
    } else {
        static auto barf = getEnv("_NIX_TEST_BARF_ON_UNCACHEABLE").value_or("") == "1";
        if (barf && !filter && !(path.to_string().starts_with("/") || path.to_string().starts_with("«path:/")))
            throw Error("source path '%s' is uncacheable (filter=%d)", path, (bool) filter);
        debug("source path '%s' is uncacheable", path);
    }

    Activity act(
        *logger,
        lvlChatty,
        mode == FetchMode::DryRun ? "HashSourcePath" : "CopySourcePath",
        std::to_array<std::pair<std::string_view, Logger::Field>>({
            {"nix.source.path", path.to_string()},
        }),
        fmt(mode == FetchMode::DryRun ? "hashing '%s'" : "copying '%s' to the store", path));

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
        : !cacheKey && method == ContentAddressMethod::Raw::NixArchive && !repair && !isDerivation(name)
                && !nix::settings.warnLargePathThreshold
            ? addIfMissing(store, path, name, filter2, writer)
            : [&]() {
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

    if (!filter)
        settings.srcToStore->cache.insert_or_assign(
            srcToStoreKey,
            std::make_tuple(storePath, hash, writer && writer->contains(storePath) ? FetchMode::DryRun : mode));

    return {storePath, hash};
}

} // namespace nix
