#include "learned_kernels.hpp"

#include <cmath>
#include <cstring>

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

// ---------------------------------------------------------------- AArch64 雙精度有理式向量 GELU

inline float64x2_t gelu2_f64(float64x2_t x) {
    const float64x2_t limit = vdupq_n_f64(kErfLimit);
    const float64x2_t minus_limit = vdupq_n_f64(-kErfLimit);
    const float64x2_t one = vdupq_n_f64(1.0);
    const float64x2_t minus_one = vdupq_n_f64(-1.0);

    float64x2_t z = vmulq_f64(x, vdupq_n_f64(kInvSqrt2));
    // 用 IEEE 比較加位元選擇（不用 vminnm/vmaxnm），讓 NaN 原樣保留、-0.0 符號不變
    z = vbslq_f64(vcltq_f64(z, minus_limit), minus_limit, vbslq_f64(vcgtq_f64(z, limit), limit, z));
    const float64x2_t t = vmulq_f64(z, z);
    float64x2_t p = vdupq_n_f64(kErfP[6]), q = vdupq_n_f64(kErfQ[6]);
    for (int k = 5; k >= 0; --k) {
        p = vfmaq_f64(vdupq_n_f64(kErfP[k]), p, t);
        q = vfmaq_f64(vdupq_n_f64(kErfQ[k]), q, t);
    }
    float64x2_t e = vdivq_f64(vmulq_f64(z, p), q);
    e = vbslq_f64(vcgeq_f64(z, limit), one, e);
    e = vbslq_f64(vcleq_f64(z, minus_limit), minus_one, e);
    return vmulq_f64(vmulq_f64(vdupq_n_f64(0.5), x), vaddq_f64(one, e));
}

inline float32x4_t gelu4_neon(float32x4_t v) {
    const float64x2_t lo = gelu2_f64(vcvt_f64_f32(vget_low_f32(v)));
    const float64x2_t hi = gelu2_f64(vcvt_high_f64_f32(v));
    return vcombine_f32(vcvt_f32_f64(lo), vcvt_f32_f64(hi));
}

void gelu_neon(float* values, std::size_t count) {
    std::size_t i = 0;
    // 兩組四路交錯展開，隱藏雙精度除法 vdivq_f64 的管線延遲
    for (; i + 8 <= count; i += 8) {
        const float32x4_t v0 = vld1q_f32(values + i);
        const float32x4_t v1 = vld1q_f32(values + i + 4);
        vst1q_f32(values + i, gelu4_neon(v0));
        vst1q_f32(values + i + 4, gelu4_neon(v1));
    }
    for (; i + 4 <= count; i += 4) {
        vst1q_f32(values + i, gelu4_neon(vld1q_f32(values + i)));
    }
    if (i < count) {
        float last[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        for (std::size_t j = i; j < count; ++j) last[j - i] = values[j];
        vst1q_f32(last, gelu4_neon(vld1q_f32(last)));
        for (std::size_t j = i; j < count; ++j) values[j] = last[j - i];
    }
}

// ---------------------------------------------------------------- 硬體 FP16→FP32 展開輔助

inline void unpack16_fp16_neon(const std::uint16_t* p, float32x4_t& w0, float32x4_t& w1, float32x4_t& w2, float32x4_t& w3) {
    const uint16x8_t h_lo = vld1q_u16(p);
    const uint16x8_t h_hi = vld1q_u16(p + 8);
    const float16x8_t f_lo = vreinterpretq_f16_u16(h_lo);
    const float16x8_t f_hi = vreinterpretq_f16_u16(h_hi);
    w0 = vcvt_f32_f16(vget_low_f16(f_lo));
    w1 = vcvt_high_f32_f16(f_lo);
    w2 = vcvt_f32_f16(vget_low_f16(f_hi));
    w3 = vcvt_high_f32_f16(f_hi);
}

inline void store_gemm16_neon(float* dst, int valid_oc, const float* res_scale,
                              float32x4_t a0, float32x4_t a1, float32x4_t a2, float32x4_t a3) {
    if (valid_oc == 16) {
        if (res_scale == nullptr) {
            vst1q_f32(dst, a0);
            vst1q_f32(dst + 4, a1);
            vst1q_f32(dst + 8, a2);
            vst1q_f32(dst + 12, a3);
        } else {
            vst1q_f32(dst, vfmaq_f32(vld1q_f32(dst), vld1q_f32(res_scale), a0));
            vst1q_f32(dst + 4, vfmaq_f32(vld1q_f32(dst + 4), vld1q_f32(res_scale + 4), a1));
            vst1q_f32(dst + 8, vfmaq_f32(vld1q_f32(dst + 8), vld1q_f32(res_scale + 8), a2));
            vst1q_f32(dst + 12, vfmaq_f32(vld1q_f32(dst + 12), vld1q_f32(res_scale + 12), a3));
        }
    } else {
        float tmp[16];
        vst1q_f32(tmp, a0);
        vst1q_f32(tmp + 4, a1);
        vst1q_f32(tmp + 8, a2);
        vst1q_f32(tmp + 12, a3);
        if (res_scale == nullptr) {
            for (int c = 0; c < valid_oc; ++c) dst[c] = tmp[c];
        } else {
            for (int c = 0; c < valid_oc; ++c) dst[c] = std::fma(res_scale[c], tmp[c], dst[c]);
        }
    }
}

// 4 個像素 × 16 個輸出通道的外積 GEMM 微核心（16 個累加暫存器 + 硬體單週期 FCVTL 半精度展開，零水平歸約）
void gemm_fp16_neon(const GemmFp16Tile& t) {
    const auto cin = static_cast<std::size_t>(t.cin);
    const auto cout = static_cast<std::size_t>(t.cout);

    for (int oc = t.oc_begin; oc < t.oc_end; oc += kGemmBlockN) {
        const int valid_oc = (oc + kGemmBlockN <= t.oc_end) ? kGemmBlockN : (t.oc_end - oc);
        const std::uint16_t* wb_base = t.packed_w + (static_cast<std::size_t>(oc / kGemmBlockN) * cin) * kGemmBlockN;
        float b_arr[16] = {};
        if (t.bias != nullptr) {
            for (int c = 0; c < valid_oc; ++c) b_arr[c] = t.bias[oc + c];
        }
        const float32x4_t b0 = vld1q_f32(b_arr), b1 = vld1q_f32(b_arr + 4), b2 = vld1q_f32(b_arr + 8), b3 = vld1q_f32(b_arr + 12);
        const float* rs = t.res_scale != nullptr ? (t.res_scale + oc) : nullptr;

        int m = t.m_begin;
        for (; m + 4 <= t.m_end; m += 4) {
            float32x4_t c00 = b0, c01 = b1, c02 = b2, c03 = b3;
            float32x4_t c10 = b0, c11 = b1, c12 = b2, c13 = b3;
            float32x4_t c20 = b0, c21 = b1, c22 = b2, c23 = b3;
            float32x4_t c30 = b0, c31 = b1, c32 = b2, c33 = b3;

            const float* x0 = t.src + static_cast<std::size_t>(m) * cin;
            const float* x1 = x0 + cin;
            const float* x2 = x1 + cin;
            const float* x3 = x2 + cin;
            const std::uint16_t* wp = wb_base;

            std::size_t i = 0;
            for (; i + 4 <= cin; i += 4) {
                const float32x4_t vx0 = vld1q_f32(x0 + i);
                const float32x4_t vx1 = vld1q_f32(x1 + i);
                const float32x4_t vx2 = vld1q_f32(x2 + i);
                const float32x4_t vx3 = vld1q_f32(x3 + i);

                float32x4_t w0, w1, w2, w3;
                unpack16_fp16_neon(wp, w0, w1, w2, w3);
                c00 = vfmaq_laneq_f32(c00, w0, vx0, 0); c01 = vfmaq_laneq_f32(c01, w1, vx0, 0);
                c02 = vfmaq_laneq_f32(c02, w2, vx0, 0); c03 = vfmaq_laneq_f32(c03, w3, vx0, 0);
                c10 = vfmaq_laneq_f32(c10, w0, vx1, 0); c11 = vfmaq_laneq_f32(c11, w1, vx1, 0);
                c12 = vfmaq_laneq_f32(c12, w2, vx1, 0); c13 = vfmaq_laneq_f32(c13, w3, vx1, 0);
                c20 = vfmaq_laneq_f32(c20, w0, vx2, 0); c21 = vfmaq_laneq_f32(c21, w1, vx2, 0);
                c22 = vfmaq_laneq_f32(c22, w2, vx2, 0); c23 = vfmaq_laneq_f32(c23, w3, vx2, 0);
                c30 = vfmaq_laneq_f32(c30, w0, vx3, 0); c31 = vfmaq_laneq_f32(c31, w1, vx3, 0);
                c32 = vfmaq_laneq_f32(c32, w2, vx3, 0); c33 = vfmaq_laneq_f32(c33, w3, vx3, 0);

                unpack16_fp16_neon(wp + 16, w0, w1, w2, w3);
                c00 = vfmaq_laneq_f32(c00, w0, vx0, 1); c01 = vfmaq_laneq_f32(c01, w1, vx0, 1);
                c02 = vfmaq_laneq_f32(c02, w2, vx0, 1); c03 = vfmaq_laneq_f32(c03, w3, vx0, 1);
                c10 = vfmaq_laneq_f32(c10, w0, vx1, 1); c11 = vfmaq_laneq_f32(c11, w1, vx1, 1);
                c12 = vfmaq_laneq_f32(c12, w2, vx1, 1); c13 = vfmaq_laneq_f32(c13, w3, vx1, 1);
                c20 = vfmaq_laneq_f32(c20, w0, vx2, 1); c21 = vfmaq_laneq_f32(c21, w1, vx2, 1);
                c22 = vfmaq_laneq_f32(c22, w2, vx2, 1); c23 = vfmaq_laneq_f32(c23, w3, vx2, 1);
                c30 = vfmaq_laneq_f32(c30, w0, vx3, 1); c31 = vfmaq_laneq_f32(c31, w1, vx3, 1);
                c32 = vfmaq_laneq_f32(c32, w2, vx3, 1); c33 = vfmaq_laneq_f32(c33, w3, vx3, 1);

                unpack16_fp16_neon(wp + 32, w0, w1, w2, w3);
                c00 = vfmaq_laneq_f32(c00, w0, vx0, 2); c01 = vfmaq_laneq_f32(c01, w1, vx0, 2);
                c02 = vfmaq_laneq_f32(c02, w2, vx0, 2); c03 = vfmaq_laneq_f32(c03, w3, vx0, 2);
                c10 = vfmaq_laneq_f32(c10, w0, vx1, 2); c11 = vfmaq_laneq_f32(c11, w1, vx1, 2);
                c12 = vfmaq_laneq_f32(c12, w2, vx1, 2); c13 = vfmaq_laneq_f32(c13, w3, vx1, 2);
                c20 = vfmaq_laneq_f32(c20, w0, vx2, 2); c21 = vfmaq_laneq_f32(c21, w1, vx2, 2);
                c22 = vfmaq_laneq_f32(c22, w2, vx2, 2); c23 = vfmaq_laneq_f32(c23, w3, vx2, 2);
                c30 = vfmaq_laneq_f32(c30, w0, vx3, 2); c31 = vfmaq_laneq_f32(c31, w1, vx3, 2);
                c32 = vfmaq_laneq_f32(c32, w2, vx3, 2); c33 = vfmaq_laneq_f32(c33, w3, vx3, 2);

                unpack16_fp16_neon(wp + 48, w0, w1, w2, w3);
                c00 = vfmaq_laneq_f32(c00, w0, vx0, 3); c01 = vfmaq_laneq_f32(c01, w1, vx0, 3);
                c02 = vfmaq_laneq_f32(c02, w2, vx0, 3); c03 = vfmaq_laneq_f32(c03, w3, vx0, 3);
                c10 = vfmaq_laneq_f32(c10, w0, vx1, 3); c11 = vfmaq_laneq_f32(c11, w1, vx1, 3);
                c12 = vfmaq_laneq_f32(c12, w2, vx1, 3); c13 = vfmaq_laneq_f32(c13, w3, vx1, 3);
                c20 = vfmaq_laneq_f32(c20, w0, vx2, 3); c21 = vfmaq_laneq_f32(c21, w1, vx2, 3);
                c22 = vfmaq_laneq_f32(c22, w2, vx2, 3); c23 = vfmaq_laneq_f32(c23, w3, vx2, 3);
                c30 = vfmaq_laneq_f32(c30, w0, vx3, 3); c31 = vfmaq_laneq_f32(c31, w1, vx3, 3);
                c32 = vfmaq_laneq_f32(c32, w2, vx3, 3); c33 = vfmaq_laneq_f32(c33, w3, vx3, 3);
                wp += 64;
            }
            for (; i < cin; ++i, wp += 16) {
                float32x4_t w0, w1, w2, w3;
                unpack16_fp16_neon(wp, w0, w1, w2, w3);
                const float s0 = x0[i], s1 = x1[i], s2 = x2[i], s3 = x3[i];
                c00 = vfmaq_n_f32(c00, w0, s0); c01 = vfmaq_n_f32(c01, w1, s0);
                c02 = vfmaq_n_f32(c02, w2, s0); c03 = vfmaq_n_f32(c03, w3, s0);
                c10 = vfmaq_n_f32(c10, w0, s1); c11 = vfmaq_n_f32(c11, w1, s1);
                c12 = vfmaq_n_f32(c12, w2, s1); c13 = vfmaq_n_f32(c13, w3, s1);
                c20 = vfmaq_n_f32(c20, w0, s2); c21 = vfmaq_n_f32(c21, w1, s2);
                c22 = vfmaq_n_f32(c22, w2, s2); c23 = vfmaq_n_f32(c23, w3, s2);
                c30 = vfmaq_n_f32(c30, w0, s3); c31 = vfmaq_n_f32(c31, w1, s3);
                c32 = vfmaq_n_f32(c32, w2, s3); c33 = vfmaq_n_f32(c33, w3, s3);
            }

            float* dst = t.dst + static_cast<std::size_t>(m) * cout + static_cast<std::size_t>(oc);
            store_gemm16_neon(dst, valid_oc, rs, c00, c01, c02, c03);
            store_gemm16_neon(dst + cout, valid_oc, rs, c10, c11, c12, c13);
            store_gemm16_neon(dst + 2 * cout, valid_oc, rs, c20, c21, c22, c23);
            store_gemm16_neon(dst + 3 * cout, valid_oc, rs, c30, c31, c32, c33);
        }

        for (; m < t.m_end; ++m) {
            float32x4_t c0 = b0, c1 = b1, c2 = b2, c3 = b3;
            const float* xm = t.src + static_cast<std::size_t>(m) * cin;
            const std::uint16_t* wp = wb_base;
            for (std::size_t i = 0; i < cin; ++i, wp += 16) {
                float32x4_t w0, w1, w2, w3;
                unpack16_fp16_neon(wp, w0, w1, w2, w3);
                const float s = xm[i];
                c0 = vfmaq_n_f32(c0, w0, s);
                c1 = vfmaq_n_f32(c1, w1, s);
                c2 = vfmaq_n_f32(c2, w2, s);
                c3 = vfmaq_n_f32(c3, w3, s);
            }
            store_gemm16_neon(t.dst + static_cast<std::size_t>(m) * cout + static_cast<std::size_t>(oc), valid_oc, rs, c0, c1, c2, c3);
        }
    }
}

// HWC 逐通道 Depthwise 卷積（沿連續通道 16 路一組向量 FMA）
void dwconv_fp16_neon(const DwConvFp16Rows& r) {
    const auto w = static_cast<std::size_t>(r.w);
    const auto c = static_cast<std::size_t>(r.c);
    const auto cp = static_cast<std::size_t>(r.c_padded);
    const auto ks = static_cast<std::size_t>(r.k);

    for (int y = r.y_begin; y < r.y_end; ++y) {
        const int ky_lo = (y < r.pad) ? (r.pad - y) : 0;
        const int ky_hi = (y + r.k - r.pad > r.h) ? (r.h - y + r.pad) : r.k;
        for (int x = 0; x < r.w; ++x) {
            const int kx_lo = (x < r.pad) ? (r.pad - x) : 0;
            const int kx_hi = (x + r.k - r.pad > r.w) ? (r.w - x + r.pad) : r.k;
            float* dst = r.dst + (static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)) * c;

            std::size_t ch = 0;
            for (; ch + 16 <= c; ch += 16) {
                float32x4_t a0 = r.bias ? vld1q_f32(r.bias + ch) : vdupq_n_f32(0.0f);
                float32x4_t a1 = r.bias ? vld1q_f32(r.bias + ch + 4) : vdupq_n_f32(0.0f);
                float32x4_t a2 = r.bias ? vld1q_f32(r.bias + ch + 8) : vdupq_n_f32(0.0f);
                float32x4_t a3 = r.bias ? vld1q_f32(r.bias + ch + 12) : vdupq_n_f32(0.0f);

                for (int ky = ky_lo; ky < ky_hi; ++ky) {
                    const auto sy = static_cast<std::size_t>(y + ky - r.pad);
                    for (int kx = kx_lo; kx < kx_hi; ++kx) {
                        const auto sx = static_cast<std::size_t>(x + kx - r.pad);
                        const float* sp = r.src + (sy * w + sx) * c + ch;
                        const std::uint16_t* wp = r.packed_w + (static_cast<std::size_t>(ky) * ks + static_cast<std::size_t>(kx)) * cp + ch;
                        float32x4_t w0, w1, w2, w3;
                        unpack16_fp16_neon(wp, w0, w1, w2, w3);
                        a0 = vfmaq_f32(a0, vld1q_f32(sp), w0);
                        a1 = vfmaq_f32(a1, vld1q_f32(sp + 4), w1);
                        a2 = vfmaq_f32(a2, vld1q_f32(sp + 8), w2);
                        a3 = vfmaq_f32(a3, vld1q_f32(sp + 12), w3);
                    }
                }
                vst1q_f32(dst + ch, a0);
                vst1q_f32(dst + ch + 4, a1);
                vst1q_f32(dst + ch + 8, a2);
                vst1q_f32(dst + ch + 12, a3);
            }
            if (ch < c) {
                const int rem = static_cast<int>(c - ch);
                float b_tail[16] = {};
                if (r.bias) {
                    for (int j = 0; j < rem; ++j) b_tail[j] = r.bias[ch + static_cast<std::size_t>(j)];
                }
                float32x4_t a0 = vld1q_f32(b_tail), a1 = vld1q_f32(b_tail + 4), a2 = vld1q_f32(b_tail + 8), a3 = vld1q_f32(b_tail + 12);
                for (int ky = ky_lo; ky < ky_hi; ++ky) {
                    const auto sy = static_cast<std::size_t>(y + ky - r.pad);
                    for (int kx = kx_lo; kx < kx_hi; ++kx) {
                        const auto sx = static_cast<std::size_t>(x + kx - r.pad);
                        const float* sp = r.src + (sy * w + sx) * c + ch;
                        float s_tail[16] = {};
                        for (int j = 0; j < rem; ++j) s_tail[j] = sp[j];
                        const std::uint16_t* wp = r.packed_w + (static_cast<std::size_t>(ky) * ks + static_cast<std::size_t>(kx)) * cp + ch;
                        float32x4_t w0, w1, w2, w3;
                        unpack16_fp16_neon(wp, w0, w1, w2, w3);
                        a0 = vfmaq_f32(a0, vld1q_f32(s_tail), w0);
                        a1 = vfmaq_f32(a1, vld1q_f32(s_tail + 4), w1);
                        a2 = vfmaq_f32(a2, vld1q_f32(s_tail + 8), w2);
                        a3 = vfmaq_f32(a3, vld1q_f32(s_tail + 12), w3);
                    }
                }
                float out_tail[16];
                vst1q_f32(out_tail, a0);
                vst1q_f32(out_tail + 4, a1);
                vst1q_f32(out_tail + 8, a2);
                vst1q_f32(out_tail + 12, a3);
                for (int j = 0; j < rem; ++j) dst[ch + static_cast<std::size_t>(j)] = out_tail[j];
            }
        }
    }
}

}  // namespace
#endif

const Kernels* neon_kernels() {
#if defined(NBTV_AARCH64_NEON)
    static const Kernels neon{"neon4x4", conv_tile_neon, gelu_neon, gemm_fp16_neon, dwconv_fp16_neon};
    return &neon;
#else
    return nullptr;
#endif
}

}  // namespace nbtv::nn
