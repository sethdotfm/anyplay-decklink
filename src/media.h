// Pure picture and audio math: colour conversion, and the samples of each frame.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "card.h"

// U Y V Y in video range to packed BGRA in full range, alpha 255. SD pictures use the BT.601
// matrix and all others BT.709. The width is even in every SDI mode.
void uyvy_to_bgra(const uint8_t* src, size_t src_row, uint8_t* dst, uint32_t width,
                  uint32_t height);

// The samples for each channel that belong to frame `n`. At 29.97 fps a frame has 1601 or 1602,
// and the frame number alone gives which. The reader and the writer use the same rule, because
// the shared memory has no field for it.
uint32_t samples_in_frame(const Mode& mode, uint64_t n);
// The most samples that one frame can have.
uint32_t samples_ceil(const Mode& mode);

// Turns packets of any size into frames of the size that `samples_in_frame` gives.
class AudioFifo {
public:
    AudioFifo(const Mode& mode, uint32_t channels);
    // Empties the queue. A rate with a varying frame size starts with one silent sample, so a
    // packet that is one sample short never puts a hole in the middle of the sound.
    void reset();
    void push(const int32_t* samples, size_t count);
    // Writes `count` samples for each channel, with silence where the queue is empty.
    void pop(int32_t* out, size_t count);

private:
    uint32_t channels_;
    bool varying_;
    size_t limit_;  // more than this is late sound: the oldest goes
    std::vector<int32_t> queue_;
};
