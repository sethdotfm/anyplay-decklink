// Unit tests of the parts that need no process: JSON, colour, samples, the ring, the sessions.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "fake_card.h"
#include "json.h"
#include "media.h"
#include "session.h"
#include "shm.h"

#define CHECK(x)                                                         \
    do {                                                                 \
        if (!(x)) {                                                      \
            std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x);          \
            std::exit(1);                                                \
        }                                                                \
    } while (0)

namespace {

bool refuses(const std::string& text) {
    try {
        Json::parse(text);
        return false;
    } catch (const JsonError&) {
        return true;
    }
}

void json_reads_commands_in_any_layout() {
    const Json c = Json::parse(
        " { \"type\" : \"open_input\", \"extra\":{\"device\":\"wrong\",\"a\":[1,null,true]},"
        "\"device\":\"a\\\"b\\u00e9\\ud83d\\ude00\\n\", \"audio_channels\":8, \"key\":false }\r");
    CHECK(c.str("type") == "open_input");
    CHECK(c.str("device") == "a\"b\xC3\xA9\xF0\x9F\x98\x80\n");
    CHECK(c.u32("audio_channels") == 8);
    CHECK(!c.flag("key"));
    for (const char* bad : {"", "{", "{}x", "{\"a\"}", "[1,]", "\"\\x\"", "\"\\ud800\"", "nul", "-",
                            "1.", "\"a\nb\""}) {
        CHECK(refuses(bad));
    }
    CHECK(refuses(std::string(5000, '[')));
    for (const char* bad : {"{\"n\":-1}", "{\"n\":1.5}", "{\"n\":5e9}", "{\"n\":\"1\"}", "{}"}) {
        try {
            Json::parse(bad).u32("n");
            CHECK(false);
        } catch (const JsonError&) {
        }
    }
    CHECK(json_quote("a\"\\\n\x01") == "\"a\\\"\\\\\\u000a\\u0001\"");
}

void check_color(uint32_t height, int y, int u, int v, int r, int g, int b) {
    std::vector<uint8_t> src, dst(size_t{height} * 8);
    for (uint32_t i = 0; i < height; ++i) {
        for (const int n : {u, y, v, y, 0xEE, 0xEE}) src.push_back(static_cast<uint8_t>(n));
    }
    uyvy_to_bgra(src.data(), 6, dst.data(), 2, height);
    for (size_t p = 0; p < dst.size(); p += 4) {
        const auto near = [&](size_t at, int want) { return std::abs(dst[p + at] - want) <= 1; };
        CHECK(near(0, b) && near(1, g) && near(2, r) && dst[p + 3] == 255);
    }
}

void color_bars_convert_to_full_range() {
    for (const uint32_t height : {576u, 1080u}) {
        check_color(height, 16, 128, 128, 0, 0, 0);
        check_color(height, 235, 128, 128, 255, 255, 255);
        check_color(height, 126, 128, 128, 128, 128, 128);
        check_color(height, 255, 128, 128, 255, 255, 255);
        check_color(height, 0, 128, 128, 0, 0, 0);
    }
    // 100 % red, green and blue, with the published code values of each matrix.
    check_color(576, 81, 90, 240, 254, 0, 0);
    check_color(576, 145, 54, 34, 0, 255, 1);
    check_color(576, 41, 240, 110, 0, 0, 255);
    check_color(1080, 63, 102, 240, 255, 1, 0);
    check_color(1080, 173, 42, 26, 0, 255, 1);
    check_color(1080, 32, 240, 118, 1, 0, 255);
}

// Spread code values against the formula of the matrices, at each place in a block
// and with a row end that is not a whole block.
void color_matches_the_formula_everywhere() {
    constexpr uint32_t kWidth = 70;
    for (const uint32_t height : {576u, 1080u}) {
        const double kr = height == 576 ? 0.299 : 0.2126, kb = height == 576 ? 0.114 : 0.0722;
        std::vector<uint8_t> src(size_t{height} * kWidth * 2), dst(size_t{height} * kWidth * 4);
        for (size_t i = 0; i < src.size(); ++i) src[i] = static_cast<uint8_t>(i * 167 + i / 251);
        uyvy_to_bgra(src.data(), kWidth * 2, dst.data(), kWidth, height);
        for (size_t p = 0; p < size_t{height} * kWidth; ++p) {
            const double y = (src[p * 2 + 1] - 16) / 219.0;
            const double cb = (src[p / 2 * 4] - 128) / 224.0, cr = (src[p / 2 * 4 + 2] - 128) / 224.0;
            const double r = y + 2 * (1 - kr) * cr, b = y + 2 * (1 - kb) * cb;
            const double g = (y - kr * r - kb * b) / (1 - kr - kb);
            const double want[] = {b, g, r};
            for (size_t c = 0; c < 3; ++c) {
                const double level = want[c] < 0 ? 0 : want[c] > 1 ? 255 : want[c] * 255;
                CHECK(std::abs(dst[p * 4 + c] - level) <= 1.0);
            }
            CHECK(dst[p * 4 + 3] == 255);
        }
    }
}

const Mode k2997{"ty29", 64, 36, 30000, 1001, false};
const Mode k50{"ty50", 96, 54, 50, 1, false};

void samples_follow_the_frame_number() {
    CHECK(samples_ceil(k2997) == 1602 && samples_ceil(k50) == 960);
    uint64_t sum = 0;
    for (uint64_t n = 0; n < 30000; ++n) {
        const uint32_t s = samples_in_frame(k2997, n);
        CHECK(s == 1601 || s == 1602);
        sum += s;
        CHECK(samples_in_frame(k50, n) == 960);
    }
    CHECK(sum == uint64_t{48000} * 1001);
}

void fifo_keeps_the_sound_whole_for_every_phase() {
    for (uint64_t phase = 0; phase < 5; ++phase) {
        AudioFifo fifo(k2997, 1);
        int32_t next_in = 1, next_out = 0;
        std::vector<int32_t> in, out;
        for (uint64_t n = 0; n < 1000; ++n) {
            in.resize(samples_in_frame(k2997, n + phase));
            for (int32_t& s : in) s = next_in++;
            fifo.push(in.data(), in.size());
            out.resize(samples_in_frame(k2997, n));
            fifo.pop(out.data(), out.size());
            for (const int32_t s : out) CHECK(s == next_out++);
        }
    }
    AudioFifo fifo(k50, 2);
    int32_t few[4] = {1, 2, 3, 4}, out[6] = {9, 9, 9, 9, 9, 9};
    fifo.push(few, 2);
    fifo.pop(out, 3);
    CHECK(out[3] == 4 && out[4] == 0 && out[5] == 0);
    // Too much sound: the oldest goes, so the delay stays small.
    std::vector<int32_t> much(960 * 2 * 10, 7);
    much.back() = 8;
    fifo.push(much.data(), 9600);
    std::vector<int32_t> got(960 * 2 * 3);
    fifo.pop(got.data(), 960 * 3);
    CHECK(got.back() == 8);
}

void ring_has_the_header_of_the_protocol() {
    const Layout l{4, 16, 8, 2};
    alignas(8) uint8_t memory[64 + 4 * 24] = {};
    CHECK(l.total() == sizeof memory);
    Ring ring(memory, l);
    const uint8_t want[24] = {'A', 'P', 'D', 'L', 1, 0, 0, 0, 4, 0, 0, 0,
                              16,  0,   0,   0,   8, 0, 0, 0, 2, 0, 0, 0};
    CHECK(std::memcmp(memory, want, sizeof want) == 0);

    uint8_t out[24];
    uint64_t slot = 99;
    CHECK(!ring.take(out, slot));
    const auto put = [&](uint8_t v) {
        std::memset(ring.begin_write(), v, 24);
        ring.publish();
    };
    for (uint8_t v = 0; v < 4; ++v) put(v);
    CHECK(memory[24] == 4 && memory[64 + 24] == 1);
    // A full ring loses nothing.
    for (uint8_t v = 0; v < 4; ++v) CHECK(ring.take(out, slot) && slot == v && out[23] == v);
    CHECK(!ring.take(out, slot) && ring.dropped() == 0 && ring.read() == 4);
    // Nine behind: go to the newest and count the eight.
    for (uint8_t v = 4; v < 13; ++v) put(v);
    CHECK(ring.take(out, slot) && slot == 12 && out[0] == 12);
    CHECK(ring.dropped() == 8 && ring.read() == 13);
    // Counters that make no sense give no frame.
    const uint64_t big = ~uint64_t{0};
    std::memcpy(memory + 32, &big, 8);
    CHECK(!ring.take(out, slot));
}

void timecode_drops_frame_numbers() {
    const Timecode a = next_timecode({1, 0, 59, 29, true}, 30);
    CHECK(a.minutes == 1 && a.seconds == 0 && a.frames == 2);
    const Timecode b = next_timecode({1, 9, 59, 29, true}, 30);
    CHECK(b.minutes == 10 && b.frames == 0);
    const Timecode c = next_timecode({23, 59, 59, 29, false}, 30);
    CHECK(c.hours == 0 && c.minutes == 0 && c.frames == 0);
}

struct Lines : EventSink {
    std::mutex mutex;
    std::vector<std::string> lines;
    void event(std::string line, bool) override {
        const std::lock_guard lock(mutex);
        lines.push_back(std::move(line));
    }
    std::string last() {
        const std::lock_guard lock(mutex);
        return lines.empty() ? "" : lines.back();
    }
};

// Open, start and close at speed: a race or a deadlock between the card thread and the commands
// shows here, mostly under the thread sanitizer.
void session_survives_fast_commands() {
    const auto cards = make_cards(0, nullptr);
    Lines events;
    Session session(*cards, events);
    const std::string in =
        R"({"type":"open_input","device":"fake0","mode":"ty50","audio_channels":3})";
    for (int i = 0; i < 40; ++i) {
        CHECK(session.command(in));
        CHECK(events.last().find("\"audio_channels\":8") != std::string::npos);
        session.command(R"({"type":"start"})");
        if (i % 2) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (i % 3 == 0) session.command(R"({"type":"stop"})");
        if (i % 3 == 1) session.command(R"({"type":"set_mode","mode":"ty29"})");
    }
    CHECK(session.command(R"({"type":"close"})"));
    CHECK(!session.command(R"({"type":"bye"})"));
}

}  // namespace

int main() {
    json_reads_commands_in_any_layout();
    color_bars_convert_to_full_range();
    color_matches_the_formula_everywhere();
    samples_follow_the_frame_number();
    fifo_keeps_the_sound_whole_for_every_phase();
    ring_has_the_header_of_the_protocol();
    timecode_drops_frame_numbers();
    session_survives_fast_commands();
    std::printf("ok\n");
}
