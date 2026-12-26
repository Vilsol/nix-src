#pragma once
///@file

#include "nix/fetchers/input-cache.hh"
#include "nix/util/message-queue.hh"
#include "nix/util/sync.hh"
#include "nix/util/thread-pool.hh"

#include <atomic>
#include <future>
#include <map>
#include <set>

namespace nix {
class EvalState;
}

namespace nix::flake {

/**
 * Fetches inputs in the background, before `lockFlake()` gets to them
 * one by one. Nobody should notice, apart from the time: messages and
 * errors don't appear before `lockFlake()` needs the input, and never
 * if it doesn't.
 */
class InputPrefetcher
{
    struct Task
    {
        const fetchers::Input input;

        /**
         * Set by whoever begins with it. If no thread has yet when
         * `lockFlake()` needs the input, it doesn't wait for one.
         */
        std::atomic<bool> fetching = false, copying = false;

        std::shared_ptr<MessageQueue> fetchMessages = std::make_shared<MessageQueue>();
        std::promise<fetchers::InputCache::CachedResult> fetched;

        std::shared_ptr<MessageQueue> copyMessages = std::make_shared<MessageQueue>();
        std::promise<void> copied;
    };

    EvalState & state;
    const fetchers::UseRegistries useRegistries;

    /**
     * Inputs that `lockFlake()` hasn't asked for yet.
     */
    std::map<fetchers::Input, std::shared_ptr<Task>> tasks;

    /**
     * Everything that has been started, with registry references resolved.
     */
    std::set<fetchers::Input> resolvedInputs;

    const std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);

#ifndef _WIN32
    Sync<std::set<pthread_t>> busyThreads;
#endif

    /**
     * Must be the last member, since the threads use the others.
     */
    ThreadPool pool;

    std::optional<fetchers::InputCache::CachedResult> fetch(Task & task);

    void copy(Task & task, const fetchers::InputCache::CachedResult & fetched);

    void enqueue(std::shared_ptr<Task> task);

public:

    InputPrefetcher(EvalState & state, fetchers::UseRegistries useRegistries);

    /**
     * Cancels what is still being fetched.
     */
    ~InputPrefetcher();

    /**
     * Start to fetch inputs and to copy them to the store.
     *
     * @param inputs In the order in which `lockFlake()` needs them.
     */
    void start(const std::vector<fetchers::Input> & inputs);

    struct Result
    {
        fetchers::InputCache::CachedResult input;
        std::shared_ptr<Task> task;

        /**
         * To be called before `EvalState::mountInput()`, which would
         * copy the input to the store a second time otherwise.
         */
        void waitUntilCopied();
    };

    /**
     * Wait for `input` and return or throw what
     * `InputCache::getAccessor()` did. Return nothing if it has to be
     * fetched by the caller.
     */
    std::optional<Result> get(const fetchers::Input & input);
};

} // namespace nix::flake
