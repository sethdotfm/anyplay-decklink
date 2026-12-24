#include "events.h"

#include <cstdio>
#include <utility>

namespace {
constexpr size_t kMaxQueued = 256;
}

PipeWriter::PipeWriter(std::function<void()> on_broken) : on_broken_(std::move(on_broken)) {
    // The writer lives as long as the process: a blocked write cannot be joined.
    std::thread([this] { run(); }).detach();
}

void PipeWriter::event(std::string line, bool droppable) {
    const std::lock_guard lock(mutex_);
    if (droppable && lines_.size() >= kMaxQueued) return;
    lines_.push_back(std::move(line));
    wake_.notify_one();
}

void PipeWriter::drain(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    empty_.wait_for(lock, timeout, [&] { return lines_.empty() && !writing_; });
}

void PipeWriter::run() {
    std::unique_lock lock(mutex_);
    for (;;) {
        wake_.wait(lock, [&] { return !lines_.empty(); });
        std::string line = std::move(lines_.front());
        lines_.pop_front();
        writing_ = true;
        lock.unlock();
        line += '\n';
        if (std::fwrite(line.data(), 1, line.size(), stdout) != line.size() ||
            std::fflush(stdout) != 0) {
            on_broken_();
            return;
        }
        lock.lock();
        writing_ = false;
        if (lines_.empty()) empty_.notify_all();
    }
}
