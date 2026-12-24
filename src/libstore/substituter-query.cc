#include "nix/store/substituter-query.hh"
#include "nix/store/filetransfer.hh"
#include "nix/store/http-binary-cache-store.hh"
#include "nix/util/sync.hh"

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>

#include <list>
#include <thread>

namespace nix {

namespace asio = boost::asio;

using Info = ref<const ValidPathInfo>;

/**
 * Enough for a substituter close by that has the path, even with a new
 * connection.
 */
static constexpr auto headStart = std::chrono::milliseconds(50);

/**
 * Number of path info requests in progress.
 */
static std::atomic<int> requestsInProgress{0};

/**
 * Number of requests that were not needed because another substituter
 * had the path, less those that were because no substituter had it.
 */
static std::atomic<int> requestsWasted{0};

/**
 * Whether to make a request that may turn out not to be needed.
 */
static bool mayAskEarly()
{
    const int connections = fileTransferSettings.httpConnections.get();
    /* More would only take connections away from those that are needed. */
    return requestsInProgress + requestsWasted < 4 * (connections ? connections : 25);
}

/**
 * Other stores block the calling thread, or would lose their connection
 * when their answer is not needed any more.
 */
static bool canAskEarly(Store & sub)
{
    auto http = dynamic_cast<HttpBinaryCacheStore *>(&sub);
    return http && http->config->cacheUri.scheme.starts_with("http");
}

static asio::io_context & getTimers()
{
    struct Timers
    {
        asio::io_context ctx;
        asio::executor_work_guard<asio::io_context::executor_type> guard = asio::make_work_guard(ctx);
        std::thread thread{[this] { ctx.run(); }};
    };

    /* Never destroyed, since the thread doesn't exist in forked
       children. There, substituters are asked one by one. */
    static auto * timers = new Timers;
    return timers->ctx;
}

struct SubstituterQuery::Impl : std::enable_shared_from_this<Impl>
{
    struct Request
    {
        const std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
        bool answered = false;
        std::shared_ptr<const ValidPathInfo> info;
        std::exception_ptr error;
        /** Set when it is this one's turn. */
        std::shared_ptr<Callback<Info>> callback;
    };

    struct Candidate
    {
        ref<Store> sub;
        StorePath path;
        std::shared_ptr<Request> request;
    };

    struct State
    {
        /** Those that `next()` has not been called for. */
        std::list<Candidate> candidates;
        std::shared_ptr<Request> current;
        ActivityId act = 0;
        int asked = 0;

        void cancelOthers()
        {
            for (auto & other : candidates)
                if (other.request) {
                    requestsWasted++;
                    *other.request->cancelled = true;
                    other.request.reset();
                }
        }
    };

    Sync<State> state_;

    void ask(const Candidate & candidate)
    {
        auto request = candidate.request;
        auto answered = [self = shared_from_this(), request](std::future<Info> result) {
            requestsInProgress--;
            std::shared_ptr<const ValidPathInfo> info;
            std::exception_ptr error;
            try {
                info = result.get().get_ptr();
            } catch (...) {
                error = std::current_exception();
            }
            {
                auto state(self->state_.lock());
                request->answered = true;
                request->info = info;
                request->error = error;
                if (!request->callback)
                    return;
            }
            self->deliver(*request);
        };

        requestsInProgress++;
        PushCancelFlag cancelFlag(request->cancelled);
        candidate.sub->queryPathInfo(candidate.path, {std::move(answered)});
    }

    /**
     * Pass on the answer to the current request.
     */
    void deliver(const Request & request)
    {
        {
            auto state(state_.lock());
            if (request.info)
                state->cancelOthers();
            else if (state->candidates.empty())
                requestsWasted = std::max(requestsWasted - state->asked, 0);
        }
        if (request.info)
            (*request.callback)(Info(request.info));
        else
            request.callback->rethrow(request.error);
    }

    void askOthers(const Request & current)
    {
        while (true) {
            std::optional<Candidate> candidate;
            ActivityId act;
            {
                auto state(state_.lock());
                if (current.answered || *current.cancelled)
                    return;
                for (auto & other : state->candidates) {
                    /* Those after one that is known to have the path,
                       e.g. from the disk cache, are not needed. */
                    if (other.request && other.request->info)
                        return;
                    if (!other.request && canAskEarly(*other.sub)) {
                        if (!mayAskEarly())
                            return;
                        other.request = std::make_shared<Request>();
                        candidate = other;
                        break;
                    }
                }
                act = state->act;
            }
            if (!candidate)
                return;
            PushActivity pact(act);
            ask(*candidate);
        }
    }

    void next(Callback<Info> callback)
    {
        std::optional<Candidate> candidate;
        bool isNew = false, isAnswered, missed;
        {
            auto state(state_.lock());
            candidate = std::move(state->candidates.front());
            state->candidates.pop_front();
            if (!candidate->request) {
                candidate->request = std::make_shared<Request>();
                isNew = true;
            }
            candidate->request->callback = std::make_shared<Callback<Info>>(std::move(callback));
            isAnswered = candidate->request->answered;
            missed = state->current && !state->current->info;
            state->current = candidate->request;
            state->act = getCurActivity();
            state->asked++;
        }

        auto & request = candidate->request;

        if (isAnswered)
            return deliver(*request);

        if (isNew)
            ask(*candidate);

        if (missed)
            return askOthers(*request);

        {
            auto state(state_.lock());
            if (request->answered || state->candidates.empty())
                return;
        }

        auto timer = std::make_shared<asio::steady_timer>(getTimers(), headStart);
        timer->async_wait([timer, self = shared_from_this(), request](const boost::system::error_code &) {
            self->askOthers(*request);
        });
    }
};

SubstituterQuery::SubstituterQuery()
    : impl(make_ref<Impl>())
{
}

SubstituterQuery::~SubstituterQuery()
{
    auto state(impl->state_.lock());
    if (state->current)
        *state->current->cancelled = true;
    state->cancelOthers();
}

void SubstituterQuery::add(ref<Store> sub, StorePath path)
{
    impl->state_.lock()->candidates.push_back({std::move(sub), std::move(path)});
}

bool SubstituterQuery::empty() const
{
    return impl->state_.lock()->candidates.empty();
}

std::pair<ref<Store>, StorePath> SubstituterQuery::front() const
{
    auto state(impl->state_.lock());
    auto & candidate = state->candidates.front();
    return {candidate.sub, candidate.path};
}

void SubstituterQuery::next(Callback<ref<const ValidPathInfo>> callback) noexcept
{
    impl->next(std::move(callback));
}

} // namespace nix
