#include "shm.h"

#include <cstdio>
#include <cstring>
#include <random>

#include "card.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#endif

static_assert(std::atomic<uint64_t>::is_always_lock_free && sizeof(std::atomic<uint64_t>) == 8);

namespace {

// The name of the live area for `unlink_live`. One card is open at a time, so one is enough.
char live_name[32];
std::atomic<bool> live{false};

// macOS allows 31 bytes for a name. The random part keeps two runs with one pid apart.
std::string new_name() {
    char buf[32];
#ifdef _WIN32
    const char* format = "anyplay-dl-%x-%08x";
    const unsigned pid = GetCurrentProcessId();
#else
    const char* format = "/anyplay-dl-%x-%08x";
    const unsigned pid = static_cast<unsigned>(getpid());
#endif
    std::random_device random;
    std::snprintf(buf, sizeof buf, format, pid, static_cast<unsigned>(random()));
    return buf;
}

}  // namespace

SharedArea::SharedArea(size_t size) : size_(size) {
    const char* const failed = "The computer has not enough shared memory for this mode.";
#ifdef _WIN32
    for (int tries = 0; tries < 8 && !handle_; ++tries) {
        name_ = new_name();
        handle_ = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                     static_cast<DWORD>(uint64_t{size} >> 32),
                                     static_cast<DWORD>(size), name_.c_str());
        if (handle_ && GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(handle_);
            handle_ = nullptr;
        }
    }
    if (!handle_) throw CardError(Code::internal, failed);
    data_ = static_cast<uint8_t*>(MapViewOfFile(handle_, FILE_MAP_ALL_ACCESS, 0, 0, size));
    if (!data_) {
        CloseHandle(handle_);
        throw CardError(Code::internal, failed);
    }
#else
    int fd = -1;
    for (int tries = 0; tries < 8 && fd < 0; ++tries) {
        name_ = new_name();
        fd = shm_open(name_.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0 && errno != EEXIST) break;
    }
    if (fd < 0) throw CardError(Code::internal, failed);
    void* map = MAP_FAILED;
    if (ftruncate(fd, static_cast<off_t>(size)) == 0) {
        map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    close(fd);
    if (map == MAP_FAILED) {
        shm_unlink(name_.c_str());
        throw CardError(Code::internal, failed);
    }
    data_ = static_cast<uint8_t*>(map);
    std::snprintf(live_name, sizeof live_name, "%s", name_.c_str());
    live = true;
#endif
}

SharedArea::~SharedArea() {
#ifdef _WIN32
    UnmapViewOfFile(data_);
    CloseHandle(handle_);
#else
    unlink_live();
    munmap(data_, size_);
#endif
}

void SharedArea::unlink_live() {
#ifndef _WIN32
    if (live.exchange(false)) shm_unlink(live_name);
#endif
}

Ring::Ring(uint8_t* base, const Layout& layout) : base_(base), layout_(layout) {
    write_header(base, layout);
}

void Ring::write_header(uint8_t* base, const Layout& layout) {
    // Every target is little-endian, as the protocol is.
    const uint32_t numbers[] = {1, layout.slots, layout.picture_bytes, layout.audio_bytes,
                                layout.channels};
    std::memset(base, 0, 64);
    std::memcpy(base, "APDL", 4);
    std::memcpy(base + 4, numbers, sizeof numbers);
}

uint8_t* Ring::begin_write() {
    uint8_t* to = slot(count(24).load(std::memory_order_relaxed));
    // The raised write count must be visible before the first new byte, so that a reader of the
    // old slot can see that it lost the race.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return to;
}

void Ring::publish() { count(24).fetch_add(1, std::memory_order_release); }

bool Ring::take(uint8_t* out, uint64_t& taken) {
    const size_t bytes = size_t{layout_.picture_bytes} + layout_.audio_bytes;
    uint64_t next = read();
    for (int tries = 0; tries < 4; ++tries) {
        uint64_t end = written();
        if (next >= end) return false;
        if (end - next > layout_.slots) {
            count(40).fetch_add(end - 1 - next, std::memory_order_relaxed);
            next = end - 1;
        }
        std::memcpy(out, slot(next), bytes);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        end = written();
        taken = next++;
        count(32).store(next, std::memory_order_release);
        // The writer passed this slot during the copy. A writer that stays at most `slots`
        // ahead of the read count, as the README asks, never gets here.
        if (end - taken <= layout_.slots) return true;
        count(40).fetch_add(1, std::memory_order_relaxed);
    }
    return false;
}
