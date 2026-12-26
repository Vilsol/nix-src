#include "nix/expr/parse-cache.hh"
#include "nix/util/file-descriptor.hh"
#include "nix/util/file-system.hh"
#include "nix/util/hash.hh"
#include "nix/util/logging.hh"
#include "nix/util/sync.hh"
#include "nix/util/users.hh"

#include <boost/unordered/unordered_flat_map.hpp>

#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#ifndef _WIN32

#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>

namespace nix {

namespace {

/**
 * Changes with every change of the parser and of the encoding.
 */
constexpr std::string_view format =
#  include "parse-cache-format.gen.inc"
    ;

typedef ParseCache::Key Key;

struct KeyHash
{
    using is_avalanching = std::true_type;

    size_t operator()(const Key & key) const noexcept
    {
        size_t n;
        memcpy(&n, key.data(), sizeof(n));
        return n;
    }
};

Key hash(std::string_view s)
{
    auto h = hashString(HashAlgorithm::SHA256, s);
    Key key;
    memcpy(key.data(), h.hash, key.size());
    return key;
}

std::string_view view(const Key & key)
{
    return {(const char *) key.data(), key.size()};
}

/**
 * How a file starts. After it come `nrEntries` entries and `nrLinks` links, both sorted by their keys, then the data.
 */
struct Header
{
    std::array<char, 8> magic = {'n', 'i', 'x', 'p', 'a', 'r', 's', 'e'};
    uint32_t nrEntries = 0;
    uint32_t nrLinks = 0;

    bool operator==(const Header &) const = default;
};

/**
 * An encoded expression. `check` is a hash of the data, combined with the key. It fails if anything was damaged, also
 * in the entry itself.
 */
struct Entry
{
    Key key;
    uint64_t offset;
    uint32_t size;
    uint32_t reserved = 0;
    std::array<uint8_t, 16> check;
};

/**
 * Says that a file has certain contents. If this is damaged, one of the keys doesn't exist. The contents may be in
 * another file of the cache.
 */
struct Link
{
    Key file;
    Key contents;
};

static_assert(sizeof(Header) == 16 && sizeof(Entry) == 64 && sizeof(Link) == 64);

std::array<uint8_t, 16> checksum(const Key & key, std::string_view data)
{
    auto h = hash(data);
    std::array<uint8_t, 16> check;
    for (size_t i = 0; i < check.size(); i++)
        check[i] = h[i] ^ key[i];
    return check;
}

/* This only prevents that we allocate absurd amounts of memory. */
constexpr uint32_t maxEntrySize = 1 << 30;

/**
 * Read exactly `size` bytes.
 */
bool readAt(int fd, void * buf, size_t size, uint64_t offset)
{
    while (size) {
        auto n = pread(fd, buf, size, offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        buf = (char *) buf + n;
        size -= n;
        offset += n;
    }
    return true;
}

/**
 * A file of the cache.
 */
struct Segment
{
    std::filesystem::path path;
    AutoCloseFD fd;
    uint64_t size;
    time_t lastUse;
    std::vector<Entry> entries;
    std::vector<Link> links;
    std::atomic<bool> used = false;

    /**
     * Returns null if it isn't a file that we wrote.
     */
    static std::shared_ptr<Segment> open(const std::filesystem::path & path)
    {
        auto segment = std::make_shared<Segment>();
        segment->path = path;
        segment->fd = AutoCloseFD(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        int fd = segment->fd.get();
        struct stat st;
        if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid()
            || (st.st_mode & (S_IWGRP | S_IWOTH)))
            return nullptr;
        segment->size = st.st_size;
        segment->lastUse = st.st_mtime;

        Header header, expected;
        if (!readAt(fd, &header, sizeof(header), 0))
            return nullptr;
        expected.nrEntries = header.nrEntries;
        expected.nrLinks = header.nrLinks;
        if (header != expected
            || sizeof(Header) + (uint64_t) header.nrEntries * sizeof(Entry) + (uint64_t) header.nrLinks * sizeof(Link)
                   > segment->size)
            return nullptr;

        segment->entries.resize(header.nrEntries);
        segment->links.resize(header.nrLinks);
        auto entriesSize = header.nrEntries * sizeof(Entry);
        if (!readAt(fd, segment->entries.data(), entriesSize, sizeof(Header))
            || !readAt(fd, segment->links.data(), header.nrLinks * sizeof(Link), sizeof(Header) + entriesSize))
            return nullptr;
        return segment;
    }

    const Entry * findEntry(const Key & key) const
    {
        auto i = std::ranges::lower_bound(entries, key, {}, &Entry::key);
        return i != entries.end() && i->key == key ? &*i : nullptr;
    }

    const Link * findLink(const Key & file) const
    {
        auto i = std::ranges::lower_bound(links, file, {}, &Link::file);
        return i != links.end() && i->file == file ? &*i : nullptr;
    }

    bool read(const Entry & entry, char * data) const
    {
        return readAt(fd.get(), data, entry.size, entry.offset)
               && checksum(entry.key, {data, entry.size}) == entry.check;
    }

    bool hasPlausibleSize(const Entry & entry) const
    {
        return entry.size <= maxEntrySize && entry.size <= size;
    }
};

struct ParseCacheImpl : ParseCache
{
    /* Everything that is written before there is this much goes into the same file. */
    static constexpr uint64_t maxPending = 32 << 20;

    const Key context;
    const uint64_t maxSize;
    const std::filesystem::path dir;
    std::string prefix;

    std::once_flag loaded;
    std::vector<std::shared_ptr<Segment>> segments;

    std::once_flag writableChecked;
    bool writable = false;

    struct Job
    {
        Key contents;
        const Expr & expr;
        ParserRecord record;
        const SymbolTable & symbols;
    };

    struct State
    {
        std::deque<Job> jobs;
        bool working = false;
        bool quit = false;
        boost::unordered_flat_map<Key, std::string, KeyHash> entries;
        boost::unordered_flat_map<Key, Key, KeyHash> links;
        uint64_t size = 0;
        std::thread worker;
    };

    Sync<State> state_;
    std::condition_variable wakeup, idle;

    /* Held while writing a file. */
    std::mutex writing;

    ParseCacheImpl(std::string_view context, uint64_t maxSize)
        : context(hash(concatStrings(format, context)))
        , maxSize(maxSize)
        , dir(getCacheDir() / "parse-cache-v1")
    {
        for (auto c : std::span(this->context).first(8))
            prefix += fmt("%02x", (int) c);
        prefix += '-';
    }

    ~ParseCacheImpl()
    {
        flush(0);
        std::thread worker;
        {
            auto state(state_.lock());
            state->quit = true;
            worker = std::move(state->worker);
        }
        wakeup.notify_all();
        if (worker.joinable())
            worker.join();
    }

    Key keyOfContents(std::string_view contents) override
    {
        return hash(concatStrings(view(context), "contents", view(hash(contents))));
    }

    Key keyOfFile(std::string_view fingerprint, const CanonPath & path) override
    {
        std::string s(view(context));
        s += "file";
        s += fingerprint;
        s += '\0';
        s += path.abs();
        return hash(s);
    }

    void load()
    {
        std::call_once(loaded, [&] {
            std::error_code ec;
            for (auto i = std::filesystem::directory_iterator(dir, ec);
                 !ec && i != std::filesystem::directory_iterator();
                 i.increment(ec))
                if (i->path().filename().string().starts_with(prefix))
                    if (auto segment = Segment::open(i->path()))
                        segments.push_back(std::move(segment));
            /* Most is in the big ones. */
            std::ranges::sort(segments, std::greater{}, &Segment::size);
        });
    }

    /**
     * Whether it makes sense to add anything.
     */
    bool isWritable()
    {
        std::call_once(writableChecked, [&] {
            /* Root should not leave files in the caches of other users. */
            auto isOwn = [](const std::filesystem::path & path) {
                struct stat st;
                return !stat(path.c_str(), &st) && st.st_uid == geteuid();
            };
            try {
                /* Don't create ~/.cache if there is no home directory. If /homeless-shelter existed, Nix would refuse
                   to build anything without a sandbox. */
                auto cacheDir = dir.parent_path();
                if (!pathExists(cacheDir.parent_path().parent_path()))
                    return;
                if (pathExists(cacheDir) && !isOwn(cacheDir))
                    return;
                createDirs(dir);
            } catch (Error & e) {
                debug("can't write to the parse cache: %s", e.msg());
                return;
            }
            writable = isOwn(dir) && !access(dir.c_str(), W_OK);
        });
        return writable;
    }

    std::optional<std::string_view> find(const Key & key, std::pmr::memory_resource & memory) override
    {
        load();

        const Key * contents = &key;
        for (auto & segment : segments)
            if (auto link = segment->findLink(key)) {
                contents = &link->contents;
                segment->used.store(true, std::memory_order_relaxed);
                break;
            }

        for (auto & segment : segments) {
            auto entry = segment->findEntry(*contents);
            if (!entry || !segment->hasPlausibleSize(*entry))
                continue;
            auto data = (char *) memory.allocate(entry->size, 1);
            if (segment->read(*entry, data)) {
                segment->used.store(true, std::memory_order_relaxed);
                return std::string_view(data, entry->size);
            }
            debug("ignoring a damaged entry in '%s'", segment->path.string());
        }

        return std::nullopt;
    }

    void addFile(const Key & file, const Key & contents) override
    {
        /* Then only the contents are missing, e.g. because they can't be encoded. */
        for (auto & segment : segments)
            if (auto link = segment->findLink(file); link && link->contents == contents)
                return;

        if (!isWritable())
            return;
        auto state(state_.lock());
        if (state->links.try_emplace(file, contents).second)
            state->size += sizeof(Link);
    }

    void add(const Key & contents, const Expr & expr, ParserRecord && record, const SymbolTable & symbols) override
    {
        if (!isWritable())
            return;
        {
            auto state(state_.lock());
            if (!state->worker.joinable())
                try {
                    state->worker = std::thread([this] { work(); });
                } catch (std::system_error & e) {
                    /* There is a limit for the number of threads. */
                    debug("can't add to the parse cache: %s", e.what());
                    return;
                }
            state->jobs.push_back({contents, expr, std::move(record), symbols});
        }
        wakeup.notify_one();
    }

    void work()
    {
        while (true) {
            std::optional<Job> job;
            {
                auto state(state_.lock());
                state.wait(wakeup, [&] { return state->quit || !state->jobs.empty(); });
                if (state->jobs.empty())
                    return;
                job.emplace(std::move(state->jobs.front()));
                state->jobs.pop_front();
                state->working = true;
            }

            std::optional<std::string> data;
            try {
                data = encodeExpr(job->expr, job->record, job->symbols);
            } catch (...) {
                ignoreExceptionInDestructor(lvlDebug);
            }

            bool full;
            {
                auto state(state_.lock());
                if (data && data->size() <= maxEntrySize) {
                    auto size = sizeof(Entry) + data->size();
                    if (state->entries.try_emplace(job->contents, std::move(*data)).second)
                        state->size += size;
                }
                full = state->size >= maxPending;
            }
            if (full)
                write();

            auto state(state_.lock());
            state->working = false;
            if (state->jobs.empty())
                idle.notify_all();
        }
    }

    void flush(uint64_t minSize) noexcept override
    {
        try {
            {
                auto state(state_.lock());
                state.wait(idle, [&] { return !state->working && state->jobs.empty(); });
                if (state->size < minSize)
                    return;
            }
            write();
            markAsUsed();
        } catch (...) {
            ignoreExceptionInDestructor(lvlDebug);
        }
    }

    /**
     * Those that were not used for the longest time are deleted first.
     */
    void markAsUsed()
    {
        std::lock_guard lock(writing);
        auto now = time(nullptr);
        for (auto & segment : segments)
            if (segment->used && segment->lastUse < now - 24 * 60 * 60) {
                futimens(segment->fd.get(), nullptr);
                segment->lastUse = now;
            }
    }

    /**
     * Write a file with everything that was added.
     */
    void write() noexcept
    {
        try {
            std::lock_guard lock(writing);

            decltype(State::entries) entries;
            decltype(State::links) links;
            {
                auto state(state_.lock());
                entries.swap(state->entries);
                links.swap(state->links);
                state->size = 0;
            }
            if (entries.empty() && links.empty())
                return;

            uint64_t size = links.size() * sizeof(Link);
            for (auto & [_, data] : entries)
                size += sizeof(Entry) + data.size();

            auto merged = mergeWith(entries, links, size);
            if (!makeSpace(size, merged))
                return;
            writeSegment(entries, links);
            for (auto & path : merged)
                unlink(path.c_str());
        } catch (...) {
            ignoreExceptionInDestructor(lvlDebug);
        }
    }

    /**
     * To keep the number of files small, take over the contents of those that aren't much bigger than what we add. This
     * way the size of the files grows exponentially. Returns the files that aren't needed any more.
     */
    std::vector<std::filesystem::path>
    mergeWith(decltype(State::entries) & entries, decltype(State::links) & links, uint64_t & size)
    {
        /* Others may have added some in the meantime. */
        std::vector<std::pair<uint64_t, std::filesystem::path>> candidates;
        for (auto & i : std::filesystem::directory_iterator(dir))
            if (i.path().filename().string().starts_with(prefix)) {
                std::error_code ec;
                auto n = i.file_size(ec);
                if (!ec)
                    candidates.emplace_back(n, i.path());
            }
        std::ranges::sort(candidates);

        std::vector<std::filesystem::path> merged;
        for (auto & [n, path] : candidates) {
            /* If a file is deleted because it's old, that shouldn't be nearly everything. */
            if (n > 2 * size || n + size > maxSize / 4)
                break;
            auto segment = Segment::open(path);
            if (!segment)
                continue;
            for (auto & entry : segment->entries) {
                if (entries.contains(entry.key) || !segment->hasPlausibleSize(entry))
                    continue;
                std::string data(entry.size, 0);
                if (segment->read(entry, data.data()))
                    entries.emplace(entry.key, std::move(data));
            }
            for (auto & link : segment->links)
                links.try_emplace(link.file, link.contents);
            size += n;
            merged.push_back(path);
        }
        return merged;
    }

    /**
     * Delete old files, until there is enough space for `size` more bytes.
     */
    bool makeSpace(uint64_t size, const std::vector<std::filesystem::path> & merged)
    {
        if (size > maxSize)
            return false;

        std::vector<std::tuple<time_t, uint64_t, std::filesystem::path>> files;
        auto now = time(nullptr);
        for (auto & i : std::filesystem::directory_iterator(dir)) {
            struct stat st;
            if (lstat(i.path().c_str(), &st) || !S_ISREG(st.st_mode))
                continue;
            /* A temporary file of an evaluator that crashed. */
            if (i.path().filename().string().starts_with("tmp-") && st.st_mtime < now - 24 * 60 * 60)
                unlink(i.path().c_str());
            else if (!std::ranges::contains(merged, i.path())) {
                files.emplace_back(st.st_mtime, st.st_size, i.path());
                size += st.st_size;
            }
        }
        std::ranges::sort(files);
        for (auto & [_, n, path] : files) {
            if (size <= maxSize)
                break;
            unlink(path.c_str());
            size -= n;
        }
        return true;
    }

    void writeSegment(const decltype(State::entries) & entries, const decltype(State::links) & links)
    {
        std::vector<std::pair<Entry, const std::string *>> sortedEntries;
        for (auto & [key, data] : entries)
            sortedEntries.push_back(
                {{.key = key, .offset = 0, .size = (uint32_t) data.size(), .check = checksum(key, data)}, &data});
        std::ranges::sort(sortedEntries, {}, [](auto & i) { return i.first.key; });

        std::vector<Link> sortedLinks;
        for (auto & [file, contents] : links)
            sortedLinks.push_back({file, contents});
        std::ranges::sort(sortedLinks, {}, &Link::file);

        std::string buffer;
        auto append = [&](const auto & x) { buffer.append((const char *) &x, sizeof(x)); };

        append(Header{.nrEntries = (uint32_t) sortedEntries.size(), .nrLinks = (uint32_t) sortedLinks.size()});
        uint64_t offset = sizeof(Header) + sortedEntries.size() * sizeof(Entry) + sortedLinks.size() * sizeof(Link);
        for (auto & [entry, data] : sortedEntries) {
            entry.offset = offset;
            offset += entry.size;
            append(entry);
        }
        for (auto & link : sortedLinks)
            append(link);

        auto tmp = (dir / "tmp-XXXXXX").string();
        AutoCloseFD fd(mkostemp(tmp.data(), O_CLOEXEC));
        if (!fd)
            throw SysError("creating a temporary file in '%s'", dir.string());
        AutoDelete autoDelete(tmp, false);

        writeFull(fd.get(), buffer, false);
        for (auto & [_, data] : sortedEntries)
            writeFull(fd.get(), *data, false);
        fd.close();

        std::filesystem::rename(tmp, dir / (prefix + tmp.substr(tmp.size() - 6)));
        autoDelete.cancel();
    }
};

} // namespace

ref<ParseCache> ParseCache::create(std::string_view context, uint64_t maxSize)
{
    return make_ref<ParseCacheImpl>(context, maxSize);
}

} // namespace nix

#else

namespace nix {

ref<ParseCache> ParseCache::create(std::string_view context, uint64_t maxSize)
{
    throw UnimplementedError("the parse cache is not implemented on Windows");
}

} // namespace nix

#endif
