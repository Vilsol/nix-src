#include "prefetch.hh"

#include "nix/expr/eval.hh"
#include "nix/expr/eval-settings.hh"
#include "nix/fetchers/fetch-to-store.hh"
#include "nix/fetchers/registry.hh"
#include "nix/store/filetransfer.hh"
#include "nix/util/finally.hh"
#include "nix/util/signals.hh"

#include <algorithm>

#ifndef _WIN32
#  include <signal.h>
#  include <sys/resource.h>
#endif

namespace nix::flake {

using namespace fetchers;

static size_t getMaxThreads()
{
    size_t res = 25;
    if (auto httpConnections = fileTransferSettings.httpConnections.get())
        res = std::min(res, httpConnections);
#ifndef _WIN32
    /* Up to 90 files are open while a tarball is unpacked. */
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) == 0)
        res = std::min<rlim_t>(res, limit.rlim_cur / 100);
#endif
    return res;
}

/* `ThreadPool` counts the thread that calls `process()`, which we don't do. */
InputPrefetcher::InputPrefetcher(EvalState & state, UseRegistries useRegistries)
    : state(state)
    , useRegistries(useRegistries)
    , pool(getMaxThreads() + 1)
{
}

InputPrefetcher::~InputPrefetcher()
{
    *cancelled = true;

#ifndef _WIN32
    /* Transfers notice this by themselves. Threads may also wait for a
       lock or the daemon, so wake them up. */
    struct sigaction act;
    if (sigaction(NIX_SIG_MULTI_INT, nullptr, &act) || act.sa_handler == SIG_DFL)
        return;
    while (true) {
        {
            auto threads(busyThreads.lock());
            if (threads->empty())
                break;
            for (auto & thread : *threads)
                pthread_kill(thread, NIX_SIG_MULTI_INT);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#endif
}

void InputPrefetcher::enqueue(std::shared_ptr<Task> task)
{
    pool.enqueue([this, task(std::move(task))]() {
        if (task->fetching.exchange(true))
            return;

#ifndef _WIN32
        auto thread = pthread_self();
        busyThreads.lock()->insert(thread);
        Finally notBusy([&]() { busyThreads.lock()->erase(thread); });
        unix::interruptCheck = [cancelled(cancelled)]() { return cancelled->load(); };
#endif
        PushCancelFlag cancelFlag(cancelled);

        auto fetched = fetch(*task);
        /* `mountInput()` doesn't need the hash of a lazy tree if the lock file doesn't. */
        if (fetched && !(state.settings.lazyTrees && state.settings.lazyLocks))
            copy(*task, *fetched);
    });
}

std::optional<InputCache::CachedResult> InputPrefetcher::fetch(Task & task)
{
    PushMessageQueue pushMessageQueue(task.fetchMessages);
    try {
        checkInterrupt();
        auto res = state.inputCache->getAccessor(state.fetchSettings, *state.store, task.input, useRegistries);
        task.fetched.set_value(res);
        return res;
    } catch (...) {
        task.fetched.set_exception(std::current_exception());
        return std::nullopt;
    }
}

void InputPrefetcher::copy(Task & task, const InputCache::CachedResult & fetched)
{
    if (task.copying.exchange(true))
        return;
    PushMessageQueue pushMessageQueue(task.copyMessages);
    try {
        fetchToStore(
            state.fetchSettings,
            *state.store,
            fetched.accessor,
            state.settings.lazyTrees ? FetchMode::DryRun : FetchMode::Copy,
            fetched.lockedInput.getName());
    } catch (...) {
        /* `mountInput()` tries it again and throws the error. */
    }
    task.copied.set_value();
}

void InputPrefetcher::start(const std::vector<Input> & inputs)
{
    for (auto & input : inputs) {
        auto [i, inserted] = tasks.try_emplace(input, std::make_shared<Task>(input));
        if (!inserted)
            continue;
        auto & task = i->second;

        auto resolved = input;
        if (!input.isDirect() && useRegistries != UseRegistries::No)
            try {
                {
                    /* This may download the registry, and complain if it can't. */
                    PushMessageQueue pushMessageQueue(task->fetchMessages);
                    getRegistries(state.fetchSettings, *state.store);
                }
                /* `getAccessor()` does this again. */
                PushMessageQueue ignoreMessages(std::make_shared<MessageQueue>());
                resolved = lookupInRegistries(state.fetchSettings, *state.store, input, useRegistries).first;
            } catch (Error &) {
                continue;
            }

        /* `lockFlake()` finds the same input in `inputCache` the second time. */
        if (resolved.canPrefetch() && resolvedInputs.insert(resolved).second)
            enqueue(task);
    }
}

std::optional<InputPrefetcher::Result> InputPrefetcher::get(const Input & input)
{
    auto node = tasks.extract(input);
    if (!node)
        return std::nullopt;
    auto & task = node.mapped();
    task->fetchMessages->release();
    if (!task->fetching.exchange(true))
        return std::nullopt;
    return Result{task->fetched.get_future().get(), task};
}

void InputPrefetcher::Result::waitUntilCopied()
{
    if (!task->copying.exchange(true))
        return;
    task->copyMessages->release();
    task->copied.get_future().get();
}

} // namespace nix::flake
