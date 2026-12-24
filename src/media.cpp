#include "media.h"

#include <algorithm>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#else
#include <emmintrin.h>
#endif

namespace {

// Factors of the matrix times 2^13, with the video range scale in them. The sums have 5 bits of
// fraction, and the largest one stays inside 16 bits.
struct Matrix {
    int16_t rv, gu, gv, bu;
};
constexpr int16_t kLuma = 19077;  // 255 / 219 times 2^14
constexpr Matrix kBt601{13074, 3209, 6660, 16525};
constexpr Matrix kBt709{14686, 1747, 4366, 17305};

constexpr uint32_t kBlock = 16;  // pixels of one step

// Vector code by hand: UHD at 59.94 fps leaves 16.7 ms for a frame, and what the compilers made
// of a plain loop took 13 to 22 ms. SSE2 and NEON are in every CPU that the helper runs on.
#if defined(__aarch64__)

void convert(const uint8_t* src, uint8_t* dst, const Matrix& m) {
    const uint8x8x4_t in = vld4_u8(src);  // U, even Y, V, odd Y
    const auto wide = [](uint8x8_t x, uint8_t zero) {
        return vreinterpretq_s16_u16(vsubl_u8(x, vdup_n_u8(zero)));
    };
    // vqdmulh doubles, so each input is shifted by one bit less than in the SSE2 code.
    const int16x8_t u = vshlq_n_s16(wide(in.val[0], 128), 7);
    const int16x8_t v = vshlq_n_s16(wide(in.val[2], 128), 7);
    const int16x8_t db = vqdmulhq_n_s16(u, m.bu);
    const int16x8_t dg = vaddq_s16(vqdmulhq_n_s16(u, m.gu), vqdmulhq_n_s16(v, m.gv));
    const int16x8_t dr = vqdmulhq_n_s16(v, m.rv);
    uint8x8_t b[2], g[2], r[2];
    for (int k = 0; k < 2; ++k) {
        const int16x8_t y = vshlq_n_s16(wide(in.val[1 + 2 * k], 16), 6);
        const int16x8_t luma = vaddq_s16(vqdmulhq_n_s16(y, kLuma), vdupq_n_s16(16));
        b[k] = vqshrun_n_s16(vaddq_s16(luma, db), 5);
        g[k] = vqshrun_n_s16(vsubq_s16(luma, dg), 5);
        r[k] = vqshrun_n_s16(vaddq_s16(luma, dr), 5);
    }
    const auto both = [](const uint8x8_t* x) {
        const uint8x8x2_t z = vzip_u8(x[0], x[1]);
        return vcombine_u8(z.val[0], z.val[1]);
    };
    vst4q_u8(dst, (uint8x16x4_t{{both(b), both(g), both(r), vdupq_n_u8(255)}}));
}

#else

void convert(const uint8_t* src, uint8_t* dst, const Matrix& m) {
    for (int half = 0; half < 2; ++half, src += 16, dst += 32) {
        const __m128i in = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
        const __m128i chroma = _mm_slli_epi16(
            _mm_sub_epi16(_mm_and_si128(in, _mm_set1_epi16(255)), _mm_set1_epi16(128)), 8);
        const __m128i u = _mm_shufflehi_epi16(_mm_shufflelo_epi16(chroma, 0xA0), 0xA0);
        const __m128i v = _mm_shufflehi_epi16(_mm_shufflelo_epi16(chroma, 0xF5), 0xF5);
        const __m128i y =
            _mm_slli_epi16(_mm_sub_epi16(_mm_srli_epi16(in, 8), _mm_set1_epi16(16)), 7);
        const auto times = [](__m128i x, int16_t f) { return _mm_mulhi_epi16(x, _mm_set1_epi16(f)); };
        const __m128i luma = _mm_add_epi16(times(y, kLuma), _mm_set1_epi16(16));
        const __m128i b = _mm_srai_epi16(_mm_add_epi16(luma, times(u, m.bu)), 5);
        const __m128i g = _mm_srai_epi16(
            _mm_sub_epi16(luma, _mm_add_epi16(times(u, m.gu), times(v, m.gv))), 5);
        const __m128i r = _mm_srai_epi16(_mm_add_epi16(luma, times(v, m.rv)), 5);
        const __m128i bg = _mm_unpacklo_epi8(_mm_packus_epi16(b, b), _mm_packus_epi16(g, g));
        const __m128i ra = _mm_unpacklo_epi8(_mm_packus_epi16(r, r), _mm_set1_epi8(-1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), _mm_unpacklo_epi16(bg, ra));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 16), _mm_unpackhi_epi16(bg, ra));
    }
}

#endif

}  // namespace

void uyvy_to_bgra(const uint8_t* src, size_t src_row, uint8_t* dst, uint32_t width,
                  uint32_t height) {
    const Matrix& m = height <= 576 ? kBt601 : kBt709;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* const s = src + y * src_row;
        uint8_t* const d = dst + size_t{y} * width * 4;
        uint32_t x = 0;
        for (; x + kBlock <= width; x += kBlock) convert(s + size_t{x} * 2, d + size_t{x} * 4, m);
        if (x < width) {
            uint8_t in[kBlock * 2] = {}, out[kBlock * 4];
            std::memcpy(in, s + size_t{x} * 2, size_t{width - x} * 2);
            convert(in, out, m);
            std::memcpy(d + size_t{x} * 4, out, size_t{width - x} * 4);
        }
    }
}

uint32_t samples_in_frame(const Mode& mode, uint64_t n) {
    const uint64_t num = uint64_t{kSampleRate} * mode.fps_den;
    return static_cast<uint32_t>((n + 1) * num / mode.fps_num - n * num / mode.fps_num);
}

uint32_t samples_ceil(const Mode& mode) {
    const uint64_t num = uint64_t{kSampleRate} * mode.fps_den;
    return static_cast<uint32_t>((num + mode.fps_num - 1) / mode.fps_num);
}

AudioFifo::AudioFifo(const Mode& mode, uint32_t channels)
    : channels_(channels),
      varying_(uint64_t{kSampleRate} * mode.fps_den % mode.fps_num != 0),
      limit_(size_t{samples_ceil(mode)} * 3 * channels) {
    reset();
}

void AudioFifo::reset() { queue_.assign(varying_ ? channels_ : 0, 0); }

void AudioFifo::push(const int32_t* samples, size_t count) {
    if (channels_ == 0 || !samples) return;
    queue_.insert(queue_.end(), samples, samples + count * channels_);
    if (queue_.size() > limit_) {
        queue_.erase(queue_.begin(), queue_.end() - static_cast<std::ptrdiff_t>(limit_));
    }
}

void AudioFifo::pop(int32_t* out, size_t count) {
    const size_t want = count * channels_;
    const size_t have = std::min(want, queue_.size());
    std::copy_n(queue_.begin(), have, out);
    std::fill(out + have, out + want, 0);
    queue_.erase(queue_.begin(), queue_.begin() + static_cast<std::ptrdiff_t>(have));
}
