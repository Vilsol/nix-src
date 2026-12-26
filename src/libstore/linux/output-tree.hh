#pragma once
///@file

#include "nix/store/posix-fs-canonicalise.hh"
#include "nix/util/fun.hh"
#include "nix/util/hash.hh"
#include "nix/util/source-path.hh"

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>

namespace nix {

/**
 * A directory that a builder has made. It is read once for everything that has to be done with it: canonicalising the
 * metadata, computing its NAR, and linking its files to equal ones in the store. If there are many files, several
 * threads do it.
 *
 * Everything is accessed through descriptors, without following symlinks, and directories are made ours before we look
 * into them. So it doesn't matter if somebody else still has a descriptor of one of them.
 */
class OutputTree
{
public:
    /**
     * Canonicalise the metadata like `canonicalisePathMetaData()`, and read the files.
     *
     * @param hashFiles Whether to compute what `link()` needs.
     */
    OutputTree(
        const std::filesystem::path & path,
        const CanonicalizePathMetadataOptions & options,
        InodesSeen & inodesSeen,
        bool hashFiles);

    ~OutputTree();

    /**
     * The contents, mostly from memory. Must not outlive this object.
     */
    SourcePath contents() const;

    /**
     * Free what is only needed for `contents()`, which can't be used any more: there can be many outputs.
     */
    void forgetContents();

    /**
     * Do the work of `LocalStore::optimisePath()`, with the hashes that are known already. Nobody else may use the
     * directory yet: files are replaced while its directories are writable.
     *
     * @param path Where the directory is now.
     * @param linkOther Called for each file where something is unusual, e.g. if the file in `linksDir` is damaged or
     * has too many links.
     *
     * @return False if nothing has been done, since the hashes aren't known or `path` is another directory.
     */
    bool link(
        const std::filesystem::path & path,
        const std::filesystem::path & linksDir,
        fun<void(const std::filesystem::path &)> linkOther);

private:
    struct File;
    struct Directory;
    class Accessor;

    const std::filesystem::path rootPath;
    const CanonicalizePathMetadataOptions options;
    const bool hashFiles;

    AutoCloseFD rootFd;
    PosixStat rootStat;
    std::unique_ptr<Directory> root;

    std::mutex inodesSeenMutex;
    InodesSeen & inodesSeen;

    /**
     * Total size of the contents in memory.
     */
    std::atomic<uint64_t> bytesInMemory{0};

    std::filesystem::path pathOf(const Directory & dir, const std::string & name) const;

    void read(Directory & dir);
    void readRegularFile(Descriptor dirFd, const Directory & dir, File & file);
    void readSymlink(Descriptor dirFd, const Directory & dir, File & file);

    bool linkFile(Descriptor dirFd, const File & file, Descriptor linksFd);

    bool isNew(const PosixStat & st, fun<std::filesystem::path()> path);
    bool mayKeep(uint64_t size);

    /**
     * Call `f` for all directories, for each one before those in it. With several threads if there are many files.
     */
    void forEachDirectory(fun<void(Directory &)> f);
};

} // namespace nix
