#include "nix/util/finally.hh"
#include "nix/util/message-queue.hh"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <thread>

namespace nix {

namespace {

struct RecordingLogger : Logger
{
    std::vector<std::string> events;

    void log(Verbosity lvl, std::string_view s) noexcept override
    {
        events.push_back(std::string(s));
    }

    void logEI(const ErrorInfo & ei) noexcept override
    {
        events.push_back(fmt("error %s", ei.msg.str()));
    }

    void startActivity(
        ActivityId act,
        Verbosity lvl,
        ActivityType type,
        const std::string & s,
        std::span<const Field> fields,
        ActivityId parent) noexcept override
    {
        events.push_back(fmt("start %s, %d fields", s, fields.size()));
    }

    void startActivity(
        ActivityId act,
        Verbosity lvl,
        std::string_view name,
        Metadata metadata,
        std::string_view s,
        ActivityId parent) noexcept override
    {
        auto str = fmt("start %s: %s", name, s);
        for (auto & [key, value] : metadata)
            if (auto json = std::get_if<const nlohmann::json *>(&value))
                str += fmt(", %s = %s", key, (*json)->dump());
        events.push_back(str);
    }

    void stopActivity(ActivityId act) noexcept override
    {
        events.push_back("stop");
    }

    void result(ActivityId act, ResultType type, std::span<const Field> fields) noexcept override
    {
        events.push_back(fmt("result %d", std::get<uint64_t>(fields[0])));
    }
};

class MessageQueueTest : public ::testing::Test
{
    Logger * const oldLogger = logger;

protected:
    RecordingLogger recorder;

    MessageQueueTest()
    {
        logger = &recorder;
    }

    ~MessageQueueTest() override
    {
        logger = oldLogger;
    }

    using Events = std::vector<std::string>;
};

} // namespace

TEST_F(MessageQueueTest, keepsMessagesUntilReleased)
{
    auto queue = std::make_shared<MessageQueue>();

    {
        PushMessageQueue push(queue);
        printError("one");
        logError(ErrorInfo{.level = lvlError, .msg = HintFmt("two")});
        warn("three");
    }

    printError("four");
    ASSERT_EQ(recorder.events, (Events{"four"}));

    queue->release();
    ASSERT_EQ(recorder.events.size(), 4u);
    ASSERT_EQ(recorder.events[1], "one");
    ASSERT_EQ(recorder.events[2], "error two");
    ASSERT_NE(recorder.events[3].find("three"), std::string::npos);

    PushMessageQueue push(queue);
    printError("five");
    ASSERT_EQ(recorder.events.back(), "five");
}

TEST_F(MessageQueueTest, dropsMessagesThatNobodyWants)
{
    {
        PushMessageQueue push(std::make_shared<MessageQueue>());
        Activity act(*logger, lvlInfo, actUnknown, "one");
        act.progress(1);
    }

    printError("two");
    ASSERT_EQ(recorder.events, (Events{"two"}));
}

TEST_F(MessageQueueTest, keepsResultsOfOtherThreads)
{
    auto queue = std::make_shared<MessageQueue>();

    std::unique_ptr<Activity> act;
    {
        PushMessageQueue push(queue);
        act = std::make_unique<Activity>(
            *logger, lvlInfo, actUnknown, "one", std::to_array<Logger::Field>({"x", (uint64_t) 1}));
    }

    std::thread([&]() { act->progress(2); }).join();
    ASSERT_EQ(recorder.events, Events{});

    queue->release();
    ASSERT_EQ(recorder.events, (Events{"start one, 2 fields", "result 2"}));

    act->progress(3);
    act.reset();
    ASSERT_EQ(recorder.events, (Events{"start one, 2 fields", "result 2", "result 3", "stop"}));
}

TEST_F(MessageQueueTest, copiesBorrowedFields)
{
    auto queue = std::make_shared<MessageQueue>();

    {
        PushMessageQueue push(queue);
        auto json = std::make_unique<nlohmann::json>("value");
        std::string name = "name", key = "key";
        Activity act(
            *logger,
            lvlInfo,
            name,
            std::to_array<std::pair<std::string_view, Logger::Field>>({{key, json.get()}}),
            "text");
    }

    queue->release();
    ASSERT_EQ(recorder.events, (Events{"start name: text, key = \"value\"", "stop"}));
}

} // namespace nix
