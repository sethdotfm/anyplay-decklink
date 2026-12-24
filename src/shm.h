// The shared memory of protocol 1.0: a 64-byte header, then slots of one picture and its audio.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

// A named area that this process makes. Its bytes start as zero.
class SharedArea {
public:
    explicit SharedArea(size_t size);  // throws CardError
    ~SharedArea();
    SharedArea(const SharedArea&) = delete;
    SharedArea& operator=(const SharedArea&) = delete;

    const std::string& name() const { return name_; }
    size_t size() const { return size_; }
    uint8_t* data() const { return data_; }

    // Removes the name of the live area, if there is one. The maps stay. On Windows the name
    // goes with the last handle, so there is nothing to do. Safe in a signal handler.
    static void unlink_live();

private:
    std::string name_;
    size_t size_;
    uint8_t* data_ = nullptr;
#ifdef _WIN32
    void* handle_ = nullptr;
#endif
};

struct Layout {
    uint32_t slots = 0, picture_bytes = 0, audio_bytes = 0, channels = 0;
    size_t total() const { return 64 + slots * (size_t{picture_bytes} + audio_bytes); }
};

// The two ends of the ring. The layout comes from this process and never from the memory, so
// a damaged header cannot move a pointer out of the area.
class Ring {
public:
    Ring(uint8_t* base, const Layout& layout);  // writes the header
    static void write_header(uint8_t* base, const Layout& layout);

    uint64_t written() const { return count(24).load(std::memory_order_acquire); }
    uint64_t read() const { return count(32).load(std::memory_order_acquire); }
    uint64_t dropped() const { return count(40).load(std::memory_order_relaxed); }

    // Writer: the slot to fill next, then `publish` when it is full.
    uint8_t* begin_write();
    void publish();

    // Reader: copies the next slot to `out` (a picture, then its audio) and returns true, or
    // returns false when there is none. A reader that is more than `slots` behind goes to the
    // newest slot and counts the drop. A slot that the writer passed during the copy is a drop
    // too. `slot` gets the counter of the slot.
    bool take(uint8_t* out, uint64_t& slot);

private:
    std::atomic<uint64_t>& count(size_t offset) const {
        return *reinterpret_cast<std::atomic<uint64_t>*>(base_ + offset);
    }
    uint8_t* slot(uint64_t n) const {
        return base_ + 64 + (n % layout_.slots) * (size_t{layout_.picture_bytes} + layout_.audio_bytes);
    }
    uint8_t* base_;
    Layout layout_;
};
