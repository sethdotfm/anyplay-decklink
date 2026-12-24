// The event side of the control pipe. A thread of its own writes stdout, so a slow reader never
// holds up a callback of the card.
#pragma once

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

// Where the session puts its events. Each line is one JSON object without a newline.
struct EventSink {
    virtual ~EventSink() = default;
    // `droppable` lines (timecode, the status each second) go away when the reader is far behind.
    virtual void event(std::string line, bool droppable) = 0;
};

class PipeWriter : public EventSink {
public:
    // `on_broken` runs once on the writer thread when AnyPlay closed the pipe.
    explicit PipeWriter(std::function<void()> on_broken);
    void event(std::string line, bool droppable) override;
    // Waits until all lines are out, or until `timeout`.
    void drain(std::chrono::milliseconds timeout);

private:
    void run();
    std::function<void()> on_broken_;
    std::mutex mutex_;
    std::condition_variable wake_, empty_;
    std::deque<std::string> lines_;
    bool writing_ = false;
};
