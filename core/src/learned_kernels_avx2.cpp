// 卷積的內積、預排 FP16 外積 GEMM、HWC Depthwise 卷積與 GELU 在 x86-64 上用 AVX2、FMA 與 F16C 的寫法（learned_kernels.hpp）。
// 別的處理器上這個檔案是空的。
//
// 注意：這個檔案在 MSVC 上整個照 /arch:AVX2 編譯（core/CMakeLists.txt），所以裡面不可以引用會產生行內函式的標頭
// （<vector>、<algorithm>、<cmath> 這些），也不可以定義別的檔案會用到的行內函式——連結器同名的只留一份，
// 留到這裡編的那一份的話，沒有 AVX2 的電腦一執行到就當掉。GCC 與 Clang 不靠編譯選項，只有標了 NBTV_AVX2 的函式照 AVX2+FMA+F16C 編。
#include "learned_kernels.hpp"

#if defined(__x86_64__) || defined(_M_X64)

#include <immintrin.h>

#include <cstddef>
#include <cstdint>

#if defined(__GNUC__) || defined(__clang__)
#define NBTV_AVX2 __attribute__((target("avx2,fma,f16c")))
#else
#define NBTV_AVX2
#endif

namespace nbtv::nn {

namespace {

// 前 8 個全是 1、後 8 個是 0：從第 8 − count 個讀起，就是「前 count 路有效」的遮罩
alignas(32) const std::int32_t kMaskTable[16] = {-1, -1, -1, -1, -1, -1, -1, -1, 0, 0, 0, 0, 0, 0, 0, 0};

NBTV_AVX2 inline __m256i lane_mask(int count) {
    return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(kMaskTable + 8 - count));
}

// 十六路加成一個數（lo 是第 0–7 路，hi 是第 8–15 路）：兩兩相加四次，順序和一般寫法的 sum_lanes 相同
NBTV_AVX2 inline float sum16(__m256 lo, __m256 hi) {
    const __m256 b = _mm256_add_ps(lo, hi);                                                // b[j] = a[j] + a[j + 8]
    const __m128 c = _mm_add_ps(_mm256_castps256_ps128(b), _mm256_extractf128_ps(b, 1));  // c[j] = b[j] + b[j + 4]
    const __m128 d = _mm_add_ps(c, _mm_movehl_ps(c, c));                                   // d[0] = c[0] + c[2]，d[1] = c[1] + c[3]
    return _mm_cvtss_f32(_mm_add_ss(d, _mm_shuffle_ps(d, d, 1)));                          // d[0] + d[1]
}

// 三個相鄰輸出像素 × 兩個輸出通道：12 個 YMM 累加暫存器 + 2 個權重暫存器 + 2 個輸入暫存器 = 16 個 YMM（零溢位），
// 權重從快取讀取的次數直接降為 1/3，而且每個像素／通道的 16 路累加與 sum16 順序和原本逐位元相同！
NBTV_AVX2 inline void pixel3_dot2(const float* in0, std::size_t px_step, std::size_t row_step, const float* w0, const float* w1,
                                  int rows, int n, float out0[2], float out1[2], float out2[2]) {
    __m256 p0c0l = _mm256_setzero_ps(), p0c0h = p0c0l, p0c1l = p0c0l, p0c1h = p0c0l;
    __m256 p1c0l = p0c0l, p1c0h = p0c0l, p1c1l = p0c0l, p1c1h = p0c0l;
    __m256 p2c0l = p0c0l, p2c0h = p0c0l, p2c1l = p0c0l, p2c1h = p0c0l;
    for (int r = 0; r < rows; ++r) {
        const float* x0 = in0 + static_cast<std::size_t>(r) * row_step;
        const float* x1 = x0 + px_step;
        const float* x2 = x1 + px_step;
        const std::size_t off = static_cast<std::size_t>(r) * static_cast<std::size_t>(n);
        const float* q0 = w0 + off;
        const float* q1 = w1 + off;
        for (int i = 0; i + 16 <= n; i += 16) {
            const __m256 w0l = _mm256_loadu_ps(q0 + i), w0h = _mm256_loadu_ps(q0 + i + 8);
            const __m256 w1l = _mm256_loadu_ps(q1 + i), w1h = _mm256_loadu_ps(q1 + i + 8);

            __m256 xl = _mm256_loadu_ps(x0 + i), xh = _mm256_loadu_ps(x0 + i + 8);
            p0c0l = _mm256_fmadd_ps(xl, w0l, p0c0l);
            p0c0h = _mm256_fmadd_ps(xh, w0h, p0c0h);
            p0c1l = _mm256_fmadd_ps(xl, w1l, p0c1l);
            p0c1h = _mm256_fmadd_ps(xh, w1h, p0c1h);

            xl = _mm256_loadu_ps(x1 + i);
            xh = _mm256_loadu_ps(x1 + i + 8);
            p1c0l = _mm256_fmadd_ps(xl, w0l, p1c0l);
            p1c0h = _mm256_fmadd_ps(xh, w0h, p1c0h);
            p1c1l = _mm256_fmadd_ps(xl, w1l, p1c1l);
            p1c1h = _mm256_fmadd_ps(xh, w1h, p1c1h);

            xl = _mm256_loadu_ps(x2 + i);
            xh = _mm256_loadu_ps(x2 + i + 8);
            p2c0l = _mm256_fmadd_ps(xl, w0l, p2c0l);
            p2c0h = _mm256_fmadd_ps(xh, w0h, p2c0h);
            p2c1l = _mm256_fmadd_ps(xl, w1l, p2c1l);
            p2c1h = _mm256_fmadd_ps(xh, w1h, p2c1h);
        }
    }
    out0[0] = sum16(p0c0l, p0c0h);
    out0[1] = sum16(p0c1l, p0c1h);
    out1[0] = sum16(p1c0l, p1c0h);
    out1[1] = sum16(p1c1l, p1c1h);
    out2[0] = sum16(p2c0l, p2c0h);
    out2[1] = sum16(p2c1l, p2c1h);
}

// 一個輸出像素、兩個輸出通道（供 ox 尾端 1–2 個像素用）
NBTV_AVX2 inline void pixel1_dot2(const float* in, std::size_t row_step, const float* w0, const float* w1,
                                  int rows, int n, float out[2]) {
    __m256 a0l = _mm256_setzero_ps(), a0h = a0l, a1l = a0l, a1h = a0l;
    for (int r = 0; r < rows; ++r) {
        const float* x = in + static_cast<std::size_t>(r) * row_step;
        const std::size_t off = static_cast<std::size_t>(r) * static_cast<std::size_t>(n);
        const float* p0 = w0 + off;
        const float* p1 = w1 + off;
        for (int i = 0; i + 16 <= n; i += 16) {
            const __m256 xl = _mm256_loadu_ps(x + i), xh = _mm256_loadu_ps(x + i + 8);
            a0l = _mm256_fmadd_ps(xl, _mm256_loadu_ps(p0 + i), a0l);
            a0h = _mm256_fmadd_ps(xh, _mm256_loadu_ps(p0 + i + 8), a0h);
            a1l = _mm256_fmadd_ps(xl, _mm256_loadu_ps(p1 + i), a1l);
            a1h = _mm256_fmadd_ps(xh, _mm256_loadu_ps(p1 + i + 8), a1h);
        }
    }
    out[0] = sum16(a0l, a0h);
    out[1] = sum16(a1l, a1h);
}

// 四組權重每一列的尾巴，補零湊成 16 個（和一般寫法的 Tails4 一樣）
struct Tails4 {
    float w[4][kConvTailRows][16];
};

NBTV_AVX2 inline void pixel_dot4_ragged(const float* in, std::size_t row_step, const float* w0, const float* w1, const float* w2,
                                        const float* w3, const Tails4& tails, int rows, int n, float out[4]) {
    const int rem = n % 16, full = n - rem;
    const __m256 keep_l = _mm256_castsi256_ps(lane_mask(rem < 8 ? rem : 8)), keep_h = _mm256_castsi256_ps(lane_mask(rem > 8 ? rem - 8 : 0));
    __m256 a0l = _mm256_setzero_ps(), a0h = a0l, a1l = a0l, a1h = a0l, a2l = a0l, a2h = a0l, a3l = a0l, a3h = a0l;
    for (int r = 0; r < rows; ++r) {
        const float* x = in + static_cast<std::size_t>(r) * row_step;
        const std::size_t off = static_cast<std::size_t>(r) * static_cast<std::size_t>(n);
        const float* p0 = w0 + off;
        const float* p1 = w1 + off;
        const float* p2 = w2 + off;
        const float* p3 = w3 + off;
        for (int i = 0; i < full; i += 16) {
            const __m256 xl = _mm256_loadu_ps(x + i), xh = _mm256_loadu_ps(x + i + 8);
            a0l = _mm256_fmadd_ps(xl, _mm256_loadu_ps(p0 + i), a0l);
            a0h = _mm256_fmadd_ps(xh, _mm256_loadu_ps(p0 + i + 8), a0h);
            a1l = _mm256_fmadd_ps(xl, _mm256_loadu_ps(p1 + i), a1l);
            a1h = _mm256_fmadd_ps(xh, _mm256_loadu_ps(p1 + i + 8), a1h);
            a2l = _mm256_fmadd_ps(xl, _mm256_loadu_ps(p2 + i), a2l);
            a2h = _mm256_fmadd_ps(xh, _mm256_loadu_ps(p2 + i + 8), a2h);
            a3l = _mm256_fmadd_ps(xl, _mm256_loadu_ps(p3 + i), a3l);
            a3h = _mm256_fmadd_ps(xh, _mm256_loadu_ps(p3 + i + 8), a3h);
        }
        const __m256 xl = _mm256_and_ps(_mm256_loadu_ps(x + full), keep_l), xh = _mm256_and_ps(_mm256_loadu_ps(x + full + 8), keep_h);
        a0l = _mm256_fmadd_ps(xl, _mm256_loadu_ps(tails.w[0][r]), a0l);
        a0h = _mm256_fmadd_ps(xh, _mm256_loadu_ps(tails.w[0][r] + 8), a0h);
        a1l = _mm256_fmadd_ps(xl, _mm256_loadu_ps(tails.w[1][r]), a1l);
        a1h = _mm256_fmadd_ps(xh, _mm256_loadu_ps(tails.w[1][r] + 8), a1h);
        a2l = _mm256_fmadd_ps(xl, _mm256_loadu_ps(tails.w[2][r]), a2l);
        a2h = _mm256_fmadd_ps(xh, _mm256_loadu_ps(tails.w[2][r] + 8), a2h);
        a3l = _mm256_fmadd_ps(xl, _mm256_loadu_ps(tails.w[3][r]), a3l);
        a3h = _mm256_fmadd_ps(xh, _mm256_loadu_ps(tails.w[3][r] + 8), a3h);
    }
    out[0] = sum16(a0l, a0h);
    out[1] = sum16(a1l, a1h);
    out[2] = sum16(a2l, a2h);
    out[3] = sum16(a3l, a3h);
}

NBTV_AVX2 inline float pixel_dot1(const float* in, std::size_t row_step, const float* w, int rows, int n) {
    const int rem = n % 16, full = n - rem;
    const __m256 keep_l = _mm256_castsi256_ps(lane_mask(rem < 8 ? rem : 8)), keep_h = _mm256_castsi256_ps(lane_mask(rem > 8 ? rem - 8 : 0));
    __m256 al = _mm256_setzero_ps(), ah = al;
    for (int r = 0; r < rows; ++r) {
        const float* x = in + static_cast<std::size_t>(r) * row_step;
        const float* p = w + static_cast<std::size_t>(r) * static_cast<std::size_t>(n);
        for (int i = 0; i < full; i += 16) {
            al = _mm256_fmadd_ps(_mm256_loadu_ps(x + i), _mm256_loadu_ps(p + i), al);
            ah = _mm256_fmadd_ps(_mm256_loadu_ps(x + i + 8), _mm256_loadu_ps(p + i + 8), ah);
        }
        if (rem != 0) {
            float tail[16] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
            for (int j = 0; j < rem; ++j) tail[j] = p[full + j];
            al = _mm256_fmadd_ps(_mm256_and_ps(_mm256_loadu_ps(x + full), keep_l), _mm256_loadu_ps(tail), al);
            ah = _mm256_fmadd_ps(_mm256_and_ps(_mm256_loadu_ps(x + full + 8), keep_h), _mm256_loadu_ps(tail + 8), ah);
        }
    }
    return sum16(al, ah);
}

NBTV_AVX2 void conv_tile_avx2(const ConvTile& t) {
    const std::size_t per_out = static_cast<std::size_t>(t.k) * static_cast<std::size_t>(t.seg);
    const std::size_t out_c = static_cast<std::size_t>(t.cout);
    const std::size_t out_row = static_cast<std::size_t>(t.wo) * out_c;
    const std::size_t in_row = static_cast<std::size_t>(t.stride) * t.row_step;
    const int rem = t.seg % 16, full = t.seg - rem;

    int oc = t.oc_begin;
    if (rem == 0) {
        for (; oc + 2 <= t.oc_end; oc += 2) {
            const float* w0 = t.weights + static_cast<std::size_t>(oc) * per_out;
            const float* w1 = w0 + per_out;
            const float b0 = t.bias[oc], b1 = t.bias[oc + 1];
            for (int oy = t.oy_begin; oy < t.oy_end; ++oy) {
                const float* px = t.src + static_cast<std::size_t>(oy) * in_row;
                float* dst = t.dst + static_cast<std::size_t>(oy) * out_row + static_cast<std::size_t>(oc);
                int ox = 0;
                for (; ox + 3 <= t.wo; ox += 3, px += 3 * t.px_step, dst += 3 * out_c) {
                    float s0[2], s1[2], s2[2];
                    pixel3_dot2(px, t.px_step, t.row_step, w0, w1, t.k, t.seg, s0, s1, s2);
                    dst[0] = s0[0] + b0;
                    dst[1] = s0[1] + b1;
                    dst[out_c] = s1[0] + b0;
                    dst[out_c + 1] = s1[1] + b1;
                    dst[2 * out_c] = s2[0] + b0;
                    dst[2 * out_c + 1] = s2[1] + b1;
                }
                for (; ox < t.wo; ++ox, px += t.px_step, dst += out_c) {
                    float s[2];
                    pixel1_dot2(px, t.row_step, w0, w1, t.k, t.seg, s);
                    dst[0] = s[0] + b0;
                    dst[1] = s[1] + b1;
                }
            }
        }
    } else if (t.k <= kConvTailRows) {
        for (; oc + 4 <= t.oc_end; oc += 4) {
            const float* w[4];
            Tails4 tails;
            for (int c = 0; c < 4; ++c) {
                w[c] = t.weights + static_cast<std::size_t>(oc + c) * per_out;
                for (int r = 0; r < t.k; ++r) {
                    const float* from = w[c] + static_cast<std::size_t>(r) * static_cast<std::size_t>(t.seg) + static_cast<std::size_t>(full);
                    for (int j = 0; j < 16; ++j) tails.w[c][r][j] = j < rem ? from[j] : 0.0f;
                }
            }
            const float b0 = t.bias[oc], b1 = t.bias[oc + 1], b2 = t.bias[oc + 2], b3 = t.bias[oc + 3];
            for (int oy = t.oy_begin; oy < t.oy_end; ++oy) {
                const float* px = t.src + static_cast<std::size_t>(oy) * in_row;
                float* dst = t.dst + static_cast<std::size_t>(oy) * out_row + static_cast<std::size_t>(oc);
                for (int ox = 0; ox < t.wo; ++ox, px += t.px_step, dst += out_c) {
                    float sum[4];
                    pixel_dot4_ragged(px, t.row_step, w[0], w[1], w[2], w[3], tails, t.k, t.seg, sum);
                    dst[0] = sum[0] + b0;
                    dst[1] = sum[1] + b1;
                    dst[2] = sum[2] + b2;
                    dst[3] = sum[3] + b3;
                }
            }
        }
    }
    for (; oc < t.oc_end; ++oc) {
        const float* w = t.weights + static_cast<std::size_t>(oc) * per_out;
        const float bias = t.bias[oc];
        for (int oy = t.oy_begin; oy < t.oy_end; ++oy) {
            const float* px = t.src + static_cast<std::size_t>(oy) * in_row;
            float* dst = t.dst + static_cast<std::size_t>(oy) * out_row + static_cast<std::size_t>(oc);
            for (int ox = 0; ox < t.wo; ++ox, px += t.px_step, dst += out_c) *dst = pixel_dot1(px, t.row_step, w, t.k, t.seg) + bias;
        }
    }
    _mm256_zeroupper();
}

// 四個值的 GELU：式子、係數、運算的順序都和 learned_kernels.cpp 的 gelu_generic 相同
NBTV_AVX2 inline __m128 gelu4(__m128 values) {
    const __m256d limit = _mm256_set1_pd(kErfLimit), minus_limit = _mm256_set1_pd(-kErfLimit), one = _mm256_set1_pd(1.0);
    const __m256d x = _mm256_cvtps_pd(values);
    const __m256d z = _mm256_min_pd(limit, _mm256_max_pd(minus_limit, _mm256_mul_pd(x, _mm256_set1_pd(kInvSqrt2))));
    const __m256d t = _mm256_mul_pd(z, z);
    __m256d p = _mm256_set1_pd(kErfP[6]), q = _mm256_set1_pd(kErfQ[6]);
    for (int k = 5; k >= 0; --k) {
        p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(kErfP[k]));
        q = _mm256_fmadd_pd(q, t, _mm256_set1_pd(kErfQ[k]));
    }
    __m256d e = _mm256_div_pd(_mm256_mul_pd(z, p), q);
    e = _mm256_blendv_pd(e, one, _mm256_cmp_pd(z, limit, _CMP_GE_OQ));
    e = _mm256_blendv_pd(e, _mm256_set1_pd(-1.0), _mm256_cmp_pd(z, minus_limit, _CMP_LE_OQ));
    return _mm256_cvtpd_ps(_mm256_mul_pd(_mm256_mul_pd(_mm256_set1_pd(0.5), x), _mm256_add_pd(one, e)));
}

NBTV_AVX2 void gelu_avx2(float* values, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) _mm_storeu_ps(values + i, gelu4(_mm_loadu_ps(values + i)));
    if (i < count) {
        float last[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        for (std::size_t j = i; j < count; ++j) last[j - i] = values[j];
        _mm_storeu_ps(last, gelu4(_mm_loadu_ps(last)));
        for (std::size_t j = i; j < count; ++j) values[j] = last[j - i];
    }
    _mm256_zeroupper();
}

// ---------------------------------------------------------------- 硬體 F16C 展開 + 6×16 外積 GEMM 微核心

NBTV_AVX2 inline void store_gemm16_avx2(float* dst, int valid_oc, const float* rs, __m256 a0, __m256 a1) {
    if (valid_oc == 16) {
        if (rs == nullptr) {
            _mm256_storeu_ps(dst, a0);
            _mm256_storeu_ps(dst + 8, a1);
        } else {
            _mm256_storeu_ps(dst, _mm256_fmadd_ps(_mm256_loadu_ps(rs), a0, _mm256_loadu_ps(dst)));
            _mm256_storeu_ps(dst + 8, _mm256_fmadd_ps(_mm256_loadu_ps(rs + 8), a1, _mm256_loadu_ps(dst + 8)));
        }
    } else {
        float tmp[16];
        _mm256_storeu_ps(tmp, a0);
        _mm256_storeu_ps(tmp + 8, a1);
        if (rs == nullptr) {
            for (int c = 0; c < valid_oc; ++c) dst[c] = tmp[c];
        } else {
            for (int c = 0; c < valid_oc; ++c) {
                const __m128 sc = _mm_set_ss(rs[c]);
                const __m128 vc = _mm_set_ss(tmp[c]);
                const __m128 dc = _mm_set_ss(dst[c]);
                dst[c] = _mm_cvtss_f32(_mm_fmadd_ss(sc, vc, dc));
            }
        }
    }
}

// 6 個像素 × 16 個輸出通道：12 個 YMM 累加器 + 2 個權重暫存器 + 2 個廣播暫存器 = 16 個 YMM（零溢位、零水平歸約）
NBTV_AVX2 void gemm_fp16_avx2(const GemmFp16Tile& t) {
    const std::size_t cin = static_cast<std::size_t>(t.cin);
    const std::size_t cout = static_cast<std::size_t>(t.cout);

    for (int oc = t.oc_begin; oc < t.oc_end; oc += kGemmBlockN) {
        const int valid_oc = (oc + kGemmBlockN <= t.oc_end) ? kGemmBlockN : (t.oc_end - oc);
        const std::uint16_t* wb_base = t.packed_w + (static_cast<std::size_t>(oc / kGemmBlockN) * cin) * kGemmBlockN;
        float b_arr[16] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        if (t.bias != nullptr) {
            for (int c = 0; c < valid_oc; ++c) b_arr[c] = t.bias[oc + c];
        }
        const __m256 b0 = _mm256_loadu_ps(b_arr), b1 = _mm256_loadu_ps(b_arr + 8);
        const float* rs = t.res_scale != nullptr ? (t.res_scale + oc) : nullptr;

        int m = t.m_begin;
        for (; m + 6 <= t.m_end; m += 6) {
            __m256 c00 = b0, c01 = b1, c10 = b0, c11 = b1, c20 = b0, c21 = b1;
            __m256 c30 = b0, c31 = b1, c40 = b0, c41 = b1, c50 = b0, c51 = b1;

            const float* x0 = t.src + static_cast<std::size_t>(m) * cin;
            const float* x1 = x0 + cin;
            const float* x2 = x1 + cin;
            const float* x3 = x2 + cin;
            const float* x4 = x3 + cin;
            const float* x5 = x4 + cin;
            const std::uint16_t* wp = wb_base;
            for (std::size_t i = 0; i < cin; ++i, wp += 16) {
                const __m256 w0 = _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(wp)));
                const __m256 w1 = _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(wp + 8)));

                __m256 vx = _mm256_broadcast_ss(x0 + i);
                c00 = _mm256_fmadd_ps(vx, w0, c00);
                c01 = _mm256_fmadd_ps(vx, w1, c01);

                vx = _mm256_broadcast_ss(x1 + i);
                c10 = _mm256_fmadd_ps(vx, w0, c10);
                c11 = _mm256_fmadd_ps(vx, w1, c11);

                vx = _mm256_broadcast_ss(x2 + i);
                c20 = _mm256_fmadd_ps(vx, w0, c20);
                c21 = _mm256_fmadd_ps(vx, w1, c21);

                vx = _mm256_broadcast_ss(x3 + i);
                c30 = _mm256_fmadd_ps(vx, w0, c30);
                c31 = _mm256_fmadd_ps(vx, w1, c31);

                vx = _mm256_broadcast_ss(x4 + i);
                c40 = _mm256_fmadd_ps(vx, w0, c40);
                c41 = _mm256_fmadd_ps(vx, w1, c41);

                vx = _mm256_broadcast_ss(x5 + i);
                c50 = _mm256_fmadd_ps(vx, w0, c50);
                c51 = _mm256_fmadd_ps(vx, w1, c51);
            }
            float* dst = t.dst + static_cast<std::size_t>(m) * cout + static_cast<std::size_t>(oc);
            store_gemm16_avx2(dst, valid_oc, rs, c00, c01);
            store_gemm16_avx2(dst + cout, valid_oc, rs, c10, c11);
            store_gemm16_avx2(dst + 2 * cout, valid_oc, rs, c20, c21);
            store_gemm16_avx2(dst + 3 * cout, valid_oc, rs, c30, c31);
            store_gemm16_avx2(dst + 4 * cout, valid_oc, rs, c40, c41);
            store_gemm16_avx2(dst + 5 * cout, valid_oc, rs, c50, c51);
        }

        for (; m < t.m_end; ++m) {
            __m256 c0 = b0, c1 = b1;
            const float* xm = t.src + static_cast<std::size_t>(m) * cin;
            const std::uint16_t* wp = wb_base;
            for (std::size_t i = 0; i < cin; ++i, wp += 16) {
                const __m256 w0 = _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(wp)));
                const __m256 w1 = _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(wp + 8)));
                const __m256 vx = _mm256_broadcast_ss(xm + i);
                c0 = _mm256_fmadd_ps(vx, w0, c0);
                c1 = _mm256_fmadd_ps(vx, w1, c1);
            }
            store_gemm16_avx2(t.dst + static_cast<std::size_t>(m) * cout + static_cast<std::size_t>(oc), valid_oc, rs, c0, c1);
        }
    }
    _mm256_zeroupper();
}

// HWC 逐通道 Depthwise 卷積（16 路一組 F16C + AVX2 FMA）
NBTV_AVX2 void dwconv_fp16_avx2(const DwConvFp16Rows& r) {
    const std::size_t w = static_cast<std::size_t>(r.w);
    const std::size_t c = static_cast<std::size_t>(r.c);
    const std::size_t cp = static_cast<std::size_t>(r.c_padded);
    const std::size_t ks = static_cast<std::size_t>(r.k);

    for (int y = r.y_begin; y < r.y_end; ++y) {
        const int ky_lo = (y < r.pad) ? (r.pad - y) : 0;
        const int ky_hi = (y + r.k - r.pad > r.h) ? (r.h - y + r.pad) : r.k;
        for (int x = 0; x < r.w; ++x) {
            const int kx_lo = (x < r.pad) ? (r.pad - x) : 0;
            const int kx_hi = (x + r.k - r.pad > r.w) ? (r.w - x + r.pad) : r.k;
            float* dst = r.dst + (static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)) * c;

            std::size_t ch = 0;
            for (; ch + 16 <= c; ch += 16) {
                __m256 a0 = r.bias != nullptr ? _mm256_loadu_ps(r.bias + ch) : _mm256_setzero_ps();
                __m256 a1 = r.bias != nullptr ? _mm256_loadu_ps(r.bias + ch + 8) : _mm256_setzero_ps();
                for (int ky = ky_lo; ky < ky_hi; ++ky) {
                    const std::size_t sy = static_cast<std::size_t>(y + ky - r.pad);
                    for (int kx = kx_lo; kx < kx_hi; ++kx) {
                        const std::size_t sx = static_cast<std::size_t>(x + kx - r.pad);
                        const float* sp = r.src + (sy * w + sx) * c + ch;
                        const std::uint16_t* wp = r.packed_w + (static_cast<std::size_t>(ky) * ks + static_cast<std::size_t>(kx)) * cp + ch;
                        const __m256 w0 = _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(wp)));
                        const __m256 w1 = _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(wp + 8)));
                        a0 = _mm256_fmadd_ps(_mm256_loadu_ps(sp), w0, a0);
                        a1 = _mm256_fmadd_ps(_mm256_loadu_ps(sp + 8), w1, a1);
                    }
                }
                _mm256_storeu_ps(dst + ch, a0);
                _mm256_storeu_ps(dst + ch + 8, a1);
            }
            if (ch < c) {
                const int rem = static_cast<int>(c - ch);
                float b_tail[16] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
                if (r.bias != nullptr) {
                    for (int j = 0; j < rem; ++j) b_tail[j] = r.bias[ch + static_cast<std::size_t>(j)];
                }
                __m256 a0 = _mm256_loadu_ps(b_tail), a1 = _mm256_loadu_ps(b_tail + 8);
                for (int ky = ky_lo; ky < ky_hi; ++ky) {
                    const std::size_t sy = static_cast<std::size_t>(y + ky - r.pad);
                    for (int kx = kx_lo; kx < kx_hi; ++kx) {
                        const std::size_t sx = static_cast<std::size_t>(x + kx - r.pad);
                        const float* sp = r.src + (sy * w + sx) * c + ch;
                        float s_tail[16] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
                        for (int j = 0; j < rem; ++j) s_tail[j] = sp[j];
                        const std::uint16_t* wp = r.packed_w + (static_cast<std::size_t>(ky) * ks + static_cast<std::size_t>(kx)) * cp + ch;
                        const __m256 w0 = _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(wp)));
                        const __m256 w1 = _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(wp + 8)));
                        a0 = _mm256_fmadd_ps(_mm256_loadu_ps(s_tail), w0, a0);
                        a1 = _mm256_fmadd_ps(_mm256_loadu_ps(s_tail + 8), w1, a1);
                    }
                }
                float out_tail[16];
                _mm256_storeu_ps(out_tail, a0);
                _mm256_storeu_ps(out_tail + 8, a1);
                for (int j = 0; j < rem; ++j) dst[ch + static_cast<std::size_t>(j)] = out_tail[j];
            }
        }
    }
    _mm256_zeroupper();
}

}  // namespace

extern const Kernels kAvx2Kernels;
const Kernels kAvx2Kernels = {"avx2", conv_tile_avx2, gelu_avx2, gemm_fp16_avx2, dwconv_fp16_avx2};

}  // namespace nbtv::nn

#endif
