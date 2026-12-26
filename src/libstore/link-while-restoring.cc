#include "link-while-restoring.hh"

#include "nix/util/archive.hh"
#include "nix/util/file-content-address.hh"
#include "nix/util/file-system.hh"
#include "nix/util/finally.hh"
#include "nix/util/fs-sink.hh"
#include "nix/util/logging.hh"
#include "nix/util/source-path.hh"
#include "nix/util/system-error.hh"
#include "nix/util/util.hh"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "store-config-private.hh"

namespace nix {

std::filesystem::path LinkedFiles::linkPath(const Hash & hash) const
{
    return linksDir / hash.to_string(HashFormat::Nix32, false);
}

size_t LinkedFiles::removeDamaged()
{
    size_t n = 0;
    for (auto & hash : used) {
        auto path = linkPath(hash);
        if (maybeLstat(path)
            && hashPath(makeFSSourceAccessor(path), FileSerialisationMethod::NixArchive, HashAlgorithm::SHA256).hash
                   != hash) {
            warn("removing corrupted link %s", PathFmt(path));
            tryUnlink(path);
            n++;
        }
    }
    return n;
}

LinkedFiles::~LinkedFiles()
{
    for (auto & hash : added) {
        /* As in a garbage collection: it doesn't matter if something else links to it in between. */
        try {
            auto path = linkPath(hash);
            if (auto st = maybeLstat(path); st && st->st_nlink == 1)
                tryUnlink(path);
        } catch (...) {
            ignoreExceptionInDestructor();
        }
    }
}

void beginNarOfFile(Sink & sink, uint64_t size, bool executable)
{
    sink << narVersionMagic1 << "(" << "type" << "regular";
    if (executable)
        sink << "executable" << "";
    sink << "contents" << size;
}

Hash finishNarOfFile(HashSink & sink, uint64_t size)
{
    writePadding(size, sink);
    sink << ")";
    return sink.finish().hash;
}

Hash hashNarOfSymlink(std::string_view target)
{
    HashSink sink(HashAlgorithm::SHA256);
    sink << narVersionMagic1 << "(" << "type" << "symlink" << "target" << target << ")";
    return sink.finish().hash;
}

#if CAN_LINK_SYMLINK

class LinkingRestoreHooks : public RestoreSinkHooks
{
    std::unique_ptr<RestoreSinkHooks> inner;
    LinkedFiles & linked;

    /** What is known about the file that is being created. Only set until it is complete. */
    struct Current
    {
        Hash hash;
        mode_t mode;
        uint64_t size;
    };

    std::optional<Current> current;

    /** For a large file, whose hash isn't known before it has been written. */
    std::optional<HashSink> largeSink;

    void anchor() override;

    static mode_t fileMode(bool executable)
    {
        return S_IFREG | (executable ? 0555 : 0444);
    }

    std::filesystem::path linkPath() const
    {
        return linked.linkPath(current->hash);
    }

    /**
     * Create `name` as a link to the file with the hash `current->hash`, if there is one that looks intact.
     */
    bool linkTo(Descriptor parentFd, const char * name)
    {
        /* Whatever the error is, the file can still be written. */
        if (::linkat(AT_FDCWD, linkPath().c_str(), parentFd, name, 0) == -1)
            return false;

        struct ::stat st;
        if (::fstatat(parentFd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && st.st_mode == current->mode
            && (uint64_t) st.st_size == current->size) {
            linked.used.push_back(current->hash);
            return true;
        }

        /* Let `optimisePath()` decide what to do about it. */
        linked.complete = false;
        if (::unlinkat(parentFd, name, 0) == -1)
            throw SysError("deleting a link to %s", PathFmt(linkPath()));
        return false;
    }

    bool linkCurrent(Descriptor parentFd, const OsFilename & name)
    {
        if (!linkTo(parentFd, name.c_str()))
            return false;
        current.reset();
        return true;
    }

public:
    LinkingRestoreHooks(std::unique_ptr<RestoreSinkHooks> inner, LinkedFiles & linked)
        : inner(std::move(inner))
        , linked(linked)
    {
        linked.complete = true;
    }

    size_t maxOfferedSize() const override
    {
        return 1024 * 1024;
    }

    bool
    createRegularFile(Descriptor parentFd, const OsFilename & name, std::string_view contents, bool executable) override
    {
        HashSink sink(HashAlgorithm::SHA256);
        beginNarOfFile(sink, contents.size(), executable);
        sink(contents);
        current = {finishNarOfFile(sink, contents.size()), fileMode(executable), contents.size()};
        return linkCurrent(parentFd, name);
    }

    bool createSymlink(Descriptor parentFd, const OsFilename & name, const std::string & target) override
    {
        current = {hashNarOfSymlink(target), S_IFLNK | 0777, target.size()};
        return linkCurrent(parentFd, name);
    }

    Sink * largeFileSink(uint64_t size, bool executable) override
    {
        current = {Hash(HashAlgorithm::SHA256), fileMode(executable), size};
        largeSink.emplace(HashAlgorithm::SHA256);
        beginNarOfFile(*largeSink, size, executable);
        return &*largeSink;
    }

    void written(Descriptor parentFd, const OsFilename & name) override
    {
        Finally reset([&]() { current.reset(); });

        if (largeSink) {
            current->hash = finishNarOfFile(*largeSink, current->size);
            largeSink.reset();
        }

        struct ::stat st;
        if (!current || ::fstatat(parentFd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == -1 || st.st_mode != current->mode
            || (uint64_t) st.st_size != current->size) {
            linked.complete = false;
            return;
        }

        if (::linkat(parentFd, name.c_str(), AT_FDCWD, linkPath().c_str(), 0) == 0) {
            linked.added.push_back(current->hash);
            return;
        }

        if (errno != EEXIST) {
            linked.complete = false;
            return;
        }

        /* A large file that was there already, or something else has just added it, or it has too many links. */
        if (!linkTo(AT_FDCWD, linked.tempLink.c_str()))
            return;
        if (::renameat(AT_FDCWD, linked.tempLink.c_str(), parentFd, name.c_str()) == -1) {
            linked.complete = false;
            /* A garbage collection may have deleted it. */
            if (::unlink(linked.tempLink.c_str()) == -1 && errno != ENOENT)
                throw SysError("deleting %s", PathFmt(linked.tempLink));
        }
    }

    void directoryDone(Descriptor dirFd) override
    {
        inner->directoryDone(dirFd);
    }

    void regularFileCreated(Descriptor fd, bool executable) override
    {
        inner->regularFileCreated(fd, executable);
    }

    void symlinkCreated(Descriptor parentFd, const OsFilename & name) override
    {
        inner->symlinkCreated(parentFd, name);
    }
};

void LinkingRestoreHooks::anchor() {}

#endif

std::unique_ptr<RestoreSinkHooks> linkWhileRestoring(std::unique_ptr<RestoreSinkHooks> hooks, LinkedFiles & linked)
{
#if CAN_LINK_SYMLINK
    return std::make_unique<LinkingRestoreHooks>(std::move(hooks), linked);
#else
    return hooks;
#endif
}

} // namespace nix
