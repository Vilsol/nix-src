#include "linux/output-tree.hh"
#include "link-while-restoring.hh"

#include "nix/store/build-result.hh"
#include "nix/util/archive.hh"
#include "nix/util/file-system-at.hh"
#include "nix/util/file-system.hh"
#include "nix/util/signals.hh"
#include "nix/util/source-accessor.hh"
#include "nix/util/thread-pool.hh"

#include <deque>

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

namespace nix {

/** Starting threads isn't worth it for fewer files. */
static constexpr size_t minFilesForThreads = 500;

static constexpr unsigned int maxThreads = 4;

/** Larger files are read again for the NAR. */
static constexpr uint64_t maxFileInMemory = 64 * 1024;

static constexpr uint64_t maxBytesInMemory = 64 * 1024 * 1024;

struct OutputTree::File
{
    std::string name;
    SourceAccessor::Type type;
    bool executable = false;

    /** Whether `contents` is known: the contents of a regular file or the target of a symlink. */
    bool inMemory = false;
    std::string contents;

    uint64_t size = 0;
    ino_t inode = 0;

    /** That of the NAR of the file, its name in `.links`. */
    std::optional<Hash> hash;

    std::unique_ptr<Directory> dir;
};

struct OutputTree::Directory
{
    /** Relative to the root. */
    OsCanonPath path;

    /** Sorted by name. */
    std::vector<File> files;
};

/**
 * Open something below `dirFd` for reading. The builder may have taken away our permission to do so, if we are neither
 * root nor use build users. Removing extended attributes needs write permission.
 */
static AutoCloseFD openForReading(Descriptor dirFd, const OsCanonPath & path, int flags = 0)
{
    flags |= O_RDONLY | O_CLOEXEC;
    auto fd = openFileEnsureBeneathNoSymlinks(dirFd, path, flags);
    if (!fd && fd.error() == EACCES) {
        if (auto st = fstatat(dirFd, path); st.st_uid == geteuid()) {
            unix::fchmodatTryNoFollow(dirFd, path, 0600 | (S_ISDIR(st.st_mode) ? 0111 : st.st_mode & S_IXUSR));
            fd = openFileEnsureBeneathNoSymlinks(dirFd, path, flags);
        }
    }
    if (!fd)
        throw SysError(fd.error(), "opening %s", PathFmt(descriptorToPath(dirFd) / path.path()));
    return std::move(fd).assume_value();
}

static OsFilename filename(const std::string & name)
{
    return OsFilename::fromPathAsserting(name);
}

OutputTree::OutputTree(
    const std::filesystem::path & path,
    const CanonicalizePathMetadataOptions & options,
    InodesSeen & inodesSeen,
    bool hashFiles)
    : rootPath(path)
    , options(options)
    , hashFiles(hashFiles)
    , root(std::make_unique<Directory>())
    , inodesSeen(inodesSeen)
{
    AutoCloseFD parentFd = ::open(path.parent_path().c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (!parentFd)
        throw SysError("opening %s", PathFmt(path.parent_path()));
    rootFd = openForReading(parentFd.get(), OsFilename::fromPathAsserting(path.filename()), O_DIRECTORY);
    rootStat = fstat(rootFd.get());

    forEachDirectory([&](Directory & dir) { read(dir); });
}

OutputTree::~OutputTree() = default;

std::filesystem::path OutputTree::pathOf(const Directory & dir, const std::string & name) const
{
    auto path = rootPath;
    if (!dir.path.empty())
        path /= dir.path.path();
    if (!name.empty())
        path /= name;
    return path;
}

void OutputTree::forEachDirectory(fun<void(Directory &)> f)
{
    std::deque<Directory *> todo{&*root};
    size_t files = 0;

    while (!todo.empty() && files < minFilesForThreads) {
        auto & dir = *todo.front();
        todo.pop_front();
        f(dir);
        files += dir.files.size();
        for (auto & file : dir.files)
            if (file.dir)
                todo.push_back(&*file.dir);
    }

    if (todo.empty())
        return;

    std::function<void(Directory &)> run;
    std::atomic<bool> failed{false};
    ThreadPool pool(std::min(maxThreads, std::max(1U, std::thread::hardware_concurrency())));
    run = [&](Directory & dir) {
        if (failed)
            return;
        try {
            f(dir);
            for (auto & file : dir.files)
                if (file.dir)
                    pool.enqueue([&run, dir = &*file.dir]() { run(*dir); });
        } catch (...) {
            /* The pool would print the errors of the other threads. */
            if (!failed.exchange(true))
                throw;
        }
    };
    for (auto dir : todo)
        pool.enqueue([&run, dir]() { run(*dir); });
    pool.process();
}

/**
 * Check the owner of a file.
 *
 * @return Whether its metadata still has to be canonicalised.
 */
bool OutputTree::isNew(const PosixStat & st, fun<std::filesystem::path()> path)
{
    /* Fail if the file is not owned by the build user, see `canonicalisePathMetaData()`. Changing the owner comes last,
       so the rest has been done if we have done that. */
    if (options.uidRange && (st.st_uid < options.uidRange->first || st.st_uid > options.uidRange->second)) {
        std::lock_guard lock(inodesSeenMutex);
        if (S_ISDIR(st.st_mode) || !inodesSeen.contains(Inode(st.st_dev, st.st_ino)))
            throw BuildError(BuildResult::Failure::OutputRejected, "invalid ownership on file %1%", PathFmt(path()));
        return false;
    }

    /* The others can't be seen again. */
    if (!S_ISDIR(st.st_mode) && st.st_nlink > 1) {
        std::lock_guard lock(inodesSeenMutex);
        inodesSeen.insert(Inode(st.st_dev, st.st_ino));
    }

    return true;
}

bool OutputTree::mayKeep(uint64_t size)
{
    return size <= maxFileInMemory && bytesInMemory.fetch_add(size) + size <= maxBytesInMemory;
}

void OutputTree::read(Directory & dir)
{
    auto fd = dir.path.empty() ? dupDescriptor(rootFd.get()) : openForReading(rootFd.get(), dir.path, O_DIRECTORY);
    auto st = fstat(fd.get());
    isNew(st, [&]() { return pathOf(dir, ""); });

    /* Nobody else can change the directory after this. */
    canonicaliseMetaDataOfFile(fd.get(), st, options);

    AutoCloseDir listing(fdopendir(fd.get()));
    if (!listing)
        throw SysError("opening directory %s", PathFmt(pathOf(dir, "")));
    auto dirFd = fd.release();

    struct dirent * dirent;
    while (errno = 0, dirent = readdir(listing.get())) {
        checkInterrupt();
        std::string name = dirent->d_name;
        if (name == "." || name == "..")
            continue;
        auto type = dirent->d_type;
        if (type == DT_UNKNOWN)
            type = IFTODT(fstatat(dirFd, filename(name)).st_mode);
        if (type != DT_REG && type != DT_LNK && type != DT_DIR)
            throw Error("file %1% has an unsupported type", PathFmt(pathOf(dir, name)));
        dir.files.push_back({
            .name = std::move(name),
            .type = type == DT_REG   ? SourceAccessor::tRegular
                    : type == DT_LNK ? SourceAccessor::tSymlink
                                     : SourceAccessor::tDirectory,
        });
    }
    if (errno)
        throw SysError("reading directory %s", PathFmt(pathOf(dir, "")));

    std::ranges::sort(dir.files, {}, &File::name);

    for (auto & file : dir.files) {
        checkInterrupt();
        if (file.type == SourceAccessor::tDirectory)
            file.dir = std::make_unique<Directory>(dir.path / filename(file.name));
        else if (file.type == SourceAccessor::tSymlink)
            readSymlink(dirFd, dir, file);
        else
            readRegularFile(dirFd, dir, file);
    }
}

void OutputTree::readSymlink(Descriptor dirFd, const Directory & dir, File & file)
{
    PosixStat st;
    if (::fstatat(dirFd, file.name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == -1)
        throw SysError("getting status of %s", PathFmt(pathOf(dir, file.name)));

    if (isNew(st, [&]() { return pathOf(dir, file.name); }))
        canonicaliseMetaDataOfSymlink(dirFd, file.name, st, options);

    std::array<char, PATH_MAX> target;
    auto n = ::readlinkat(dirFd, file.name.c_str(), target.data(), target.size());
    if (n == -1 || (size_t) n == target.size())
        throw SysError("reading symbolic link %1%", PathFmt(pathOf(dir, file.name)));
    std::string_view contents(target.data(), n);

    file.size = st.st_size;
    file.inode = st.st_ino;
    if (hashFiles)
        file.hash = hashNarOfSymlink(contents);
    if (mayKeep(contents.size())) {
        file.contents = contents;
        file.inMemory = true;
    }
}

void OutputTree::readRegularFile(Descriptor dirFd, const Directory & dir, File & file)
{
    auto fd = openForReading(dirFd, filename(file.name));
    auto st = fstat(fd.get());
    if (!S_ISREG(st.st_mode))
        throw Error("file %1% has an unsupported type", PathFmt(pathOf(dir, file.name)));

    if (isNew(st, [&]() { return pathOf(dir, file.name); }))
        canonicaliseMetaDataOfFile(fd.get(), st, options);

    file.size = st.st_size;
    file.inode = st.st_ino;
    file.executable = st.st_mode & S_IXUSR;
    if (mayKeep(file.size)) {
        file.contents.resize(file.size);
        readFull(fd.get(), file.contents.data(), file.size);
        file.inMemory = true;
    }

    if (hashFiles) {
        HashSink sink(HashAlgorithm::SHA256);
        beginNarOfFile(sink, file.size, file.executable);
        if (file.inMemory)
            sink(file.contents);
        else
            copyFdRange(fd.get(), 0, file.size, sink);
        file.hash = finishNarOfFile(sink, file.size);
    }
}

class OutputTree::Accessor : public SourceAccessor
{
    const OutputTree & tree;
    const Directory & root;

    void anchor() override;

    /**
     * @return The file, or the directory if it's the root.
     */
    std::pair<const File *, const Directory *> find(const CanonPath & path)
    {
        const File * file = nullptr;
        const Directory * dir = &root;
        for (auto name : path) {
            if (!dir)
                return {nullptr, nullptr};
            auto i = std::ranges::lower_bound(dir->files, name, {}, &File::name);
            if (i == dir->files.end() || i->name != name)
                return {nullptr, nullptr};
            file = &*i;
            dir = file->dir.get();
        }
        return {file, dir};
    }

    const File & get(const CanonPath & path, Type type)
    {
        auto file = find(path).first;
        if (!file || file->type != type)
            throw Error("path '%s' has changed", showPath(path));
        return *file;
    }

    const Directory & getDirectory(const CanonPath & path)
    {
        auto dir = find(path).second;
        if (!dir)
            throw NotADirectory("reading directory '%1%': %2%", showPath(path), "Not a directory");
        return *dir;
    }

public:
    Accessor(const OutputTree & tree, const Directory & root)
        : tree(tree)
        , root(root)
    {
        setPathDisplay(tree.pathOf(root, "").string());
    }

    std::optional<Stat> maybeLstat(const CanonPath & path) override
    {
        auto [file, dir] = find(path);
        if (dir)
            return Stat{.type = tDirectory};
        if (!file)
            return std::nullopt;
        return Stat{
            .type = file->type,
            .fileSize = file->type == tRegular ? std::optional(file->size) : std::nullopt,
            .isExecutable = file->executable,
        };
    }

    DirEntries readDirectory(const CanonPath & path) override
    {
        DirEntries res;
        for (auto & file : getDirectory(path).files)
            res.emplace_hint(res.end(), file.name, file.type);
        return res;
    }

    void readDirectory(
        const CanonPath & path,
        std::function<void(SourceAccessor & subdirAccessor, const CanonPath & subdirRelPath)> callback) override
    {
        Accessor accessor(tree, getDirectory(path));
        callback(accessor, CanonPath::root);
    }

    std::string readLink(const CanonPath & path) override
    {
        auto & file = get(path, tSymlink);
        if (file.inMemory)
            return file.contents;
        return readLinkAt(tree.rootFd.get(), root.path / OsCanonPath(path));
    }

    void readFile(const CanonPath & path, Sink & sink, fun<void(uint64_t)> sizeCallback) override
    {
        auto & file = get(path, tRegular);
        sizeCallback(file.size);
        if (file.inMemory)
            sink(file.contents);
        else
            copyFdRange(
                openForReading(tree.rootFd.get(), root.path / OsCanonPath(path)).get(), 0, file.size, sink, true);
    }
};

void OutputTree::Accessor::anchor() {}

SourcePath OutputTree::contents() const
{
    return {make_ref<Accessor>(*this, *root)};
}

void OutputTree::forgetContents()
{
    rootFd.close();

    std::vector<Directory *> todo{&*root};
    while (!todo.empty()) {
        auto dir = todo.back();
        todo.pop_back();
        for (auto & file : dir->files)
            if (file.dir)
                todo.push_back(&*file.dir);
            else if (file.type == SourceAccessor::tRegular) {
                file.inMemory = false;
                std::string().swap(file.contents);
            }
    }
}

/**
 * Replace a file by a link to the equal file in `linksDir`, or add it there.
 *
 * @return False if that isn't possible, whatever the reason is. The file is still there then.
 */
bool OutputTree::linkFile(Descriptor dirFd, const File & file, Descriptor linksFd)
{
    static constexpr auto tempLink = ".tmp-link";

    auto name = file.name.c_str();
    auto linkName = file.hash->to_string(HashFormat::Nix32, false);
    bool isSymlink = file.type == SourceAccessor::tSymlink;

    PosixStat st;
    auto isGood = [&]() {
        return st.st_mode == (isSymlink ? S_IFLNK | 0777 : S_IFREG | (file.executable ? 0555 : 0444))
               && (uint64_t) st.st_size == file.size;
    };

    /* We can make a symlink again if something goes wrong, so it doesn't need a temporary link. */
    if (isSymlink && file.inMemory && ::fstatat(linksFd, linkName.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && isGood()
        && st.st_ino != file.inode) {
        if (::unlinkat(dirFd, name, 0) == -1)
            throw SysError("deleting %s", PathFmt(descriptorToPath(dirFd) / name));
        if (::linkat(linksFd, linkName.c_str(), dirFd, name, 0) == 0)
            return true;
        createFileSymlinkAt(dirFd, filename(file.name), file.contents);
        if (::fstatat(dirFd, name, &st, AT_SYMLINK_NOFOLLOW) == -1)
            throw SysError("getting status of %s", PathFmt(descriptorToPath(dirFd) / name));
        canonicaliseMetaDataOfSymlink(dirFd, file.name, st, options);
        return false;
    }

    /* Something else may add or delete the file in `linksDir` in between, but not all the time. */
    for (int attempt = 0; attempt < 3; attempt++) {
        if (::linkat(linksFd, linkName.c_str(), dirFd, tempLink, 0) == 0) {
            bool good = ::fstatat(dirFd, tempLink, &st, AT_SYMLINK_NOFOLLOW) == 0 && isGood();
            /* rename() does nothing if both are the same file. */
            bool same = good && st.st_ino == file.inode;
            if (good && !same && ::renameat(dirFd, tempLink, dirFd, name) == 0)
                return true;
            if (::unlinkat(dirFd, tempLink, 0) == -1)
                throw SysError("deleting %s", PathFmt(descriptorToPath(dirFd) / tempLink));
            return same;
        }
        if (errno != ENOENT)
            return false;
        if (::linkat(dirFd, name, linksFd, linkName.c_str(), 0) == 0)
            return true;
        if (errno != EEXIST)
            return false;
    }

    return false;
}

bool OutputTree::link(
    const std::filesystem::path & path,
    const std::filesystem::path & linksDir,
    fun<void(const std::filesystem::path &)> linkOther)
{
    if (!hashFiles)
        return false;

    AutoCloseFD pathFd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (!pathFd)
        throw SysError("opening directory %s", PathFmt(path));
    if (auto st = fstat(pathFd.get()); st.st_dev != rootStat.st_dev || st.st_ino != rootStat.st_ino)
        return false;

    AutoCloseFD linksFd = ::open(linksDir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (!linksFd)
        return false;

    forEachDirectory([&](Directory & dir) {
        if (std::ranges::all_of(dir.files, [](auto & file) { return (bool) file.dir; }))
            return;

        auto fd = dir.path.empty() ? dupDescriptor(pathFd.get()) : openForReading(pathFd.get(), dir.path, O_DIRECTORY);

        if (::fchmod(fd.get(), 0755) == -1)
            throw SysError("setting permissions on %s", PathFmt(path / dir.path.path()));

        std::vector<std::filesystem::path> others;
        for (auto & file : dir.files) {
            checkInterrupt();
            if (!file.dir && !linkFile(fd.get(), file, linksFd.get()))
                others.push_back(path / (dir.path / filename(file.name)).path());
        }

        canonicaliseMetaDataOfFile(fd.get(), fstat(fd.get()), options);

        for (auto & other : others)
            linkOther(other);
    });

    return true;
}

} // namespace nix
