#include "session.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>

#include "json.h"

namespace {

constexpr uint32_t kMajor = 1;
constexpr uint32_t kMinor = 0;

const char* name(Code code) {
    switch (code) {
        case Code::no_driver: return "no_driver";
        case Code::no_device: return "no_device";
        case Code::bad_mode: return "bad_mode";
        case Code::in_use: return "in_use";
        case Code::io: return "io";
        case Code::internal: break;
    }
    return "internal";
}

std::string num(uint64_t n) { return std::to_string(n); }
const char* boolean(bool b) { return b ? "true" : "false"; }

std::string device_json(const Device& d) {
    std::string out = "{\"id\":" + json_quote(d.id) + ",\"name\":" + json_quote(d.name) +
                      ",\"input\":" + boolean(d.input) + ",\"output\":" + boolean(d.output) +
                      ",\"key_fill\":" + boolean(d.key_fill) + ",\"modes\":[";
    for (size_t i = 0; i < d.modes.size(); ++i) {
        const Mode& m = d.modes[i];
        out += std::string(i ? "," : "") + "{\"id\":" + json_quote(m.id) +
               ",\"width\":" + num(m.width) + ",\"height\":" + num(m.height) +
               ",\"fps_num\":" + num(m.fps_num) + ",\"fps_den\":" + num(m.fps_den) +
               ",\"interlaced\":" + boolean(m.interlaced) + "}";
    }
    return out + "],\"audio_channels\":" + num(d.audio_channels) + "}";
}

// SDI audio goes in groups of 2, 8 or 16. The smallest that holds `wanted`, or the largest that
// the card has.
uint32_t audio_group(uint32_t wanted, uint32_t card) {
    uint32_t best = 0;
    if (wanted == 0) return 0;
    for (const uint32_t group : {2u, 8u, 16u}) {
        if (group > card) break;
        best = group;
        if (group >= wanted) break;
    }
    return best;
}

Layout layout_for(const Mode& mode, uint32_t channels) {
    Layout l;
    l.picture_bytes = mode.width * mode.height * 4;
    l.audio_bytes = samples_ceil(mode) * channels * 4;
    l.channels = channels;
    // At 60 fps, 8 slots ride out a stall of 130 ms. UHD gets 4, or it takes 265 MB.
    l.slots = l.picture_bytes > 16u * 1024 * 1024 ? 4 : 8;
    return l;
}

}  // namespace

Session::Session(CardSystem& cards, EventSink& events) : cards_(cards), events_(events) {
    ticker_ = std::thread([this] {
        std::unique_lock lock(flow_);
        while (!stop_ticker_.wait_for(lock, std::chrono::seconds(1), [&] { return ending_; })) {
            every_second();
        }
    });
}

Session::~Session() {
    stream_.reset();
    {
        const std::lock_guard lock(flow_);
        ending_ = true;
    }
    stop_ticker_.notify_all();
    ticker_.join();
}

void Session::hello() {
    events_.event("{\"type\":\"hello\",\"version\":{\"major\":" + num(kMajor) + ",\"minor\":" +
                      num(kMinor) + "},\"helper\":" + json_quote(kHelperBuild) +
                      ",\"driver\":" + boolean(cards_.driver()) + "}",
                  false);
}

void Session::error(Code code, const std::string& reason) {
    events_.event(std::string("{\"type\":\"error\",\"code\":\"") + name(code) +
                      "\",\"reason\":" + json_quote(reason) + "}",
                  false);
}

void Session::line_too_long() { error(Code::internal, "A command from AnyPlay is too long."); }

bool Session::command(const std::string& line) {
    try {
        const Json c = Json::parse(line);
        const std::string& type = c.str("type");
        if (type == "bye") return false;
        if (type == "hello") {
            const uint32_t major = c.at("version", Json::Kind::object).u32("major");
            if (major != kMajor) {
                error(Code::internal, "AnyPlay uses protocol " + num(major) +
                                          " and the plugin needs protocol " + num(kMajor) +
                                          ". Install the plugin again.");
                return false;
            }
        } else if (type == "list_devices") {
            list_devices();
        } else if (type == "open_input") {
            Request r;
            r.device = c.str("device");
            r.audio_channels = c.u32("audio_channels");
            open(r, c.str("mode"));
        } else if (type == "open_output") {
            Request r;
            r.input = false;
            r.device = c.str("device");
            r.key_fill = c.flag("key_fill");
            r.audio_channels = 16;  // the command has no field for it: as many as the card has
            open(r, c.str("mode"));
        } else if (type == "set_mode") {
            const std::string& mode = c.str("mode");
            if (!stream_) throw CardError(Code::no_device, "No DeckLink card is open.");
            open(Request(request_), mode);
        } else if (type == "start") {
            start();
        } else if (type == "stop") {
            stop();
        } else if (type == "close") {
            close();
        }
        // A type from a newer minor version is skipped, as the protocol says.
    } catch (const CardError& e) {
        error(e.code, e.what());
    } catch (const JsonError& e) {
        error(Code::internal, e.what());
    } catch (const std::bad_alloc&) {
        error(Code::internal, "The computer has not enough memory for this mode.");
    }
    return true;
}

void Session::list_devices() {
    std::string out = "{\"type\":\"devices\",\"devices\":[";
    bool first = true;
    for (const Device& d : cards_.devices()) {
        const std::string card = device_json(d);
        // AnyPlay refuses a line over 64 KiB. Losing one card is better than losing all.
        if (out.size() + card.size() + 4 > kMaxLine) {
            std::fprintf(stderr, "The list is full. %s is not in it.\n", d.name.c_str());
            continue;
        }
        out += (first ? "" : ",") + card;
        first = false;
    }
    events_.event(out + "]}", false);
}

void Session::open(const Request& request, const std::string& mode_id) {
    // Check everything first. A wrong request leaves the open card as it is.
    if (!cards_.driver()) {
        throw CardError(Code::no_driver, "Blackmagic Desktop Video is not installed.");
    }
    const std::vector<Device> devices = cards_.devices();
    const auto device = std::find_if(devices.begin(), devices.end(),
                                     [&](const Device& d) { return d.id == request.device; });
    if (device == devices.end()) {
        throw CardError(Code::no_device, "The DeckLink card is not connected.");
    }
    if (!(request.input ? device->input : device->output)) {
        throw CardError(Code::no_device, request.input ? "This DeckLink card has no input."
                                                       : "This DeckLink card has no output.");
    }
    const auto mode = std::find_if(device->modes.begin(), device->modes.end(),
                                   [&](const Mode& m) { return m.id == mode_id; });
    if (mode == device->modes.end() || mode->fps_num == 0 || mode->fps_den == 0) {
        throw CardError(Code::bad_mode, "The DeckLink card does not have this mode.");
    }
    if (request.key_fill && !device->key_fill) {
        throw CardError(Code::bad_mode, "This DeckLink card cannot send key and fill.");
    }

    close();
    const uint32_t channels = audio_group(request.audio_channels, device->audio_channels);
    const Layout layout = layout_for(*mode, channels);
    {
        const std::lock_guard lock(flow_);
        area_ = std::make_unique<SharedArea>(layout.total());
        ring_.emplace(area_->data(), layout);
        fifo_.emplace(*mode, channels);
        layout_ = layout;
        mode_ = *mode;
        input_ = request.input;
        lost_ = 0;
        if (!input_) {
            last_.assign(size_t{layout.picture_bytes} + layout.audio_bytes, 0);
            next_ = last_;
        }
    }
    try {
        stream_ = request.input ? cards_.open_input(device->id, *mode, channels, *this)
                                : cards_.open_output(device->id, *mode, channels, request.key_fill,
                                                     *this);
    } catch (...) {
        close();
        throw;
    }
    request_ = request;
    events_.event(std::string("{\"type\":\"opened\",\"role\":\"") +
                      (request.input ? "input" : "output") + "\",\"shm\":{\"name\":" +
                      json_quote(area_->name()) + ",\"size\":" + num(area_->size()) +
                      "},\"width\":" + num(mode->width) + ",\"height\":" + num(mode->height) +
                      ",\"fps_num\":" + num(mode->fps_num) + ",\"fps_den\":" + num(mode->fps_den) +
                      ",\"audio_channels\":" + num(channels) + ",\"sample_rate\":" +
                      num(kSampleRate) + "}",
                  false);
}

void Session::start() {
    if (!stream_) throw CardError(Code::no_device, "No DeckLink card is open.");
    {
        const std::lock_guard lock(flow_);
        if (running_) {
            send_status(false);
            return;
        }
        running_ = true;
        state_ = State::running;
        fifo_->reset();
        last_index_.reset();
        last_frame_ = std::chrono::steady_clock::now();
        played_ = 0;
        send_status(false);
    }
    try {
        stream_->start();
    } catch (...) {
        stop();
        throw;
    }
}

void Session::stop() {
    if (stream_) stream_->stop();
    const std::lock_guard lock(flow_);
    running_ = false;
    state_ = State::idle;
    send_status(false);
}

void Session::close() {
    const bool was_running = [&] {
        const std::lock_guard lock(flow_);
        return running_;
    }();
    if (was_running) stop();
    stream_.reset();
    const std::lock_guard lock(flow_);
    ring_.reset();
    fifo_.reset();
    area_.reset();
    last_ = {};
    next_ = {};
}

void Session::set_state(State state) {
    if (state_ == state) return;
    state_ = state;
    send_status(false);
}

void Session::send_status(bool droppable) {
    const char* const names[] = {"idle", "running", "no_signal"};
    const uint64_t dropped = lost_ + (ring_ ? ring_->dropped() : 0);
    events_.event(std::string("{\"type\":\"status\",\"state\":\"") +
                      names[static_cast<int>(state_)] + "\",\"dropped\":" + num(dropped) + "}",
                  droppable);
}

void Session::every_second() {
    // AnyPlay ends the helper with a kill, and on macOS the memory would then stay until the
    // next restart of the computer. A moved counter shows that AnyPlay has its map, so the name
    // can go.
    if (ring_ && (input_ ? ring_->read() : ring_->written()) > 0) SharedArea::unlink_live();
    if (!running_) return;
    const auto quiet = std::chrono::steady_clock::now() - last_frame_;
    if (input_ && quiet > std::chrono::seconds(1)) set_state(State::no_signal);
    send_status(true);
}

void Session::on_frame(const InputFrame& frame) {
    const std::lock_guard lock(flow_);
    if (!running_) return;
    if (last_index_ && frame.index > *last_index_ + 1) {
        lost_ += static_cast<uint64_t>(frame.index - *last_index_ - 1);
    }
    last_index_ = frame.index;
    last_frame_ = std::chrono::steady_clock::now();
    if (!frame.signal) {
        fifo_->reset();
        set_state(State::no_signal);
        return;
    }
    set_state(State::running);

    uint8_t* const slot = ring_->begin_write();
    uyvy_to_bgra(frame.uyvy, frame.row_bytes, slot, mode_.width, mode_.height);
    if (layout_.audio_bytes) {
        const uint32_t samples = samples_in_frame(mode_, ring_->written());
        const size_t used = size_t{samples} * layout_.channels * 4;
        fifo_->push(frame.audio, frame.samples);
        fifo_->pop(reinterpret_cast<int32_t*>(slot + layout_.picture_bytes), samples);
        std::memset(slot + layout_.picture_bytes + used, 0, layout_.audio_bytes - used);
    }
    ring_->publish();

    if (frame.timecode) {
        const Timecode& t = *frame.timecode;
        events_.event("{\"type\":\"timecode\",\"hours\":" + num(t.hours) + ",\"minutes\":" +
                          num(t.minutes) + ",\"seconds\":" + num(t.seconds) + ",\"frames\":" +
                          num(t.frames) + ",\"drop_frame\":" + boolean(t.drop_frame) + "}",
                      true);
    }
}

size_t Session::fill(uint8_t* bgra, size_t row_bytes, int32_t* audio) {
    const std::lock_guard lock(flow_);
    if (!running_) return 0;
    uint64_t slot = 0;
    // With no new slot, the last picture stays on air, and the sound is silence.
    if (ring_->take(next_.data(), slot)) {
        last_.swap(next_);
        fifo_->push(reinterpret_cast<const int32_t*>(last_.data() + layout_.picture_bytes),
                    samples_in_frame(mode_, slot));
    }
    const size_t row = size_t{mode_.width} * 4;
    for (uint32_t y = 0; y < mode_.height; ++y) {
        std::memcpy(bgra + y * row_bytes, last_.data() + y * row, row);
    }
    const uint32_t samples = samples_in_frame(mode_, played_++);
    if (audio) fifo_->pop(audio, samples);
    return samples;
}

void Session::on_card_drop() {
    const std::lock_guard lock(flow_);
    if (running_) ++lost_;
}
