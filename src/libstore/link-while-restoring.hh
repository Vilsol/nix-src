#pragma once
///@file

#include "nix/util/hash.hh"

#include <filesystem>
#include <memory>
#include <vector>

namespace nix {

class RestoreSinkHooks;

/*
 * The files in `.links` are named after the hash of their NAR.
 */

void beginNarOfFile(Sink & sink, uint64_t size, bool executable);
Hash finishNarOfFile(HashSink & sink, uint64_t size);
Hash hashNarOfSymlink(std::string_view target);

/**
 * What `linkWhileRestoring()` did.
 */
struct LinkedFiles
{
    std::filesystem::path linksDir;

    /**
     * For temporary links, on the same file system as `linksDir`.
     */
    std::filesystem::path tempLink;

    /**
     * Whether `LocalStore::optimisePath()` has nothing left to do.
     */
    bool complete = false;

    /**
     * New entries of `linksDir`. The destructor deletes those that nothing else uses, so that a path that couldn't be
     * added doesn't take up space until the next garbage collection.
     */
    std::vector<Hash> added;

    /**
     * Entries of `linksDir` that were used.
     */
    std::vector<Hash> used;

    std::filesystem::path linkPath(const Hash & hash) const;

    /**
     * Delete those of `used` whose contents have changed.
     *
     * @return How many there were.
     */
    size_t removeDamaged();

    ~LinkedFiles();
};

/**
 * Extend `hooks` so that they do the work of `LocalStore::optimisePath()` while a path is being restored. Most files of
 * an update are in the store already, so they don't have to be written first.
 */
std::unique_ptr<RestoreSinkHooks> linkWhileRestoring(std::unique_ptr<RestoreSinkHooks> hooks, LinkedFiles & linked);

} // namespace nix
