// The thin layer over the Blackmagic DeckLink SDK. This is the only file that includes it.
//
// NOT PROVEN: no one has built this file against the SDK or run it with a card. It is written
// from the public names of the API. Keep decisions out of it: they belong in session.cpp, where
// the fake cards test them.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif
#include "DeckLinkAPI.h"
#include "DeckLinkAPIVersion.h"

#include "card.h"
#include "media.h"

const char* const kHelperBuild = "anyplay-decklink " HELPER_VERSION;

namespace {

constexpr int kFramesInFlight = 4;

#ifdef _WIN32
using ApiBool = BOOL;
using ApiString = BSTR;
std::string take_string(BSTR s) {
    if (!s) return "";
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? static_cast<size_t>(n) : 0, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    if (!out.empty()) out.pop_back();
    SysFreeString(s);
    return out;
}
IDeckLinkIterator* make_iterator() {
    IDeckLinkIterator* it = nullptr;
    CoCreateInstance(CLSID_CDeckLinkIterator, nullptr, CLSCTX_ALL, IID_IDeckLinkIterator,
                     reinterpret_cast<void**>(&it));
    return it;
}
#else
using ApiBool = bool;
using ApiString = CFStringRef;
std::string take_string(CFStringRef s) {
    if (!s) return "";
    char buf[512];
    std::string out;
    if (CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8)) out = buf;
    CFRelease(s);
    return out;
}
IDeckLinkIterator* make_iterator() { return CreateDeckLinkIteratorInstance(); }
#endif

// Owns one reference.
template <class T>
class Ref {
public:
    Ref() = default;
    explicit Ref(T* p) : p_(p) {}
    Ref(Ref&& other) noexcept : p_(std::exchange(other.p_, nullptr)) {}
    Ref& operator=(Ref&& other) noexcept {
        std::swap(p_, other.p_);
        return *this;
    }
    ~Ref() { reset(); }
    void reset() {
        if (p_) std::exchange(p_, nullptr)->Release();
    }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    // For a call that returns a new reference.
    T** out() {
        reset();
        return &p_;
    }

private:
    T* p_ = nullptr;
};

template <class T>
Ref<T> query(IUnknown* from, REFIID iid) {
    Ref<T> to;
    if (from->QueryInterface(iid, reinterpret_cast<void**>(to.out())) != S_OK) return {};
    return to;
}

void check(HRESULT result, const char* step) {
    if (result == S_OK) return;
    std::fprintf(stderr, "%s failed: 0x%08lx\n", step, static_cast<unsigned long>(result));
    if (result == E_ACCESSDENIED) {
        throw CardError(Code::in_use, "Another program uses the DeckLink card.");
    }
    throw CardError(Code::io, std::string("The DeckLink card failed: ") + step + ".");
}

// Runs `use` with the bytes of a frame. SDK 14.3 moved them to an interface of their own.
template <class F>
bool with_bytes(IDeckLinkVideoFrame* frame, bool write, F use) {
    void* bytes = nullptr;
#if BLACKMAGIC_DECKLINK_API_VERSION >= 0x0e030000
    const auto buffer = query<IDeckLinkVideoBuffer>(frame, IID_IDeckLinkVideoBuffer);
    const auto access = write ? bmdBufferAccessWrite : bmdBufferAccessRead;
    if (!buffer || buffer->StartAccess(access) != S_OK) return false;
    const bool ok = buffer->GetBytes(&bytes) == S_OK && bytes;
    if (ok) use(static_cast<uint8_t*>(bytes));
    buffer->EndAccess(access);
    return ok;
#else
    (void)write;
    if (frame->GetBytes(&bytes) != S_OK || !bytes) return false;
    use(static_cast<uint8_t*>(bytes));
    return true;
#endif
}

// The four letters of a BMDDisplayMode, for example "Hp59". The id of a mode in the protocol.
std::string mode_id(BMDDisplayMode m) {
    std::string s;
    for (const int shift : {24, 16, 8, 0}) s += static_cast<char>(m >> shift & 0xFF);
    return s;
}
BMDDisplayMode mode_code(const std::string& id) {
    uint32_t code = 0;
    for (const char c : id) code = code << 8 | static_cast<unsigned char>(c);
    return static_cast<BMDDisplayMode>(code);
}

template <class Direction>
void add_modes(Direction& from, std::vector<Mode>& modes) {
    Ref<IDeckLinkDisplayModeIterator> it;
    if (from->GetDisplayModeIterator(it.out()) != S_OK) return;
    Ref<IDeckLinkDisplayMode> mode;
    while (it->Next(mode.out()) == S_OK) {
        BMDTimeValue value = 0;
        BMDTimeScale scale = 0;
        if (mode->GetFrameRate(&value, &scale) != S_OK) continue;
        const BMDFieldDominance fields = mode->GetFieldDominance();
        Mode m;
        m.id = mode_id(mode->GetDisplayMode());
        m.width = static_cast<uint32_t>(mode->GetWidth());
        m.height = static_cast<uint32_t>(mode->GetHeight());
        m.fps_num = static_cast<uint32_t>(scale);
        m.fps_den = static_cast<uint32_t>(value);
        m.interlaced = fields == bmdLowerFieldFirst || fields == bmdUpperFieldFirst;
        const bool known = std::any_of(modes.begin(), modes.end(),
                                       [&](const Mode& old) { return old.id == m.id; });
        if (!known) modes.push_back(m);
    }
}

Device describe(IDeckLink* card) {
    Device d;
    ApiString name = nullptr;
    if (card->GetDisplayName(&name) == S_OK) d.name = take_string(name);
    const auto input = query<IDeckLinkInput>(card, IID_IDeckLinkInput);
    const auto output = query<IDeckLinkOutput>(card, IID_IDeckLinkOutput);
    d.input = static_cast<bool>(input);
    d.output = static_cast<bool>(output);
    if (const auto facts = query<IDeckLinkProfileAttributes>(card, IID_IDeckLinkProfileAttributes)) {
        int64_t n = 0;
        ApiBool flag = false;
        if (facts->GetInt(BMDDeckLinkVideoIOSupport, &n) == S_OK) {
            d.input = d.input && (n & bmdDeviceSupportsCapture);
            d.output = d.output && (n & bmdDeviceSupportsPlayback);
        }
        // Fill and key on two outputs is external keying.
        if (facts->GetFlag(BMDDeckLinkSupportsExternalKeying, &flag) == S_OK) d.key_fill = flag;
        if (facts->GetInt(BMDDeckLinkMaximumAudioChannels, &n) == S_OK && n > 0) {
            d.audio_channels = static_cast<uint32_t>(n);
        }
        // Stays the same when another card comes or goes. Not every model has one.
        if (facts->GetInt(BMDDeckLinkPersistentID, &n) == S_OK && n != 0) {
            char id[32];
            std::snprintf(id, sizeof id, "bmd-%llx", static_cast<unsigned long long>(n));
            d.id = id;
        }
    }
    if (d.input) add_modes(input, d.modes);
    if (d.output) add_modes(output, d.modes);
    return d;
}

// Each card with its id. A card with no id of its own, or with one that is taken, gets its place.
template <class F>
void each_card(F use) {
    const Ref<IDeckLinkIterator> it(make_iterator());
    if (!it) return;
    std::vector<std::string> ids;
    Ref<IDeckLink> card;
    for (int place = 0; it->Next(card.out()) == S_OK; ++place) {
        Device d = describe(card.get());
        if (d.id.empty() || std::find(ids.begin(), ids.end(), d.id) != ids.end()) {
            d.id = "card" + std::to_string(place);
        }
        ids.push_back(d.id);
        use(card, d);
    }
}

Ref<IDeckLink> find_card(const std::string& id) {
    Ref<IDeckLink> found;
    each_card([&](Ref<IDeckLink>& card, const Device& d) {
        if (d.id == id) found = std::move(card);
    });
    if (!found) throw CardError(Code::no_device, "The DeckLink card is not connected.");
    return found;
}

void check_mode(HRESULT result, ApiBool supported) {
    if (result != S_OK || !supported) {
        throw CardError(Code::bad_mode, "The DeckLink card cannot use this mode.");
    }
}

// The card holds the callback objects only while their stream lives, so the count frees nothing.
template <class Callback>
class Callable : public Callback {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++count_; }
    ULONG STDMETHODCALLTYPE Release() override { return --count_; }

private:
    std::atomic<ULONG> count_{1};
};

class Input final : public Stream, Callable<IDeckLinkInputCallback> {
public:
    Input(const Ref<IDeckLink>& card, const Mode& mode, uint32_t channels, InputSink& sink)
        : input_(query<IDeckLinkInput>(card.get(), IID_IDeckLinkInput)),
          mode_(mode), channels_(channels), sink_(sink) {
        if (!input_) throw CardError(Code::no_device, "This DeckLink card has no input.");
        const BMDDisplayMode code = mode_code(mode.id);
        ApiBool supported = false;
        const HRESULT asked = input_->DoesSupportVideoMode(
            bmdVideoConnectionUnspecified, code, bmdFormat8BitYUV, bmdNoVideoInputConversion,
            bmdSupportedVideoModeDefault, nullptr, &supported);
        check_mode(asked, supported);
        check(input_->SetCallback(this), "set the input callback");
        try {
            check(input_->EnableVideoInput(code, bmdFormat8BitYUV, bmdVideoInputFlagDefault),
                  "open the video input");
            if (channels) {
                check(input_->EnableAudioInput(bmdAudioSampleRate48kHz,
                                               bmdAudioSampleType32bitInteger, channels),
                      "open the audio input");
            }
        } catch (...) {
            release();
            throw;
        }
    }
    ~Input() override {
        stop();
        release();
    }

    void start() override {
        {
            const std::lock_guard lock(mutex_);
            active_ = true;
        }
        input_->FlushStreams();
        check(input_->StartStreams(), "start the input");
    }

    void stop() override {
        {
            // After this no callback reaches the sink, whatever the driver still sends.
            const std::lock_guard lock(mutex_);
            if (!std::exchange(active_, false)) return;
        }
        input_->StopStreams();
    }

private:
    void release() {
        input_->DisableAudioInput();
        input_->DisableVideoInput();
        input_->SetCallback(nullptr);
    }

    HRESULT STDMETHODCALLTYPE VideoInputFormatChanged(BMDVideoInputFormatChangedEvents,
                                                      IDeckLinkDisplayMode*,
                                                      BMDDetectedVideoInputFormatFlags) override {
        return S_OK;  // comes only with format detection, which is off
    }

    HRESULT STDMETHODCALLTYPE VideoInputFrameArrived(IDeckLinkVideoInputFrame* video,
                                                     IDeckLinkAudioInputPacket* audio) override {
        if (!video) return S_OK;
        const std::lock_guard lock(mutex_);
        if (!active_) return S_OK;
        InputFrame f;
        BMDTimeValue time = 0, duration = 0;
        if (video->GetStreamTime(&time, &duration, mode_.fps_num) == S_OK) {
            f.index = time / mode_.fps_den;
        } else {
            f.index = index_ + 1;
        }
        index_ = f.index;
        f.signal = !(video->GetFlags() & bmdFrameHasNoInputSource);
        if (!f.signal) {
            sink_.on_frame(f);
            return S_OK;
        }
        void* samples = nullptr;
        if (audio && channels_ && audio->GetBytes(&samples) == S_OK && samples) {
            f.audio = static_cast<const int32_t*>(samples);
            f.samples = static_cast<size_t>(audio->GetSampleFrameCount());
        }
        f.timecode = timecode(video);
        f.row_bytes = static_cast<size_t>(video->GetRowBytes());
        with_bytes(video, false, [&](const uint8_t* bytes) {
            f.uyvy = bytes;
            sink_.on_frame(f);
        });
        return S_OK;
    }

    // Above 30 fps, only the high frame rate form counts each frame.
    static std::optional<Timecode> timecode(IDeckLinkVideoInputFrame* video) {
        for (const auto format : {bmdTimecodeRP188HighFrameRate, bmdTimecodeRP188Any}) {
            Ref<IDeckLinkTimecode> tc;
            if (video->GetTimecode(format, tc.out()) != S_OK || !tc) continue;
            uint8_t h = 0, m = 0, s = 0, f = 0;
            if (tc->GetComponents(&h, &m, &s, &f) != S_OK) continue;
            return Timecode{h, m, s, f, (tc->GetFlags() & bmdTimecodeIsDropFrame) != 0};
        }
        return std::nullopt;
    }

    Ref<IDeckLinkInput> input_;
    const Mode mode_;
    const uint32_t channels_;
    InputSink& sink_;
    std::mutex mutex_;
    bool active_ = false;
    int64_t index_ = -1;
};

class Output final : public Stream, Callable<IDeckLinkVideoOutputCallback> {
public:
    Output(const Ref<IDeckLink>& card, const Mode& mode, uint32_t channels, bool key_fill,
           OutputSource& source)
        : output_(query<IDeckLinkOutput>(card.get(), IID_IDeckLinkOutput)),
          mode_(mode), channels_(channels), source_(source) {
        if (!output_) throw CardError(Code::no_device, "This DeckLink card has no output.");
        const BMDDisplayMode code = mode_code(mode.id);
        ApiBool supported = false;
        const HRESULT asked = output_->DoesSupportVideoMode(
            bmdVideoConnectionUnspecified, code, bmdFormat8BitBGRA, bmdNoVideoOutputConversion,
            key_fill ? bmdSupportedVideoModeKeying : bmdSupportedVideoModeDefault, nullptr,
            &supported);
        check_mode(asked, supported);
        check(output_->SetScheduledFrameCompletionCallback(this), "set the output callback");
        try {
            check(output_->EnableVideoOutput(code, bmdVideoOutputFlagDefault),
                  "open the video output");
            if (channels) {
                check(output_->EnableAudioOutput(bmdAudioSampleRate48kHz,
                                                 bmdAudioSampleType32bitInteger, channels,
                                                 bmdAudioOutputStreamTimestamped),
                      "open the audio output");
                audio_.resize(size_t{samples_ceil(mode)} * channels);
            }
            if (key_fill) {
                keyer_ = query<IDeckLinkKeyer>(card.get(), IID_IDeckLinkKeyer);
                if (!keyer_) {
                    throw CardError(Code::bad_mode, "This DeckLink card cannot send key and fill.");
                }
                check(keyer_->Enable(true), "start key and fill");
                check(keyer_->SetLevel(255), "set the key level");
            }
            const auto width = static_cast<int32_t>(mode.width);
            for (auto& frame : frames_) {
                check(output_->CreateVideoFrame(width, static_cast<int32_t>(mode.height), width * 4,
                                                bmdFormat8BitBGRA, bmdFrameFlagDefault,
                                                frame.out()),
                      "make an output frame");
            }
        } catch (...) {
            release();
            throw;
        }
    }
    ~Output() override {
        stop();
        release();
    }

    void start() override {
        {
            const std::lock_guard lock(mutex_);
            active_ = true;
            stopped_ = false;
            frame_ = 0;
            sample_ = 0;
            for (auto& frame : frames_) send(frame.get());
        }
        check(output_->StartScheduledPlayback(0, mode_.fps_num, 1.0), "start the output");
    }

    void stop() override {
        {
            // After this no callback reaches the source.
            const std::lock_guard lock(mutex_);
            if (!std::exchange(active_, false)) return;
        }
        if (output_->StopScheduledPlayback(0, nullptr, 0) != S_OK) return;
        // The frames can be used again only after the card gave them back.
        std::unique_lock lock(mutex_);
        stopped_changed_.wait_for(lock, std::chrono::seconds(1), [&] { return stopped_; });
    }

private:
    void release() {
        if (keyer_) keyer_->Disable();
        for (auto& frame : frames_) frame.reset();
        output_->DisableAudioOutput();
        output_->DisableVideoOutput();
        output_->SetScheduledFrameCompletionCallback(nullptr);
    }

    // Fills a frame and puts it in the queue of the card. The caller holds `mutex_`.
    void send(IDeckLinkVideoFrame* frame) {
        size_t samples = 0;
        with_bytes(frame, true, [&](uint8_t* bytes) {
            samples = source_.fill(bytes, static_cast<size_t>(frame->GetRowBytes()),
                                   channels_ ? audio_.data() : nullptr);
        });
        const HRESULT sent = output_->ScheduleVideoFrame(frame, frame_ * mode_.fps_den,
                                                         mode_.fps_den, mode_.fps_num);
        if (sent != S_OK) source_.on_card_drop();
        ++frame_;
        if (channels_ && samples) {
            uint32_t written = 0;
#ifdef _WIN32
            unsigned int* const count = &written;
#else
            uint32_t* const count = &written;
#endif
            output_->ScheduleAudioSamples(audio_.data(), static_cast<uint32_t>(samples), sample_,
                                          kSampleRate, count);
            sample_ += static_cast<int64_t>(samples);
        }
    }

    HRESULT STDMETHODCALLTYPE ScheduledFrameCompleted(
        IDeckLinkVideoFrame* frame, BMDOutputFrameCompletionResult result) override {
        const std::lock_guard lock(mutex_);
        if (!active_ || result == bmdOutputFrameFlushed) return S_OK;
        if (result == bmdOutputFrameDropped) source_.on_card_drop();
        send(frame);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ScheduledPlaybackHasStopped() override {
        {
            const std::lock_guard lock(mutex_);
            stopped_ = true;
        }
        stopped_changed_.notify_all();
        return S_OK;
    }

    Ref<IDeckLinkOutput> output_;
    Ref<IDeckLinkKeyer> keyer_;
    const Mode mode_;
    const uint32_t channels_;
    OutputSource& source_;
    Ref<IDeckLinkMutableVideoFrame> frames_[kFramesInFlight];
    std::vector<int32_t> audio_;
    std::mutex mutex_;
    std::condition_variable stopped_changed_;
    bool active_ = false, stopped_ = false;
    int64_t frame_ = 0, sample_ = 0;
};

class DeckLinkCards final : public CardSystem {
public:
    bool driver() override { return static_cast<bool>(Ref<IDeckLinkIterator>(make_iterator())); }

    std::vector<Device> devices() override {
        std::vector<Device> all;
        each_card([&](Ref<IDeckLink>&, const Device& d) { all.push_back(d); });
        return all;
    }

    std::unique_ptr<Stream> open_input(const std::string& device, const Mode& mode,
                                       uint32_t channels, InputSink& sink) override {
        return std::make_unique<Input>(find_card(device), mode, channels, sink);
    }

    std::unique_ptr<Stream> open_output(const std::string& device, const Mode& mode,
                                        uint32_t channels, bool key_fill,
                                        OutputSource& source) override {
        return std::make_unique<Output>(find_card(device), mode, channels, key_fill, source);
    }
};

}  // namespace

std::unique_ptr<CardSystem> make_cards(int, char**) {
#ifdef _WIN32
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
    return std::make_unique<DeckLinkCards>();
}
