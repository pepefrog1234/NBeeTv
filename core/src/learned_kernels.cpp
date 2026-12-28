#include "learned_kernels.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if (defined(__x86_64__) || defined(_M_X64)) && defined(_MSC_VER) && !defined(__clang__)
#include <immintrin.h>
#include <intrin.h>
#endif

namespace nbtv::nn {

namespace {

// ---------------------------------------------------------------- 半精度查表（給沒有硬體 FP16 轉換的通用核心用）

float decode_fp16_scalar(std::uint16_t h) {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16;
    const std::uint32_t exponent = (h >> 10) & 0x1Fu;
    std::uint32_t mantissa = h & 0x3FFu;
    std::uint32_t bits = 0;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {
            std::uint32_t shift = 0;
            while ((mantissa & 0x400u) == 0) {
                mantissa <<= 1;
                ++shift;
            }
            bits = sign | ((113u - shift) << 23) | ((mantissa & 0x3FFu) << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 112u) << 23) | (mantissa << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof f);
    return f;
}

const float* fp16_lut() {
    static const std::array<float, 65536> table = [] {
        std::array<float, 65536> t{};
        for (std::uint32_t i = 0; i < 65536; ++i) t[i] = decode_fp16_scalar(static_cast<std::uint16_t>(i));
        return t;
    }();
    return table.data();
}

// ---------------------------------------------------------------- 一般的寫法

// 內積的累加器分成 16 路（kLanes）：核心每一列的第 i 個值加進第 i mod 16 路，每一列都從第 0 路排起。
// 最內層是固定長度的迴圈，編譯器會把它變成向量運算；分路之後求和的順序是寫死的，
// 不需要讓編譯器重排浮點加法（-ffast-math）。avx2 的版本照同樣的分法與順序，只差在乘加合成一個運算。
constexpr int kLanes = 16;

// 十六路加成一個數：兩兩相加四次（8、4、2、1）。
inline float sum_lanes(const float* a) {
    float b[8], c[4];
    for (int j = 0; j < 8; ++j) b[j] = a[j] + a[j + 8];
    for (int j = 0; j < 4; ++j) c[j] = b[j] + b[j + 4];
    return (c[0] + c[2]) + (c[1] + c[3]);
}

// 核心的一列不是 16 的倍數時（編碼器的第一層一列是 15 個值，解碼器的第一層是潛在通道數），
// 剩下的那幾個值補零湊成 16 個再算，才不必一個一個來。權重的那一份每四個輸出通道補一次，
// 核心最多 kConvTailRows 列；更多列的走一個一個算的那條路，結果一樣。
struct Tails4 {
    float w[4][kConvTailRows][kLanes];
};

constexpr std::int32_t kKeepLanes[2 * kLanes] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};  // 後面 16 個是 0

// 一個輸出像素、四個輸出通道：核心的每一列對應輸入裡一段連續的值，各自和四組權重做內積。
// 四個通道一起算，輸入只需要讀一次。這一個給「一列剛好是 16 的倍數」的卷積用（模型裡絕大部分的運算量）；
// 另外寫成一個函式，最內層才會是編譯器看得懂的單純迴圈。
inline void pixel_dot4(const float* in, std::size_t row_step, const float* w0, const float* w1, const float* w2, const float* w3,
                       int rows, int n, float out[4]) {
    float a0[kLanes] = {}, a1[kLanes] = {}, a2[kLanes] = {}, a3[kLanes] = {};
    for (int r = 0; r < rows; ++r) {
        const float* x = in + static_cast<std::size_t>(r) * row_step;
        const std::size_t off = static_cast<std::size_t>(r) * static_cast<std::size_t>(n);
        const float* p0 = w0 + off;
        const float* p1 = w1 + off;
        const float* p2 = w2 + off;
        const float* p3 = w3 + off;
        for (int i = 0; i + kLanes <= n; i += kLanes) {
            for (int j = 0; j < kLanes; ++j) {
                const float v = x[i + j];
                a0[j] += v * p0[i + j];
                a1[j] += v * p1[i + j];
                a2[j] += v * p2[i + j];
                a3[j] += v * p3[i + j];
            }
        }
    }
    out[0] = sum_lanes(a0);
    out[1] = sum_lanes(a1);
    out[2] = sum_lanes(a2);
    out[3] = sum_lanes(a3);
}

// 同上，一列不是 16 的倍數時用：尾巴那幾個值補零湊成 16 個（補的那幾路加上去的是 0，累加器不變）。
// tails 是四組權重每一列的尾巴補零後的樣子。
inline void pixel_dot4_ragged(const float* in, std::size_t row_step, const float* w0, const float* w1, const float* w2, const float* w3,
                              const Tails4& tails, int rows, int n, float out[4]) {
    float a0[kLanes] = {}, a1[kLanes] = {}, a2[kLanes] = {}, a3[kLanes] = {};
    const int rem = n % kLanes, full = n - rem;
    const std::int32_t* keep = kKeepLanes + kLanes - rem;  // 前 rem 個是 1，後面是 0
    for (int r = 0; r < rows; ++r) {
        const float* x = in + static_cast<std::size_t>(r) * row_step;
        const std::size_t off = static_cast<std::size_t>(r) * static_cast<std::size_t>(n);
        const float* p0 = w0 + off;
        const float* p1 = w1 + off;
        const float* p2 = w2 + off;
        const float* p3 = w3 + off;
        for (int i = 0; i < full; i += kLanes) {
            for (int j = 0; j < kLanes; ++j) {
                const float v = x[i + j];
                a0[j] += v * p0[i + j];
                a1[j] += v * p1[i + j];
                a2[j] += v * p2[i + j];
                a3[j] += v * p3[i + j];
            }
        }
        // 輸入這邊直接讀 16 個（後面多讀到的由 keep 換成 0；ConvTile 保證讀得到），不另外抄一份
        const float* xs = x + full;
        const float* q0 = tails.w[0][r];
        const float* q1 = tails.w[1][r];
        const float* q2 = tails.w[2][r];
        const float* q3 = tails.w[3][r];
        for (int j = 0; j < kLanes; ++j) {
            const float read = xs[j];  // 先讀再挑：讀本身沒有條件，編譯器才能把這個迴圈變成向量運算
            const float v = keep[j] != 0 ? read : 0.0f;
            a0[j] += v * q0[j];
            a1[j] += v * q1[j];
            a2[j] += v * q2[j];
            a3[j] += v * q3[j];
        }
    }
    out[0] = sum_lanes(a0);
    out[1] = sum_lanes(a1);
    out[2] = sum_lanes(a2);
    out[3] = sum_lanes(a3);
}

// 一個輸出通道（輸出通道數不是 4 的倍數時剩下的，以及核心的列數太多、沒辦法補零的）：尾巴一個值一路，結果和補零的算法一樣
inline float pixel_dot1(const float* in, std::size_t row_step, const float* w, int rows, int n) {
    float a[kLanes] = {};
    const int rem = n % kLanes, full = n - rem;
    for (int r = 0; r < rows; ++r) {
        const float* x = in + static_cast<std::size_t>(r) * row_step;
        const float* p = w + static_cast<std::size_t>(r) * static_cast<std::size_t>(n);
        for (int i = 0; i < full; i += kLanes)
            for (int j = 0; j < kLanes; ++j) a[j] += x[i + j] * p[i + j];
        for (int j = 0; j < rem; ++j) a[j] += x[full + j] * p[full + j];
    }
    return sum_lanes(a);
}

void conv_tile_generic(const ConvTile& t) {
    const std::size_t per_out = static_cast<std::size_t>(t.k) * static_cast<std::size_t>(t.seg);  // 一個輸出通道的權重個數
    const std::size_t out_c = static_cast<std::size_t>(t.cout);
    const std::size_t out_row = static_cast<std::size_t>(t.wo) * out_c;
    const std::size_t in_row = static_cast<std::size_t>(t.stride) * t.row_step;
    const int rem = t.seg % kLanes, full = t.seg - rem;

    // 輸出通道在外層：四個通道的權重留在快取裡，輸入則是順著掃過去
    int oc = t.oc_begin;
    if (rem == 0) {
        for (; oc + 4 <= t.oc_end; oc += 4) {
            const float* w0 = t.weights + static_cast<std::size_t>(oc) * per_out;
            const float* w1 = w0 + per_out;
            const float* w2 = w1 + per_out;
            const float* w3 = w2 + per_out;
            const float b0 = t.bias[oc], b1 = t.bias[oc + 1], b2 = t.bias[oc + 2], b3 = t.bias[oc + 3];
            for (int oy = t.oy_begin; oy < t.oy_end; ++oy) {
                const float* px = t.src + static_cast<std::size_t>(oy) * in_row;
                float* dst = t.dst + static_cast<std::size_t>(oy) * out_row + static_cast<std::size_t>(oc);
                for (int ox = 0; ox < t.wo; ++ox, px += t.px_step, dst += out_c) {
                    float sum[4];
                    pixel_dot4(px, t.row_step, w0, w1, w2, w3, t.k, t.seg, sum);
                    dst[0] = sum[0] + b0;
                    dst[1] = sum[1] + b1;
                    dst[2] = sum[2] + b2;
                    dst[3] = sum[3] + b3;
                }
            }
        }
    } else if (t.k <= kConvTailRows) {
        for (; oc + 4 <= t.oc_end; oc += 4) {
            const float* w[4];
            Tails4 tails;
            std::memset(&tails, 0, sizeof(tails));
            for (int c = 0; c < 4; ++c) {
                w[c] = t.weights + static_cast<std::size_t>(oc + c) * per_out;
                for (int r = 0; r < t.k; ++r)
                    std::memcpy(tails.w[c][r], w[c] + static_cast<std::size_t>(r) * static_cast<std::size_t>(t.seg) + static_cast<std::size_t>(full),
                                static_cast<std::size_t>(rem) * sizeof(float));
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
}

// GELU(x) = 0.5·x·(1 + erf(x/√2))，PyTorch 預設的那一種。
void gelu_generic(float* values, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        const double x = static_cast<double>(values[i]);
        double z = x * kInvSqrt2;
        z = z < -kErfLimit ? -kErfLimit : (z > kErfLimit ? kErfLimit : z);  // 非數值照樣傳下去
        const double t = z * z;
        double p = kErfP[6], q = kErfQ[6];
        for (int k = 5; k >= 0; --k) {
            p = p * t + kErfP[k];
            q = q * t + kErfQ[k];
        }
        double e = z * p / q;
        e = z >= kErfLimit ? 1.0 : (z <= -kErfLimit ? -1.0 : e);
        values[i] = static_cast<float>(0.5 * x * (1.0 + e));
    }
}

// 通用預排 FP16 外積 GEMM（查表解半精度，一次算 4 個像素 × 16 個輸出通道）
void gemm_fp16_generic(const GemmFp16Tile& t) {
    const float* lut = fp16_lut();
    const auto cin = static_cast<std::size_t>(t.cin);
    const auto cout = static_cast<std::size_t>(t.cout);

    for (int oc = t.oc_begin; oc < t.oc_end; oc += kGemmBlockN) {
        const int valid_oc = (oc + kGemmBlockN <= t.oc_end) ? kGemmBlockN : (t.oc_end - oc);
        const std::uint16_t* wb_base = t.packed_w + (static_cast<std::size_t>(oc / kGemmBlockN) * cin) * kGemmBlockN;
        float b_blk[kGemmBlockN] = {};
        for (int c = 0; c < valid_oc; ++c) b_blk[c] = t.bias != nullptr ? t.bias[oc + c] : 0.0f;

        int m = t.m_begin;
        for (; m + 4 <= t.m_end; m += 4) {
            float acc0[kGemmBlockN], acc1[kGemmBlockN], acc2[kGemmBlockN], acc3[kGemmBlockN];
            std::memcpy(acc0, b_blk, sizeof b_blk);
            std::memcpy(acc1, b_blk, sizeof b_blk);
            std::memcpy(acc2, b_blk, sizeof b_blk);
            std::memcpy(acc3, b_blk, sizeof b_blk);

            const float* x0 = t.src + static_cast<std::size_t>(m) * cin;
            const float* x1 = x0 + cin;
            const float* x2 = x1 + cin;
            const float* x3 = x2 + cin;
            const std::uint16_t* wp = wb_base;
            for (std::size_t i = 0; i < cin; ++i, wp += kGemmBlockN) {
                const float v0 = x0[i], v1 = x1[i], v2 = x2[i], v3 = x3[i];
                for (int c = 0; c < kGemmBlockN; ++c) {
                    const float w = lut[wp[c]];
                    acc0[c] += v0 * w;
                    acc1[c] += v1 * w;
                    acc2[c] += v2 * w;
                    acc3[c] += v3 * w;
                }
            }
            float* d0 = t.dst + static_cast<std::size_t>(m) * cout + static_cast<std::size_t>(oc);
            float* d1 = d0 + cout;
            float* d2 = d1 + cout;
            float* d3 = d2 + cout;
            if (t.res_scale == nullptr) {
                for (int c = 0; c < valid_oc; ++c) {
                    d0[c] = acc0[c];
                    d1[c] = acc1[c];
                    d2[c] = acc2[c];
                    d3[c] = acc3[c];
                }
            } else {
                const float* rs = t.res_scale + oc;
                for (int c = 0; c < valid_oc; ++c) {
                    const float s = rs[c];
                    d0[c] += s * acc0[c];
                    d1[c] += s * acc1[c];
                    d2[c] += s * acc2[c];
                    d3[c] += s * acc3[c];
                }
            }
        }
        for (; m < t.m_end; ++m) {
            float acc[kGemmBlockN];
            std::memcpy(acc, b_blk, sizeof b_blk);
            const float* xm = t.src + static_cast<std::size_t>(m) * cin;
            const std::uint16_t* wp = wb_base;
            for (std::size_t i = 0; i < cin; ++i, wp += kGemmBlockN) {
                const float v = xm[i];
                for (int c = 0; c < kGemmBlockN; ++c) acc[c] += v * lut[wp[c]];
            }
            float* dm = t.dst + static_cast<std::size_t>(m) * cout + static_cast<std::size_t>(oc);
            if (t.res_scale == nullptr) {
                for (int c = 0; c < valid_oc; ++c) dm[c] = acc[c];
            } else {
                const float* rs = t.res_scale + oc;
                for (int c = 0; c < valid_oc; ++c) dm[c] += rs[c] * acc[c];
            }
        }
    }
}

// 通用 HWC Depthwise 卷積
void dwconv_fp16_generic(const DwConvFp16Rows& r) {
    const float* lut = fp16_lut();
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
            if (r.bias != nullptr) std::memcpy(dst, r.bias, c * sizeof(float));
            else std::memset(dst, 0, c * sizeof(float));

            for (int ky = ky_lo; ky < ky_hi; ++ky) {
                const auto sy = static_cast<std::size_t>(y + ky - r.pad);
                for (int kx = kx_lo; kx < kx_hi; ++kx) {
                    const auto sx = static_cast<std::size_t>(x + kx - r.pad);
                    const float* sp = r.src + (sy * w + sx) * c;
                    const std::uint16_t* wp = r.packed_w + (static_cast<std::size_t>(ky) * ks + static_cast<std::size_t>(kx)) * cp;
                    for (std::size_t ch = 0; ch < c; ++ch) dst[ch] += sp[ch] * lut[wp[ch]];
                }
            }
        }
    }
}

constexpr Kernels kGeneric{"generic", conv_tile_generic, gelu_generic, gemm_fp16_generic, dwconv_fp16_generic};

// ---------------------------------------------------------------- 這台電腦用哪一組

#if defined(__x86_64__) || defined(_M_X64)
bool cpu_has_avx2_fma() {
#if defined(_MSC_VER) && !defined(__clang__)
    int r[4] = {};
    __cpuid(r, 0);
    if (r[0] < 7) return false;
    __cpuid(r, 1);
    const bool fma = (r[2] & (1 << 12)) != 0, osxsave = (r[2] & (1 << 27)) != 0, avx = (r[2] & (1 << 28)) != 0,
               f16c = (r[2] & (1 << 29)) != 0;
    if (!fma || !osxsave || !avx || !f16c) return false;
    if ((_xgetbv(0) & 6) != 6) return false;  // 作業系統有沒有在切換執行緒時保存 YMM 暫存器
    __cpuidex(r, 7, 0);
    // AVX2。另外要有 BMI1、BMI2：那個檔案是照 /arch:AVX2 編的，MSVC 在這個選項下也可能用到它們（有 AVX2 的處理器實際上都有）
    return (r[1] & (1 << 5)) != 0 && (r[1] & (1 << 3)) != 0 && (r[1] & (1 << 8)) != 0;
#else
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("f16c");
#endif
}
#endif

}  // namespace

const Kernels& generic_kernels() { return kGeneric; }

const Kernels& kernels() {
    static const Kernels* const chosen = [] {
        const char* wanted = std::getenv("NBTV_KERNEL");
        if (wanted != nullptr && std::strcmp(wanted, "generic") == 0) return &kGeneric;
        if (const Kernels* neon = neon_kernels()) return neon;
        if (const Kernels* avx2 = avx2_kernels()) return avx2;
        return &kGeneric;
    }();
    return *chosen;
}

#if defined(__x86_64__) || defined(_M_X64)
extern const Kernels kAvx2Kernels;  // 在 learned_kernels_avx2.cpp

const Kernels* avx2_kernels() {
    static const bool usable = cpu_has_avx2_fma();
    return usable ? &kAvx2Kernels : nullptr;
}
#else
const Kernels* avx2_kernels() { return nullptr; }
#endif

}  // namespace nbtv::nn
