#include "nix/store/async-path-writer.hh"
#include "nix/store/globals.hh"
#include "nix/store/local-store.hh"
#include "nix/store/remote-store.hh"
#include "nix/store/worker-protocol.hh"
#include "nix/util/archive.hh"
#include "nix/util/provenance.hh"
#include "nix/util/signals.hh"

#include <atomic>
#include <thread>
#include <future>
#include <span>

namespace nix {

thread_local bool AsyncPathWriter::inWriterThread = false;

struct AsyncPathWriterImpl : AsyncPathWriter
{
    ref<Store> store;

    struct Item
    {
        StorePath storePath;
        std::string contents;
        Hash hash;
        StorePathSet references;
        RepairFlag repair;
        std::shared_ptr<const Provenance> provenance;
        /* Adds a path that is not a text file, see `ensurePath()`. */
        std::function<StorePath()> add;
        std::promise<void> promise;
    };

    struct State
    {
        std::vector<Item> items;
        std::unordered_map<StorePath, std::shared_future<void>> futures;
        /* See `getContents()`. */
        std::unordered_map<StorePath, std::shared_ptr<SourceAccessor>> contents;
        /* The number of items queued so far, and the number of those
           that have been written (or have failed). Items are written
           in the order they were queued. */
        uint64_t queued = 0, written = 0;
        /* What `ensurePath()` keeps in memory. */
        uint64_t size = 0;
        /* The first error since the last `waitForAllPaths()`. */
        std::exception_ptr error;
        /* The first error that concerns `ensurePath()`. */
        std::exception_ptr ensureError;
        bool quit = false;
        /* Whether somebody waits for a queued path. */
        bool urgent = false;
    };

    static constexpr uint64_t maxSize = 64 * 1024 * 1024;

    /* Paths are written when there are so many of them, or after this
       time. Each batch costs a daemon several calls, however small it
       is. */
    static constexpr size_t batchSize = 128;
    static constexpr std::chrono::milliseconds batchDelay{10};

    Sync<State> state_;

    /* Number of items that have not been written (yet). */
    std::atomic<uint64_t> nrPending{0};

    /* Whether `State::ensureError` is set. */
    std::atomic<bool> ensureFailed{false};

    std::thread workerThread;

    std::condition_variable wakeupCV;

    /* Notified when the worker thread has written a batch of items. */
    std::condition_variable writtenCV;

    AsyncPathWriterImpl(ref<Store> store)
        : store(store)
    {
        workerThread = std::thread([&]() {
            inWriterThread = true;
            /* It may block, e.g. if another process has locked a path. */
            ReceiveInterrupts receiveInterrupts;

            /* Later errors may be due to paths that are missing because
               of this one. */
            std::exception_ptr firstError;

            while (true) {
                std::vector<Item> items;
                uint64_t batchEnd, batchBytes;

                {
                    auto state(state_.lock());
                    state.wait(wakeupCV, [&] { return state->quit || !state->items.empty(); });
                    if (state->items.empty())
                        return;
                    state.wait_for(wakeupCV, batchDelay, [&] {
                        return state->quit || state->urgent || state->items.size() >= batchSize;
                    });
                    state->urgent = false;
                    std::swap(items, state->items);
                    batchEnd = state->queued;
                    batchBytes = state->size;
                }

                std::exception_ptr error;
                /* Whether what `ensurePath()` was called for is done. */
                bool ensured = false;

                try {
                    /* Until the error has been reported, don't send what may refer to a missing source. */
                    if (ensureFailed && firstError)
                        std::rethrow_exception(firstError);
                    writePaths(items, ensured);
                    for (auto & item : items)
                        item.promise.set_value();
                    nrPending -= items.size();
                    firstError = nullptr;
                } catch (...) {
                    if (!firstError)
                        firstError = std::current_exception();
                    error = ensured ? firstError : std::current_exception();
                    /* One that can't be written must not take the others with it. */
                    bool retry = ensured && isRefusal(std::current_exception());
                    if (retry && items.size() > 1) {
                        writeHalves(items, retry, error);
                    } else
                        for (auto & item : items)
                            item.promise.set_exception(error);
                }

                {
                    auto state(state_.lock());
                    state->written = batchEnd;
                    for (auto & item : items)
                        state->contents.erase(item.storePath);
                    state->size -= batchBytes;
                    if (error && !state->error)
                        state->error = error;
                    if (error && !ensured && !state->ensureError
                        && std::ranges::any_of(items, [](auto & item) { return (bool) item.add; })) {
                        state->ensureError = error;
                        ensureFailed = true;
                    }
                }
                writtenCV.notify_all();
            }
        });
    }

    virtual ~AsyncPathWriterImpl()
    {
        state_.lock()->quit = true;
        wakeupCV.notify_all();
        workerThread.join();
    }

    StorePath addPath(
        std::string contents,
        std::string name,
        StorePathSet references,
        RepairFlag repair,
        std::shared_ptr<const Provenance> provenance) override
    {
        auto hash = hashString(HashAlgorithm::SHA256, contents);

        ContentAddressWithReferences ca = TextInfo{
            .hash = hash,
            .references = std::move(references),
        };
        auto storePath = store->makeFixedOutputPathFromCA(name, ca);

        /* In read-only mode, only compute the store path; don't
           write anything. */
        if (settings.readOnlyMode)
            return storePath;

        enqueue(
            *state_.lock(),
            Item{
                .storePath = storePath,
                .contents = std::move(contents),
                .hash = hash,
                .references = std::move(std::get<TextInfo>(ca.raw).references),
                .repair = repair,
                .provenance = provenance,
            });

        return storePath;
    }

    static bool hasFailed(const std::shared_future<void> & future)
    {
        if (future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return false;
        try {
            future.get();
            return false;
        } catch (...) {
            return true;
        }
    }

    /**
     * Whether a path is queued or has been written. If writing it has
     * failed, forget that, so that it can be tried again.
     */
    bool isQueued(State & state, const StorePath & path)
    {
        auto i = state.futures.find(path);
        if (i == state.futures.end())
            return false;
        if (hasFailed(i->second)) {
            state.futures.erase(i);
            nrPending--;
            return false;
        }
        return true;
    }

    void enqueue(State & state, Item && item)
    {
        /* If we've already written or queued this path, there is
           nothing to do. This also applies when `repair` is set,
           since the first request already repaired it. */
        if (isQueued(state, item.storePath))
            return;

        state.futures.emplace(item.storePath, item.promise.get_future());
        nrPending++;
        /* A source may be big, or somebody waits for it soon. */
        if (item.add)
            state.urgent = true;
        state.items.push_back(std::move(item));
        state.queued++;
        if (state.urgent || state.items.size() == 1 || state.items.size() == batchSize)
            wakeupCV.notify_all();
    }

    /**
     * Don't let the worker thread wait for more items.
     */
    void hurry(State & state)
    {
        if (!state.items.empty() && !state.urgent) {
            state.urgent = true;
            wakeupCV.notify_all();
        }
    }

    void ensurePath(
        const StorePath & path,
        std::function<StorePath()> add,
        uint64_t size,
        std::shared_ptr<SourceAccessor> contents) override
    {
        auto state(state_.lock());

        /* Don't let sources pile up in memory. */
        state.wait(writtenCV, [&] { return state->size <= maxSize; });

        if (isQueued(*state, path))
            return;

        state->size += size;
        if (contents)
            state->contents.emplace(path, std::move(contents));
        enqueue(*state, Item{.storePath = path, .hash = Hash::dummy, .repair = NoRepair, .add = std::move(add)});
    }

    std::shared_ptr<SourceAccessor> getContents(const StorePath & path) override
    {
        auto state(state_.lock());
        return getOr(state->contents, path, nullptr);
    }

    void forgetContents(const StorePath & path) override
    {
        state_.lock()->contents.erase(path);
    }

    bool contains(const StorePath & path) override
    {
        auto state(state_.lock());
        return isQueued(*state, path);
    }

    bool isBusy() override
    {
        return nrPending;
    }

    void waitForPath(const StorePath & path) override
    {
        auto future = ({
            auto state = state_.lock();
            auto i = state->futures.find(path);
            if (i == state->futures.end())
                return;
            hurry(*state);
            i->second;
        });
        future.get();
    }

    void waitForAllPaths() override
    {
        /* Wait for the items queued before this call, but not for
           items queued concurrently by other threads, so that we
           can't be starved. */
        auto state(state_.lock());
        auto target = state->queued;
        hurry(*state);
        state.wait(writtenCV, [&] { return state->written >= target; });
        if (auto error = std::exchange(state->error, nullptr))
            std::rethrow_exception(error);
    }

    void waitForEnsuredPaths() override
    {
        auto state(state_.lock());
        auto target = state->queued;
        hurry(*state);
        state.wait(writtenCV, [&] { return state->written >= target; });
        if (auto error = std::exchange(state->ensureError, nullptr)) {
            ensureFailed = false;
            /* The error is reported now, so they can be tried again. */
            nrPending -= std::erase_if(state->futures, [](auto & i) { return hasFailed(i.second); });
            std::rethrow_exception(error);
        }
    }

    void checkEnsuredPaths() override
    {
        if (ensureFailed)
            if (auto error = state_.lock()->ensureError)
                std::rethrow_exception(error);
    }

    /**
     * Whether the store has refused something, as opposed to errors that would happen again with anything else: the
     * user has interrupted us, the connection to the daemon is gone, or the disk is full.
     */
    static bool isRefusal(std::exception_ptr error)
    {
        try {
            std::rethrow_exception(error);
        } catch (Interrupted &) {
        } catch (EndOfFile &) {
        } catch (SystemError &) {
        } catch (...) {
            return true;
        }
        return false;
    }

    /**
     * Write as much as possible of `items`, which couldn't be written together.
     */
    void writeHalves(std::span<Item> items, bool & retry, const std::exception_ptr & error)
    {
        auto n = items.size() / 2;
        for (auto half : {items.first(n), items.subspan(n)}) {
            if (retry)
                try {
                    bool ensured;
                    writePaths(half, ensured);
                    for (auto & item : half)
                        item.promise.set_value();
                    nrPending -= half.size();
                    continue;
                } catch (...) {
                    retry = isRefusal(std::current_exception());
                }
            if (retry && half.size() > 1)
                writeHalves(half, retry, error);
            else
                for (auto & item : half)
                    item.promise.set_exception(error);
        }
    }

    void writePaths(std::span<const Item> items, bool & ensured)
    {
        /* Filter out the paths that the store already has. Add temp
           roots first so that a path found to be valid cannot be
           garbage-collected before we return. */
        StorePathSet allPaths;
        for (auto & item : items)
            allPaths.insert(item.storePath);

        store->addTempRoots(allPaths);

        auto valid = store->queryValidPaths(allPaths);

        /* These don't have references, but others may refer to them. */
        for (auto & item : items)
            if (item.add && !valid.contains(item.storePath)) {
                auto storePath = item.add();
                if (storePath != item.storePath)
                    throw Error(
                        "path '%s' was added to the store as '%s'",
                        store->printStorePath(item.storePath),
                        store->printStorePath(storePath));
            }
        ensured = true;

        /* Send the remaining paths in spans that a daemon adds with one
           call, see `WorkerProto::addMultipleBatchBytes`. Items are in
           the order they were queued, so references come before the
           paths that use them. */
        bool canBatch = store.dynamic_pointer_cast<RemoteStore>() || store.dynamic_pointer_cast<LocalStore>();
        Store::PathsSource sources;
        uint64_t sourcesBytes = 0;
        RepairFlag repair = NoRepair;

        auto flush = [&]() {
            if (sources.empty())
                return;
            Activity act(*logger, lvlDebug, actUnknown, fmt("adding %d paths to the store", sources.size()));
            store->addMultipleToStore(std::move(sources), act, repair);
            sources.clear();
            sourcesBytes = 0;
            repair = NoRepair;
        };

        for (auto & item : items) {
            if (item.add || (!item.repair && valid.contains(item.storePath)))
                continue;

            if (!canBatch) {
                StringSource source(item.contents);
                auto storePath = store->addToStoreFromDump(
                    source,
                    item.storePath.name(),
                    FileSerialisationMethod::Flat,
                    ContentAddressMethod::Raw::Text,
                    HashAlgorithm::SHA256,
                    item.references,
                    item.repair,
                    item.provenance);
                assert(storePath == item.storePath);
                continue;
            }

            StringSink nar;
            dumpString(item.contents, nar);

            if (sources.size() >= WorkerProto::addMultipleBatchPaths
                || sourcesBytes + nar.s.size() > WorkerProto::addMultipleBatchBytes)
                flush();

            if (item.repair)
                repair = item.repair;

            ValidPathInfo info{item.storePath, UnkeyedValidPathInfo(*store, hashString(HashAlgorithm::SHA256, nar.s))};
            info.narSize = nar.s.size();
            info.references = item.references;
            info.ca = ContentAddress{
                .method = ContentAddressMethod::Raw::Text,
                .hash = item.hash,
            };
            info.provenance = item.provenance;

            sourcesBytes += nar.s.size();
            sources.emplace_back(std::move(info), std::make_unique<StringSource>(std::move(nar.s)));
        }

        flush();
    }

    void anchor() override;
};

void AsyncPathWriter::anchor() {}

void AsyncPathWriterImpl::anchor() {}

ref<AsyncPathWriter> AsyncPathWriter::make(ref<Store> store)
{
    return make_ref<AsyncPathWriterImpl>(store);
}

} // namespace nix
