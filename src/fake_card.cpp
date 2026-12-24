// Cards that exist only in memory, for the tests and for work without the SDK.
//
// Flags: --no-driver, --no-devices, --no-timecode, --drop-frame, --many-devices,
//   --in-use            every open fails with in_use
//   --start-fails       every start fails with io
//   --no-signal A:B     frames A to B-1 have no source
//   --silent-after N    the card stops to call back after N frames
//   --lose N            the card loses frame N of an input, or reports a drop at N of an output
// An output writes one line to stderr for each frame: the CRC-32 of the picture, the samples, and
// the first and last sample of channel 0.
#include "fake_card.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "media.h"

const char* const kHelperBuild = "anyplay-decklink " HELPER_VERSION " (fake cards)";

uint8_t fake_luma(int64_t index, uint32_t row) {
    return static_cast<uint8_t>(16 + (static_cast<uint64_t>(index) + row) % 220);
}

int32_t fake_sample(uint64_t position, uint32_t channel) {
    return static_cast<int32_t>((position % 0x700000) * 256 + channel);
}

Timecode next_timecode(Timecode t, uint32_t fps) {
    if (++t.frames < fps) return t;
    t.frames = 0;
    if (++t.seconds < 60) return t;
    t.seconds = 0;
    if (++t.minutes == 60) {
        t.minutes = 0;
        t.hours = (t.hours + 1) % 24;
    }
    if (t.drop_frame && t.minutes % 10 != 0) t.frames = fps / 15;
    return t;
}

namespace {

struct Options {
    bool driver = true, devices = true, timecode = true, drop_frame = false;
    bool many = false, in_use = false, start_fails = false;
    int64_t no_signal_from = -1, no_signal_to = -1, silent_after = -1, lose = -1;
};

uint32_t crc32(const uint8_t* data, size_t size, uint32_t crc) {
    crc = ~crc;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int k = 0; k < 8; ++k) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0);
    }
    return ~crc;
}

// Calls `frame` from its own thread at the rate of the mode.
class FakeStream : public Stream {
public:
    FakeStream(const Options& options, const Mode& mode) : options_(options), mode_(mode) {}

    void start() override {
        if (options_.start_fails) throw CardError(Code::io, "The fake card did not start.");
        stop();
        ending_ = false;
        thread_ = std::thread([this] {
            const auto begin = std::chrono::steady_clock::now();
            std::unique_lock lock(mutex_);
            for (int64_t i = 0; !ending_ && i != options_.silent_after; ++i) {
                lock.unlock();
                frame(i);
                lock.lock();
                const std::chrono::nanoseconds at(1'000'000'000LL * (i + 1) * mode_.fps_den /
                                                  mode_.fps_num);
                wake_.wait_until(lock, begin + at, [&] { return ending_; });
            }
        });
    }

    void stop() override {
        {
            const std::lock_guard lock(mutex_);
            ending_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

protected:
    virtual void frame(int64_t i) = 0;
    const Options options_;
    const Mode mode_;

private:
    std::mutex mutex_;
    std::condition_variable wake_;
    bool ending_ = false;
    std::thread thread_;
};

class FakeInput final : public FakeStream {
public:
    FakeInput(const Options& options, const Mode& mode, uint32_t channels, InputSink& sink)
        : FakeStream(options, mode), channels_(channels), sink_(sink) {
        timecode_ = {1, 0, 59, 0, options.drop_frame};
        // Padding after each row, as a card can have.
        row_ = size_t{mode.width} * 2 + 32;
        picture_.assign(row_ * mode.height, 0xEE);
    }
    ~FakeInput() override { stop(); }

private:
    void frame(int64_t i) override {
        // One sample ahead of the helper's own rule, as a real card may be in its cycle.
        const uint32_t samples = samples_in_frame(mode_, static_cast<uint64_t>(i) + 3);
        const uint64_t first = position_;
        position_ += samples;
        const Timecode now = timecode_;
        timecode_ = next_timecode(now, (mode_.fps_num + mode_.fps_den - 1) / mode_.fps_den);
        if (i == options_.lose) return;

        for (uint32_t y = 0; y < mode_.height; ++y) {
            uint8_t* p = picture_.data() + y * row_;
            for (uint32_t x = 0; x < mode_.width; ++x) {
                p[2 * x] = 128;
                p[2 * x + 1] = fake_luma(i, y);
            }
        }
        audio_.resize(size_t{samples} * channels_);
        for (uint32_t s = 0; s < samples; ++s)
            for (uint32_t c = 0; c < channels_; ++c)
                audio_[size_t{s} * channels_ + c] = fake_sample(first + s, c);

        InputFrame f;
        f.index = i;
        f.signal = i < options_.no_signal_from || i >= options_.no_signal_to;
        f.uyvy = picture_.data();
        f.row_bytes = row_;
        f.audio = channels_ ? audio_.data() : nullptr;
        f.samples = samples;
        if (options_.timecode) f.timecode = now;
        sink_.on_frame(f);
    }

    const uint32_t channels_;
    InputSink& sink_;
    Timecode timecode_;
    size_t row_;
    uint64_t position_ = 0;
    std::vector<uint8_t> picture_;
    std::vector<int32_t> audio_;
};

class FakeOutput final : public FakeStream {
public:
    FakeOutput(const Options& options, const Mode& mode, uint32_t channels, OutputSource& source)
        : FakeStream(options, mode), channels_(channels), source_(source) {
        row_ = size_t{mode.width} * 4 + 64;
        picture_.assign(row_ * mode.height, 0);
        audio_.assign(size_t{samples_ceil(mode)} * channels, 0);
    }
    ~FakeOutput() override { stop(); }

private:
    void frame(int64_t i) override {
        const size_t samples =
            source_.fill(picture_.data(), row_, channels_ ? audio_.data() : nullptr);
        if (i == options_.lose) source_.on_card_drop();
        uint32_t crc = 0;
        for (uint32_t y = 0; y < mode_.height; ++y)
            crc = crc32(picture_.data() + y * row_, size_t{mode_.width} * 4, crc);
        const bool sound = channels_ && samples;
        std::fprintf(stderr, "played %lld %08x %u %d %d\n", static_cast<long long>(i), crc,
                     static_cast<unsigned>(samples), sound ? audio_[0] : 0,
                     sound ? audio_[(samples - 1) * channels_] : 0);
        std::fflush(stderr);
    }

    const uint32_t channels_;
    OutputSource& source_;
    size_t row_;
    std::vector<uint8_t> picture_;
    std::vector<int32_t> audio_;
};

class FakeCards final : public CardSystem {
public:
    explicit FakeCards(const Options& options) : options_(options) {}

    bool driver() override { return options_.driver; }

    std::vector<Device> devices() override {
        if (!options_.driver || !options_.devices) return {};
        const std::vector<Mode> modes = {
            {"Hp59", 1920, 1080, 60000, 1001, false}, {"Hp25", 1920, 1080, 25, 1, false},
            {"Hi59", 1920, 1080, 30000, 1001, true},  {"ty29", 64, 36, 30000, 1001, false},
            {"ty50", 96, 54, 50, 1, false},
        };
        std::vector<Device> all = {
            {"fake0", "Fake DeckLink \"Duo\" \xC3\xA9", true, true, true, modes, 16},
            {"fake1", "Fake Monitor", false, true, false, modes, 2},
            {"fake2", "Fake Recorder", true, false, false, modes, 0},
        };
        for (int i = 3; options_.many && i < 40; ++i) {
            Device d = all[0];
            d.id = "fake" + std::to_string(i);
            for (int k = 0; k < 4; ++k) d.modes.insert(d.modes.end(), modes.begin(), modes.end());
            all.push_back(d);
        }
        return all;
    }

    std::unique_ptr<Stream> open_input(const std::string&, const Mode& mode, uint32_t channels,
                                       InputSink& sink) override {
        check();
        return std::make_unique<FakeInput>(options_, mode, channels, sink);
    }

    std::unique_ptr<Stream> open_output(const std::string&, const Mode& mode, uint32_t channels,
                                        bool, OutputSource& source) override {
        check();
        return std::make_unique<FakeOutput>(options_, mode, channels, source);
    }

private:
    void check() const {
        if (options_.in_use) {
            throw CardError(Code::in_use, "Another program uses the DeckLink card.");
        }
    }
    const Options options_;
};

}  // namespace

std::unique_ptr<CardSystem> make_cards(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        const char* const value = i + 1 < argc ? argv[i + 1] : "";
        if (flag == "--no-driver") o.driver = false;
        if (flag == "--no-devices") o.devices = false;
        if (flag == "--no-timecode") o.timecode = false;
        if (flag == "--drop-frame") o.drop_frame = true;
        if (flag == "--many-devices") o.many = true;
        if (flag == "--in-use") o.in_use = true;
        if (flag == "--start-fails") o.start_fails = true;
        if (flag == "--silent-after") o.silent_after = std::atoll(value);
        if (flag == "--lose") o.lose = std::atoll(value);
        if (flag == "--no-signal") {
            o.no_signal_from = std::atoll(value);
            const char* const colon = std::strchr(value, ':');
            o.no_signal_to = colon ? std::atoll(colon + 1) : INT64_MAX;
        }
    }
    return std::make_unique<FakeCards>(o);
}
