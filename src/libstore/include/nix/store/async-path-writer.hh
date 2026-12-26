#pragma once

#include "nix/store/store-api.hh"

namespace nix {

struct AsyncPathWriter
{
    virtual void anchor();

    virtual ~AsyncPathWriter() = default;

    virtual StorePath addPath(
        std::string contents,
        std::string name,
        StorePathSet references,
        RepairFlag repair,
        std::shared_ptr<const Provenance> provenance = {}) = 0;

    /**
     * Make sure that the store has `path`: if it's missing, `add` is
     * called by another thread, and must return the same path.
     *
     * @param size Size of what `add` keeps in memory.
     * @param contents Gives access to the contents of the path until it
     * has been written, see `getContents()`.
     */
    virtual void ensurePath(
        const StorePath & path,
        std::function<StorePath()> add,
        uint64_t size = 0,
        std::shared_ptr<SourceAccessor> contents = nullptr) = 0;

    /**
     * The contents of a path that has not been written yet, if they are
     * known. Then there is no need to wait for the path to read it.
     */
    virtual std::shared_ptr<SourceAccessor> getContents(const StorePath & path) = 0;

    /**
     * From now on, wait until `path` has been written to read it.
     */
    virtual void forgetContents(const StorePath & path) = 0;

    /**
     * Whether a path has been added. It may not have been written yet.
     */
    virtual bool contains(const StorePath & path) = 0;

    /**
     * Whether anything remains to be written or could not be written.
     * Doesn't lock anything.
     */
    virtual bool isBusy() = 0;

    /**
     * Whether this is the thread of a writer. What `add` (see
     * `ensurePath()`) reads has been written already.
     */
    static thread_local bool inWriterThread;

    virtual void waitForPath(const StorePath & path) = 0;

    virtual void waitForAllPaths() = 0;

    /**
     * Wait for all paths, but only throw errors that concern the paths
     * passed to `ensurePath()`. Each error is thrown once.
     */
    virtual void waitForEnsuredPaths() = 0;

    /**
     * If `waitForEnsuredPaths()` has an error to throw already, throw it
     * now, but keep it: whoever gets it may be evaluating something that
     * turns out not to be needed. Doesn't lock anything otherwise.
     */
    virtual void checkEnsuredPaths() = 0;

    static ref<AsyncPathWriter> make(ref<Store> store);
};

} // namespace nix
