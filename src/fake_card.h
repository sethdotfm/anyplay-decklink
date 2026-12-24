// The fake cards and their test pattern. The tests use the same functions to check frames.
#pragma once

#include "card.h"

// The luma of a row of the captured frame `index`. The chroma is 128, so the picture is grey.
uint8_t fake_luma(int64_t index, uint32_t row);
// The audio is a counter that goes up by one with each sample, times 256, plus the channel.
int32_t fake_sample(uint64_t position, uint32_t channel);
// The next frame of a timecode, with the drop-frame rule.
Timecode next_timecode(Timecode t, uint32_t nominal_fps);
