#include "nix/util/message-queue.hh"

#include <boost/unordered/concurrent_flat_map.hpp>
#include <nlohmann/json.hpp>

#include <list>
#include <mutex>

namespace nix {

static thread_local std::shared_ptr<MessageQueue> curQueue;

/**
 * A copy of the fields of an activity or a result, which are only
 * borrowed.
 */
struct OwnedFields
{
    std::list<std::string> keys;
    std::list<nlohmann::json> values;
    std::vector<Logger::Field> fields;
    std::vector<std::pair<std::string_view, Logger::Field>> metadata;

    Logger::Field copy(const Logger::Field & field)
    {
        if (auto json = std::get_if<const nlohmann::json *>(&field))
            return &values.emplace_back(**json);
        return field;
    }

    OwnedFields(std::span<const Logger::Field> fields_)
    {
        for (auto & field : fields_)
            fields.push_back(copy(field));
    }

    OwnedFields(Logger::Metadata metadata_)
    {
        for (auto & [key, value] : metadata_)
            metadata.emplace_back(keys.emplace_back(key), copy(value));
    }
};

/**
 * Passes on everything to another logger, except what belongs to a
 * `MessageQueue`.
 */
struct QueueingLogger final : Logger
{
    Logger & next;

    /**
     * The activities that were started in a queue.
     */
    boost::concurrent_flat_map<ActivityId, std::shared_ptr<MessageQueue>> activities;

    QueueingLogger(Logger & next)
        : next(next)
    {
    }

    std::shared_ptr<MessageQueue> getQueue(ActivityId act)
    {
        std::shared_ptr<MessageQueue> queue;
        activities.cvisit(act, [&](auto & i) { queue = i.second; });
        return queue;
    }

    void stop() override
    {
        next.stop();
    }

    void flush() override
    {
        next.flush();
    }

    void pause() override
    {
        next.pause();
    }

    void resume() override
    {
        next.resume();
    }

    bool isVerbose() override
    {
        return next.isVerbose();
    }

    void log(Verbosity lvl, std::string_view s) noexcept override
    {
        if (curQueue)
            curQueue->add([lvl, s(std::string(s))](Logger & logger) { logger.log(lvl, s); });
        else
            next.log(lvl, s);
    }

    void logEI(const ErrorInfo & ei) noexcept override
    {
        if (curQueue)
            curQueue->add([ei](Logger & logger) { logger.logEI(ei); });
        else
            next.logEI(ei);
    }

    void printException(const std::exception_ptr & ex, std::string_view programName) noexcept override
    {
        next.printException(ex, programName);
    }

    void warn(const std::string & msg) noexcept override
    {
        if (curQueue)
            curQueue->add([msg](Logger & logger) { logger.warn(msg); });
        else
            next.warn(msg);
    }

    void startActivity(
        ActivityId act,
        Verbosity lvl,
        ActivityType type,
        const std::string & s,
        std::span<const Field> fields,
        ActivityId parent) noexcept override
    {
        if (curQueue) {
            activities.emplace(act, curQueue);
            curQueue->add([=, fields(std::make_shared<OwnedFields>(fields))](Logger & logger) {
                logger.startActivity(act, lvl, type, s, fields->fields, parent);
            });
        } else
            next.startActivity(act, lvl, type, s, fields, parent);
    }

    void startActivity(
        ActivityId act,
        Verbosity lvl,
        std::string_view name,
        Metadata metadata,
        std::string_view s,
        ActivityId parent) noexcept override
    {
        if (curQueue) {
            activities.emplace(act, curQueue);
            curQueue->add(
                [=, name(std::string(name)), metadata(std::make_shared<OwnedFields>(metadata)), s(std::string(s))](
                    Logger & logger) { logger.startActivity(act, lvl, name, metadata->metadata, s, parent); });
        } else
            next.startActivity(act, lvl, name, metadata, s, parent);
    }

    void stopActivity(ActivityId act) noexcept override
    {
        if (auto queue = getQueue(act)) {
            activities.erase(act);
            queue->add([=](Logger & logger) { logger.stopActivity(act); });
        } else
            next.stopActivity(act);
    }

    void result(ActivityId act, ResultType type, std::span<const Field> fields) noexcept override
    {
        if (auto queue = getQueue(act))
            queue->add([=, fields(std::make_shared<OwnedFields>(fields))](Logger & logger) {
                logger.result(act, type, fields->fields);
            });
        else
            next.result(act, type, fields);
    }

    void result(ActivityId act, Metadata metadata) noexcept override
    {
        if (auto queue = getQueue(act))
            queue->add([=, metadata(std::make_shared<OwnedFields>(metadata))](Logger & logger) {
                logger.result(act, metadata->metadata);
            });
        else
            next.result(act, metadata);
    }

    Headers getTraceContext(ActivityId act) override
    {
        return next.getTraceContext(act);
    }

    void writeToStdout(std::string_view s) override
    {
        next.writeToStdout(s);
    }

    std::optional<char> ask(std::string_view s) override
    {
        return next.ask(s);
    }

    void setPrintBuildLogs(bool printBuildLogs) override
    {
        next.setPrintBuildLogs(printBuildLogs);
    }
};

/**
 * Return what `logger` was before we replaced it, which happens once.
 */
static Logger & installQueueingLogger()
{
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    auto queueingLogger = dynamic_cast<QueueingLogger *>(logger);
    if (!queueingLogger)
        logger = queueingLogger = new QueueingLogger(*logger);
    return queueingLogger->next;
}

MessageQueue::MessageQueue()
    : target(installQueueingLogger())
{
}

void MessageQueue::add(std::function<void(Logger &)> message)
{
    {
        auto state(state_.lock());
        if (!state->released) {
            state->messages.push_back(std::move(message));
            return;
        }
    }
    message(target);
}

void MessageQueue::release()
{
    auto state(state_.lock());
    for (auto & message : std::exchange(state->messages, {}))
        message(target);
    state->released = true;
}

std::shared_ptr<MessageQueue> MessageQueue::getCurrent()
{
    return curQueue;
}

PushMessageQueue::PushMessageQueue(std::shared_ptr<MessageQueue> queue)
    : prevQueue(std::exchange(curQueue, std::move(queue)))
{
}

PushMessageQueue::~PushMessageQueue()
{
    curQueue = prevQueue;
}

} // namespace nix
