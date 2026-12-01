#include "learned_kernels.hpp"

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define NBTV_AARCH64_NEON 1
#elif defined(_M_ARM64) && defined(_MSC_VER) && !defined(_M_ARM64EC) && __has_include(<arm64_neon.h>)
#include <arm64_neon.h>
#define NBTV_AARCH64_NEON 1
#endif

namespace nbtv::nn {
#if defined(NBTV_AARCH64_NEON)
namespace {

// 一個像素的四個輸出通道，各自分四路累加。四個像素共用同一組權重。
struct FourChannels {
    float32x4_t c0, c1, c2, c3;

    void accumulate(float32x4_t x, const FourChannels& w) {
        c0 = vfmaq_f32(c0, x, w.c0);
        c1 = vfmaq_f32(c1, x, w.c1);
        c2 = vfmaq_f32(c2, x, w.c2);
        c3 = vfmaq_f32(c3, x, w.c3);
    }

    void store(float* dst, const float* bias) const {
        dst[0] = vaddvq_f32(c0) + bias[0];
        dst[1] = vaddvq_f32(c1) + bias[1];
        dst[2] = vaddvq_f32(c2) + bias[2];
        dst[3] = vaddvq_f32(c3) + bias[3];
    }
};

void conv_tile_neon(const ConvTile& t) {
    // 不足四個像素、輸出通道或輸入值的一塊，沿用已處理尾端及遮罩的通用核心。
    if (t.wo % 4 != 0 || (t.oc_end - t.oc_begin) % 4 != 0 || t.seg % 4 != 0) {
        generic_kernels().conv_tile(t);
        return;
    }

    const auto per_out = static_cast<std::size_t>(t.k) * static_cast<std::size_t>(t.seg);
    const auto in_row = static_cast<std::size_t>(t.stride) * t.row_step;
    const auto out_c = static_cast<std::size_t>(t.cout);
    const auto out_row = static_cast<std::size_t>(t.wo) * out_c;
    for (int oc = t.oc_begin; oc < t.oc_end; oc += 4) {
        const float* channel_weights = t.weights + static_cast<std::size_t>(oc) * per_out;
        for (int oy = t.oy_begin; oy < t.oy_end; ++oy) {
            const float* row = t.src + static_cast<std::size_t>(oy) * in_row;
            float* out = t.dst + static_cast<std::size_t>(oy) * out_row + oc;
            for (int ox = 0; ox < t.wo; ox += 4) {
                FourChannels p0{}, p1{}, p2{}, p3{};
                const float* pixel = row + static_cast<std::size_t>(ox) * t.px_step;
                for (int ky = 0; ky < t.k; ++ky) {
                    const float* src = pixel + static_cast<std::size_t>(ky) * t.row_step;
                    const float* w = channel_weights + static_cast<std::size_t>(ky) * static_cast<std::size_t>(t.seg);
                    for (int i = 0; i < t.seg; i += 4) {
                        const FourChannels weights{vld1q_f32(w + i), vld1q_f32(w + per_out + i),
                                                   vld1q_f32(w + 2 * per_out + i), vld1q_f32(w + 3 * per_out + i)};
                        p0.accumulate(vld1q_f32(src + i), weights);
                        p1.accumulate(vld1q_f32(src + t.px_step + i), weights);
                        p2.accumulate(vld1q_f32(src + 2 * t.px_step + i), weights);
                        p3.accumulate(vld1q_f32(src + 3 * t.px_step + i), weights);
                    }
                }
                float* dst = out + static_cast<std::size_t>(ox) * out_c;
                p0.store(dst, t.bias + oc);
                p1.store(dst + out_c, t.bias + oc);
                p2.store(dst + 2 * out_c, t.bias + oc);
                p3.store(dst + 3 * out_c, t.bias + oc);
            }
        }
    }
}

}  // namespace
#endif

const Kernels* neon_kernels() {
#if defined(NBTV_AARCH64_NEON)
    static const Kernels neon{"neon4x4", conv_tile_neon, generic_kernels().gelu};
    return &neon;
#else
    return nullptr;
#endif
}

}  // namespace nbtv::nn
