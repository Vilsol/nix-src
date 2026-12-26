#pragma once

#include "nix/util/source-path.hh"
#include "nix/store/store-api.hh"
#include "nix/util/file-system.hh"
#include "nix/util/repair-flag.hh"
#include "nix/util/file-content-address.hh"
#include "nix/fetchers/cache.hh"

namespace nix {

struct AsyncPathWriter;

enum struct FetchMode { DryRun, Copy };

/**
 * Copy the `path` to the Nix store.
 *
 * @param writer If set, the store path may be written later by this
 * writer, and whoever reads it must wait for that.
 */
StorePath fetchToStore(
    const fetchers::Settings & settings,
    Store & store,
    const SourcePath & path,
    FetchMode mode,
    std::string_view name = "source",
    ContentAddressMethod method = ContentAddressMethod::Raw::NixArchive,
    PathFilter * filter = nullptr,
    RepairFlag repair = NoRepair,
    AsyncPathWriter * writer = nullptr);

std::pair<StorePath, Hash> fetchToStore2(
    const fetchers::Settings & settings,
    Store & store,
    const SourcePath & path,
    FetchMode mode,
    std::string_view name = "source",
    ContentAddressMethod method = ContentAddressMethod::Raw::NixArchive,
    PathFilter * filter = nullptr,
    RepairFlag repair = NoRepair,
    AsyncPathWriter * writer = nullptr);

/**
 * Like `fetchToStore2()`, but read the source into memory and let `writer`
 * send it to the store. Until that is done, `writer` gives access to the
 * copy in memory, see `AsyncPathWriter::getContents()`.
 *
 * @return nothing if the source is too big for this, or if its hash is
 * known already, so that it's probably in the store.
 */
std::optional<std::pair<StorePath, Hash>> fetchToStoreLater(
    const fetchers::Settings & settings,
    Store & store,
    const SourcePath & path,
    std::string_view name,
    AsyncPathWriter & writer);

fetchers::Cache::Key
makeSourcePathToHashCacheKey(std::string_view fingerprint, ContentAddressMethod method, const CanonPath & path);

} // namespace nix
