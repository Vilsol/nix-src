#pragma once
///@file

#include "nix/util/logging.hh"
#include "nix/util/sync.hh"

#include <functional>
#include <memory>
#include <vector>

namespace nix {

/**
 * The messages and activities of something that is done in the
 * background, before it is known whether and when it is needed. They
 * are kept until `release()` is called, and dropped if it never is.
 */
class MessageQueue
{
    friend struct QueueingLogger;

    struct State
    {
        bool released = false;
        std::vector<std::function<void(Logger &)>> messages;
    };

    Sync<State> state_;

    Logger & target;

    void add(std::function<void(Logger &)> message);

public:

    MessageQueue();

    /**
     * Pass on everything until now to the logger, in the same order,
     * and everything else as soon as it arrives.
     */
    void release();

    /**
     * The queue of this thread, if any.
     */
    static std::shared_ptr<MessageQueue> getCurrent();
};

/**
 * While this object exists, `logger` puts the messages of this thread
 * into a queue. The results of an activity always go to the queue that
 * it was started in, no matter which thread they come from.
 */
struct PushMessageQueue
{
    const std::shared_ptr<MessageQueue> prevQueue;

    PushMessageQueue(std::shared_ptr<MessageQueue> queue);

    ~PushMessageQueue();
};

} // namespace nix
