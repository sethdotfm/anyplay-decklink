// The seam between the helper and the vendor SDK. Two implementations exist: decklink_card.cpp
// (the only file that includes the SDK) and fake_card.cpp. Everything else sees only this file.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

constexpr uint32_t kSampleRate = 48000;

// The codes of the protocol's `error` message.
enum class Code { no_driver, no_device, bad_mode, in_use, io, internal };

// `what()` is plain words for the operator.
struct CardError : std::runtime_error {
    CardError(Code c, const std::string& reason) : std::runtime_error(reason), code(c) {}
    Code code;
};

struct Mode {
    std::string id;
    uint32_t width = 0, height = 0;
    uint32_t fps_num = 0, fps_den = 1;
    bool interlaced = false;
};

struct Device {
    std::string id, name;
    bool input = false, output = false, key_fill = false;
    std::vector<Mode> modes;
    uint32_t audio_channels = 0;
};

struct Timecode {
    uint32_t hours = 0, minutes = 0, seconds = 0, frames = 0;
    bool drop_frame = false;
};

// One captured frame. The pointers are valid only during the call.
struct InputFrame {
    // The frame number on the card's own clock. A gap means that the card lost frames.
    int64_t index = 0;
    // False when the card has no source. The picture and the audio are then ignored.
    bool signal = true;
    // 8-bit 4:2:2, U Y V Y, video range.
    const uint8_t* uyvy = nullptr;
    size_t row_bytes = 0;
    const int32_t* audio = nullptr;
    size_t samples = 0;  // for each channel
    std::optional<Timecode> timecode;
};

struct InputSink {
    virtual ~InputSink() = default;
    virtual void on_frame(const InputFrame& frame) = 0;
};

struct OutputSource {
    virtual ~OutputSource() = default;
    // Fills one BGRA picture and its interleaved audio. `audio` has room for
    // `samples_ceil(mode)` samples for each channel. Returns the samples for each channel.
    virtual size_t fill(uint8_t* bgra, size_t row_bytes, int32_t* audio) = 0;
    // The card did not show a frame that it had.
    virtual void on_card_drop() = 0;
};

// An open card. The callbacks run on a thread of the card, and only between `start` and the
// return of `stop`. `start` may call `fill` on the calling thread. The destructor stops and
// closes the card. `start` throws CardError.
struct Stream {
    virtual ~Stream() = default;
    virtual void start() = 0;
    virtual void stop() = 0;
};

struct CardSystem {
    virtual ~CardSystem() = default;
    virtual bool driver() = 0;
    virtual std::vector<Device> devices() = 0;
    // Both take the card but start no frames. They throw CardError.
    virtual std::unique_ptr<Stream> open_input(const std::string& device, const Mode& mode,
                                               uint32_t channels, InputSink& sink) = 0;
    virtual std::unique_ptr<Stream> open_output(const std::string& device, const Mode& mode,
                                                uint32_t channels, bool key_fill,
                                                OutputSource& source) = 0;
};

// Each implementation defines these two.
std::unique_ptr<CardSystem> make_cards(int argc, char** argv);
extern const char* const kHelperBuild;
