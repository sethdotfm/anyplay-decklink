// The state of one helper: the commands of protocol 1.0 in, events out, and the frames between
// the open card and the shared memory. It knows nothing of the SDK or of the pipe.
#pragma once

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "card.h"
#include "events.h"
#include "media.h"
#include "shm.h"

constexpr size_t kMaxLine = 64 * 1024;

class Session : InputSink, OutputSource {
public:
    Session(CardSystem& cards, EventSink& events);
    ~Session() override;

    void hello();
    // Runs one command line. Returns false when the helper must exit.
    bool command(const std::string& line);
    // AnyPlay sent a line that is over kMaxLine.
    void line_too_long();

private:
    enum class State { idle, running, no_signal };
    struct Request {
        bool input = true;
        std::string device;
        uint32_t audio_channels = 0;
        bool key_fill = false;
    };

    void list_devices();
    void open(const Request& request, const std::string& mode_id);
    void start();
    void stop();
    void close();
    void error(Code code, const std::string& reason);
    void every_second();

    // The caller holds `flow_`.
    void set_state(State state);
    void send_status(bool droppable);

    // On the thread of the card.
    void on_frame(const InputFrame& frame) override;
    size_t fill(uint8_t* bgra, size_t row_bytes, int32_t* audio) override;
    void on_card_drop() override;

    CardSystem& cards_;
    EventSink& events_;

    // Only the command thread touches these.
    Request request_;
    std::unique_ptr<Stream> stream_;

    // Everything that a callback of the card uses. Never held during a call to the card, because
    // `Stream::stop` waits for the callbacks.
    std::mutex flow_;
    std::unique_ptr<SharedArea> area_;
    std::optional<Ring> ring_;
    std::optional<AudioFifo> fifo_;
    Layout layout_;
    Mode mode_;
    bool input_ = true;
    bool running_ = false;
    State state_ = State::idle;
    uint64_t lost_ = 0;  // frames that the card lost
    std::optional<int64_t> last_index_;
    std::chrono::steady_clock::time_point last_frame_;
    uint64_t played_ = 0;               // output frames since start
    std::vector<uint8_t> last_, next_;  // output: the slot on air, and room for the next

    std::condition_variable stop_ticker_;
    bool ending_ = false;
    std::thread ticker_;
};
