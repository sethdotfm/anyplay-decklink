[![DISCLOSURE: This was written by an LLM.](https://seth.fm/badges/written-by-ai.svg)](https://seth.fm/blog/ai-policy)

# anyplay-decklink

The DeckLink helper program for [AnyPlay](https://github.com/sethdotfm/anyplay). AnyPlay starts it as a separate process to use Blackmagic DeckLink cards. There is no release yet.

This repository does not contain the Blackmagic DeckLink SDK. The license of this code is MIT (`LICENSE`). The SDK has its own license.

## State

| Part | State |
| --- | --- |
| Protocol 1.0, shared memory, colour, audio, timecode, errors | Written. CI tests the built helper with fake cards on macOS and Windows |
| The SDK layer, `src/decklink_card.cpp` | Written. **Never built against the SDK and never run with a card** |

## Build and test

You need CMake 3.20, a C++17 compiler and Python 3.8 or later. You do not need the SDK.

```
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --parallel 4 --output-on-failure
```

This builds `anyplay-decklink-fake`: the whole helper with cards that exist only in memory. The top of `src/fake_card.cpp` lists its flags. AnyPlay can start it in place of the real helper.

To build the real `anyplay-decklink` too, give the folder of the SDK, version 12 or later:

```
cmake -S . -B build -DDECKLINK_SDK_DIR=/path/to/Blackmagic_DeckLink_SDK
```

Never commit a file of the SDK. The test `no_sdk` looks for them.

## Parts

| File | Owns |
| --- | --- |
| `src/card.h` | The interface to the cards. Only this separates the two versions below |
| `src/decklink_card.cpp` | The SDK. The only file that includes it |
| `src/fake_card.cpp` | The fake cards |
| `src/session.cpp` | Commands, events, state, and the frames between a card and the memory |
| `src/shm.cpp` | The named memory and its ring |
| `src/media.cpp` | YUV to BGRA, and the samples of each frame |
| `src/json.cpp`, `src/events.cpp`, `src/main.cpp` | The control pipe |

## Protocol

[ADR 0013](https://github.com/sethdotfm/anyplay/blob/main/docs/adr/0013-decklink-helper-program.md) of AnyPlay defines protocol 1.0. It leaves some points open. This helper does the following, and AnyPlay must do the same:

- **Samples in a slot.** The header has one audio size for all slots, but at 29.97 fps a frame has 1601 or 1602 samples. Slot `n` holds `floor((n+1) * R) - floor(n * R)` samples for each channel, where `n` is the write count before the slot and `R` is `48000 * fps_den / fps_num`. The rest of the audio area is zero.
- **Pace of the input.** The helper never waits for AnyPlay. After a copy of slot `n`, read the write count again. If it is `n + slots` or more, the helper may have reached the slot during the copy: drop the frame.
- **Pace of the output.** AnyPlay writes only while the write count minus the read count is less than `slots`. The output is black until the first slot. With no new slot, the last picture stays and the sound is silence.
- **Drops.** The reader raises `dropped` in the header. `status.dropped` is that number plus the frames that the card lost, since the open.
- **One card.** An open closes the card that was open. The helper checks the request first, so a wrong card or mode changes nothing. If the card itself refuses, no card is open after the error.
- **`set_mode`.** The answer names new memory. No frame flows until the next `start`.
- **Audio channels.** The helper opens 2, 8 or 16 channels: the smallest that holds the request, or the most that the card has. `opened` has the true number, and 0 means no audio. For an output it is the most that the card has.
- **`no_signal`.** The helper writes no frame in this state.
- **Name of the memory (macOS).** The helper removes the name about one second after AnyPlay first moves its counter, and at the end. The map stays good. So map the memory once for each `opened`. If AnyPlay kills the helper before that, the memory stays until the computer restarts. AnyPlay can prevent this if it calls `shm_unlink` as soon as it has the map.
- **Card ids.** `bmd-<number>` stays the same when other cards come and go. A card without a number gets `card<place>`.
- **Long card lists.** A line has a limit of 64 KiB. A card that does not fit is not in the list, and the log names it.

## Limits

- Capture is 8-bit 4:2:2, with BT.601 for SD and BT.709 for all others. HDR and BT.2020 sources show wrong colours.
- The mode comes from AnyPlay. The helper does not find the format of the source: a source in another mode shows as `no_signal`.

## Check with a card

Nobody has done these steps yet. They need the SDK, Desktop Video and a card.

1. Build with `DECKLINK_SDK_DIR` on macOS and on Windows. The test `real_hello` must pass.
2. Input: send a known picture and tone with timecode. Check colour, sound, timecode at 25, 29.97 drop-frame and 59.94, and `no_signal` when you pull the cable.
3. Output: check picture, sound, and key and fill on an external keyer. Run 10 minutes and check that `dropped` stays 0.
4. Stop, start, change the mode and close, 20 times. Then open the card in another program: it must be free.
5. Start two helpers on one card: the second must get `in_use`.
6. Unplug an external card while it runs.
