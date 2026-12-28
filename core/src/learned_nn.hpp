// 學習式網路共用的零件：權重檔的解析，以及卷積、預排 FP16 外積 GEMM、HWC Depthwise 卷積、線性層、GELU 這些前向計算的基本運算。
// 畫面的編解碼（learned_codec.cpp）與接收端合併最近幾幀用的小網路（learned_merge.cpp）都用這一份。
// 只給核心裡面的這幾個 .cpp 引用，不是對外的介面。全部是行內函式；最花時間的核心迴圈在 learned_kernels*.cpp，
// 這裡把它們切成確定性的小塊分給幾條執行緒（parallel.hpp）。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "bits.hpp"
#include "learned_kernels.hpp"
#include "parallel.hpp"
#include "types.hpp"

namespace nbtv::nn {

// 標準大小（96×72）的畫面的潛在張量格子：畫面縮小 8 倍。別的畫面大小的格子由模型自己算（learned_codec.cpp）；
// 合併最近幾幀用的小網路（learned_merge.cpp）結構 1 配標準大小，結構 2 配 18×24 多尺度金字塔。
inline constexpr int kGridH = kImageHeight / 8;  // 9
inline constexpr int kGridW = kImageWidth / 8;   // 12

// 擋掉壞掉的檔案要求的巨大配置（結構 3 的標頭 latent 欄位記的是總實數個數，例如模式 2 為 1920）
inline constexpr std::uint32_t kMaxLatent = 4096;
inline constexpr std::uint32_t kMaxWidth = 1024;
inline constexpr std::uint32_t kMaxTensors = 4096;
inline constexpr std::uint64_t kMaxTensorValues = std::uint64_t{1} << 24;

// 畫面的模型一次前向計算（編一張畫面、解一張畫面）最多幾次乘加。
// 隨附的模型裡最重的是模式 2（192×144、63.2M 參數，約 2.5e10 次乘加）與模式 4（約 2.0e10 次）；這個上限是它們的四倍以上。
inline constexpr double kMaxForwardWork = 1.0e11;

// ---------------------------------------------------------------- 權重檔

struct RawTensor {
    std::vector<std::uint32_t> dims;
    std::vector<float> data;  // PyTorch 的排列
};

// 零複製的權重切片（給結構 3 大模型直接串流打包成預排 FP16，免去載入時展開 250+ MB 單精度暫存）
struct RawTensorSlice {
    std::vector<std::uint32_t> dims;
    const std::uint8_t* bytes = nullptr;
    std::size_t count = 0;
    std::uint32_t dtype = 1;  // 0 = float32, 1 = float16
};

inline std::uint32_t le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) | (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

inline std::uint16_t le16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) | static_cast<std::uint16_t>(p[1] << 8));
}

inline bool is_half_finite(std::uint16_t h) { return (h & 0x7C00u) != 0x7C00u; }

// IEEE 754 半精度 → 單精度
inline float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16;
    const std::uint32_t exponent = (h >> 10) & 0x1Fu;
    std::uint32_t mantissa = h & 0x3FFu;
    std::uint32_t bits = 0;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {  // 次正規數：把最高位移到隱含的 1 的位置
            std::uint32_t shift = 0;
            while ((mantissa & 0x400u) == 0) {
                mantissa <<= 1;
                ++shift;
            }
            bits = sign | ((113u - shift) << 23) | ((mantissa & 0x3FFu) << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7F800000u | (mantissa << 13);  // 無限大或非數值
    } else {
        bits = sign | ((exponent + 112u) << 23) | (mantissa << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof f);
    return f;
}

// IEEE 754 單精度 → 半精度（最近偶數捨入；供讀入 float32 格式的結構 3 權重檔時轉存預排 FP16 用）
inline std::uint16_t float_to_half(float f) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof bits);
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    const int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
    std::uint32_t mant = bits & 0x7FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return static_cast<std::uint16_t>(sign);
        mant |= 0x800000u;
        const int shift = 14 - exp;
        const std::uint32_t half_bit = 1u << (shift - 1);
        const std::uint32_t sticky = (mant & (half_bit - 1u)) != 0 ? 1u : 0u;
        const std::uint32_t q = (mant >> shift) + (((mant & half_bit) != 0 && (sticky != 0 || ((mant >> shift) & 1u) != 0)) ? 1u : 0u);
        return static_cast<std::uint16_t>(sign | q);
    }
    if (exp >= 31) {
        if (((bits >> 23) & 0xFFu) == 0xFFu && mant != 0) return static_cast<std::uint16_t>(sign | 0x7E00u);
        return static_cast<std::uint16_t>(sign | 0x7C00u);
    }
    const std::uint32_t round_bit = 0x1000u;
    const std::uint32_t sticky = (mant & 0xFFFu) != 0 ? 1u : 0u;
    std::uint32_t h_mant = (mant >> 13) + (((mant & round_bit) != 0 && (sticky != 0 || ((mant >> 13) & 1u) != 0)) ? 1u : 0u);
    std::uint32_t h_exp = static_cast<std::uint32_t>(exp);
    if (h_mant >= 0x400u) {
        h_mant = 0;
        ++h_exp;
        if (h_exp >= 31u) return static_cast<std::uint16_t>(sign | 0x7C00u);
    }
    return static_cast<std::uint16_t>(sign | (h_exp << 10) | h_mant);
}

// 依序讀取、每次都檢查剩餘長度
struct Reader {
    std::span<const std::uint8_t> bytes;
    std::size_t pos = 0;
    bool ok = true;

    const std::uint8_t* take(std::size_t n) {
        if (!ok || n > bytes.size() - pos) {
            ok = false;
            return nullptr;
        }
        const std::uint8_t* p = bytes.data() + pos;
        pos += n;
        return p;
    }
    std::uint32_t u32() {
        const std::uint8_t* p = take(4);
        return p != nullptr ? le32(p) : 0;
    }
    std::uint16_t u16() {
        const std::uint8_t* p = take(2);
        return p != nullptr ? static_cast<std::uint16_t>(p[0] | (p[1] << 8)) : std::uint16_t{0};
    }
    std::uint8_t u8() {
        const std::uint8_t* p = take(1);
        return p != nullptr ? p[0] : std::uint8_t{0};
    }
};

// 魔術字之後的六個數。第二個與最後一個的意義由各種檔案自己定。
struct FileHeader {
    std::uint32_t version = 0;
    std::uint32_t structure = 0;  // 畫面的模型：結構編號
    std::uint32_t latent = 0;     // 潛在通道數（結構 3 為總實數個數）
    std::uint32_t count = 0;      // 張量的個數
    std::uint32_t dtype = 0;      // 0：32 位元浮點數；1：16 位元
    std::uint32_t extra = 0;      // 畫面的模型：畫面大小（0 是 96×72，否則寬 << 16 | 高）
};

// 零複製索引權重檔（檢查 CRC-32、標頭、維度與每個元素的有限性，不展開成單精度陣列）
template <typename Accept>
bool parse_file_slices(std::span<const std::uint8_t> file, const char (&magic)[8], const char* wrong_kind, Accept accept,
                       std::map<std::string, RawTensorSlice>& tensors, FileHeader& header, std::uint32_t& id, std::string& error) {
    if (file.size() < 36 || std::memcmp(file.data(), magic, 8) != 0) {
        error = wrong_kind;
        return false;
    }
    const std::size_t body = file.size() - 4;
    id = le32(file.data() + body);
    if (crc32(file.first(body)) != id) {
        error = "權重檔的檢查碼不符，檔案可能損壞";
        return false;
    }
    Reader r{file.first(body), 8};
    header.version = r.u32();
    header.structure = r.u32();
    header.latent = r.u32();
    header.count = r.u32();
    header.dtype = r.u32();
    header.extra = r.u32();
    if (!accept(header, error)) return false;
    if (header.dtype > 1 || header.latent == 0 || header.latent > kMaxLatent || header.count > kMaxTensors) {
        error = "權重檔的標頭不合理";
        return false;
    }
    const std::size_t width = header.dtype == 1 ? 2 : 4;
    for (std::uint32_t t = 0; t < header.count; ++t) {
        const std::size_t name_length = r.u16();
        const std::uint8_t* name_bytes = r.take(name_length);
        const std::uint32_t ndim = r.u8();
        if (!r.ok || ndim == 0 || ndim > 4) {
            error = "權重檔裡張量的描述不完整";
            return false;
        }
        RawTensorSlice tensor;
        tensor.dtype = header.dtype;
        std::uint64_t total = 1;
        for (std::uint32_t d = 0; d < ndim; ++d) {
            const std::uint32_t size = r.u32();
            if (!r.ok || size == 0 || size > kMaxTensorValues) {
                error = "權重檔裡張量的大小不合理";
                return false;
            }
            total *= size;
            if (total > kMaxTensorValues) {
                error = "權重檔裡張量的大小不合理";
                return false;
            }
            tensor.dims.push_back(size);
        }
        const std::uint8_t* data = r.take(static_cast<std::size_t>(total) * width);
        if (data == nullptr) {
            error = "權重檔的長度不足";
            return false;
        }
        tensor.bytes = data;
        tensor.count = static_cast<std::size_t>(total);
        if (header.dtype == 1) {
            for (std::size_t i = 0; i < tensor.count; ++i) {
                if (!is_half_finite(le16(data + 2 * i))) {
                    error = "權重檔裡有無限大或非數值";
                    return false;
                }
            }
        } else {
            for (std::size_t i = 0; i < tensor.count; ++i) {
                float v = 0.0f;
                const std::uint32_t bits = le32(data + 4 * i);
                std::memcpy(&v, &bits, sizeof v);
                if (!std::isfinite(v)) {
                    error = "權重檔裡有無限大或非數值";
                    return false;
                }
            }
        }
        std::string name(reinterpret_cast<const char*>(name_bytes), name_length);
        if (!tensors.emplace(std::move(name), std::move(tensor)).second) {
            error = "權重檔裡有重複的張量名稱";
            return false;
        }
    }
    if (!r.ok || r.pos != body) {
        error = "權重檔的長度和內容對不上";
        return false;
    }
    return true;
}

template <typename Accept>
bool parse_file(std::span<const std::uint8_t> file, const char (&magic)[8], const char* wrong_kind, Accept accept,
                std::map<std::string, RawTensor>& tensors, FileHeader& header, std::uint32_t& id, std::string& error) {
    std::map<std::string, RawTensorSlice> slices;
    if (!parse_file_slices(file, magic, wrong_kind, accept, slices, header, id, error)) return false;
    for (auto& [name, s] : slices) {
        RawTensor tensor;
        tensor.dims = std::move(s.dims);
        tensor.data.resize(s.count);
        if (s.dtype == 1) {
            for (std::size_t i = 0; i < s.count; ++i) tensor.data[i] = half_to_float(le16(s.bytes + 2 * i));
        } else {
            for (std::size_t i = 0; i < s.count; ++i) {
                const std::uint32_t bits = le32(s.bytes + 4 * i);
                std::memcpy(&tensor.data[i], &bits, sizeof(float));
            }
        }
        tensors.emplace(name, std::move(tensor));
    }
    return true;
}

// ---------------------------------------------------------------- 網路的零件

// 特徵圖：高 × 寬 × 通道，通道在最內層。卷積用到的一列相鄰像素因此是一段連續的記憶體。
struct Map {
    int h = 0, w = 0, c = 0;
    std::vector<float> v;

    enum class Init { zero, overwrite };
    void shape(int height, int width, int channels, Init init = Init::zero) {
        h = height;
        w = width;
        c = channels;
        const auto count = static_cast<std::size_t>(h) * static_cast<std::size_t>(w) * static_cast<std::size_t>(c);
        if (init == Init::overwrite) v.resize(count);  // 呼叫端接下來會寫遍整個輸出，可沿用暫存內容
        else v.assign(count, 0.0f);
    }
    std::size_t offset(int y, int x) const {
        return (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * static_cast<std::size_t>(c);
    }
    float* at(int y, int x) { return v.data() + offset(y, x); }
    const float* at(int y, int x) const { return v.data() + offset(y, x); }
};

struct Conv {
    int cout = 0, cin = 0, k = 0, stride = 1, pad = 0;
    std::vector<float> w;  // [輸出通道][核心的列][核心的行][輸入通道]
    std::vector<float> b;
};

struct Linear {
    int out = 0, in = 0;
    std::vector<float> w;  // [輸出][輸入]
    std::vector<float> b;
};

struct Block {
    Conv c1, c2;
};

// 預排 FP16 的 1×1 逐點卷積／線性層：權重以 [cout_blocks][cin][16] 半精度常駐記憶體，省一半記憶體與一半頻寬
struct Gemm1x1Fp16 {
    int cout = 0, cin = 0;
    std::vector<std::uint16_t> packed_w;
    std::vector<float> b;
};

// 預排 FP16 的 HWC 逐通道 Depthwise 卷積：權重以 [k][k][c_padded] 半精度常駐記憶體
struct DwConvFp16 {
    int c = 0, c_padded = 0, k = 0, pad = 0;
    std::vector<std::uint16_t> packed_w;
    std::vector<float> b;
};

// 照前向計算的順序把各層走一遍，記下特徵圖的大小與累計的乘加次數（載入時拿來和上限比）。
struct ForwardWork {
    int h = 0, w = 0;    // 現在的特徵圖幾列、幾行
    double total = 0.0;  // 到這裡為止幾次乘加

    void conv(const Conv& cv) {
        h = (h + 2 * cv.pad - cv.k) / cv.stride + 1;
        w = (w + 2 * cv.pad - cv.k) / cv.stride + 1;
        total += static_cast<double>(h) * static_cast<double>(w) * static_cast<double>(cv.cout) * static_cast<double>(cv.k) *
                 static_cast<double>(cv.k) * static_cast<double>(cv.cin);
    }
    void gemm1x1(const Gemm1x1Fp16& g) {
        total += static_cast<double>(h) * static_cast<double>(w) * static_cast<double>(g.cout) * static_cast<double>(g.cin);
    }
    void dwconv(const DwConvFp16& dw) {
        total += static_cast<double>(h) * static_cast<double>(w) * static_cast<double>(dw.c) * static_cast<double>(dw.k) *
                 static_cast<double>(dw.k);
    }
    void block(const Block& b) {
        conv(b.c1);
        conv(b.c2);
    }
    void shuffle2() {
        h *= 2;
        w *= 2;
    }
};

inline constexpr int kTileChannels = 16;
inline constexpr std::size_t kTileInputValues = 32768;
inline constexpr double kTileWork = 1.0e6;
inline constexpr double kParallelMinWork = 1.0e6;
inline constexpr std::size_t kGeluChunk = 16384;
inline constexpr std::size_t kGeluParallelMin = 2 * kGeluChunk;

// 執行緒本地的補零緩衝區守衛：避免每層卷積向作業系統動態配置／釋放十幾 MB 的分頁（消除 mmap / page-fault 開銷）。
struct PadScratchGuard {
    float* ptr = nullptr;
    std::vector<float> fallback;
    bool owns_tls = false;

    static std::vector<float>& tls_buf() {
        thread_local std::vector<float> buf;
        return buf;
    }
    static bool& tls_busy() {
        thread_local bool busy = false;
        return busy;
    }

    explicit PadScratchGuard(std::size_t count) {
        bool& busy = tls_busy();
        if (!busy) {
            busy = true;
            owns_tls = true;
            auto& buf = tls_buf();
            if (buf.size() < count) buf.resize(count);
            ptr = buf.data();
        } else {
            fallback.resize(count);
            ptr = fallback.data();
        }
    }
    ~PadScratchGuard() {
        if (owns_tls) tls_busy() = false;
    }
    PadScratchGuard(const PadScratchGuard&) = delete;
    PadScratchGuard& operator=(const PadScratchGuard&) = delete;
};

// 二維卷積。out 不可以和 in 是同一個。kernel 是內層迴圈用哪一種寫法，平常不必給（測試用來對照）。
inline void conv2d(const Conv& cv, const Map& in, Map& out, const Kernels& kernel = kernels()) {
    const int ho = (in.h + 2 * cv.pad - cv.k) / cv.stride + 1;
    const int wo = (in.w + 2 * cv.pad - cv.k) / cv.stride + 1;
    const int wp = in.w + 2 * cv.pad;
    const std::size_t cin = static_cast<std::size_t>(cv.cin);
    const std::size_t row_step = static_cast<std::size_t>(wp) * cin;

    const bool ragged = (cv.k * cv.cin) % 16 != 0;
    const std::size_t need_pad = (cv.pad > 0 || ragged)
                                     ? (static_cast<std::size_t>(in.h + 2 * cv.pad) * row_step + (ragged ? kConvSlack : 0))
                                     : 0;
    std::optional<PadScratchGuard> pad_guard;
    const float* src = in.v.data();
    if (need_pad > 0) {
        pad_guard.emplace(need_pad);
        float* padded = pad_guard->ptr;
        const auto pad = static_cast<std::size_t>(cv.pad);
        const auto side = pad * cin;
        const auto inner = static_cast<std::size_t>(in.w) * cin;
        std::fill_n(padded, pad * row_step, 0.0f);
        for (int y = 0; y < in.h; ++y) {
            float* row = padded + static_cast<std::size_t>(y + cv.pad) * row_step;
            std::fill_n(row, side, 0.0f);
            std::memcpy(row + side, in.at(y, 0), inner * sizeof(float));
            std::fill_n(row + side + inner, side, 0.0f);
        }
        std::fill(padded + static_cast<std::size_t>(in.h + cv.pad) * row_step, padded + need_pad, 0.0f);
        src = padded;
    }

    out.shape(ho, wo, cv.cout, Map::Init::overwrite);
    ConvTile whole{};
    whole.src = src;
    whole.weights = cv.w.data();
    whole.bias = cv.b.data();
    whole.dst = out.v.data();
    whole.row_step = row_step;
    whole.px_step = static_cast<std::size_t>(cv.stride) * cin;
    whole.stride = cv.stride;
    whole.k = cv.k;
    whole.seg = cv.k * cv.cin;
    whole.cout = cv.cout;
    whole.wo = wo;

    const int blocks = (cv.cout + kTileChannels - 1) / kTileChannels;
    const std::size_t band_values = static_cast<std::size_t>(cv.stride) * row_step;
    const double row_work = static_cast<double>(wo) * std::min(cv.cout, kTileChannels) * cv.k * whole.seg;
    const int band_rows = std::clamp(static_cast<int>(std::min(static_cast<double>(kTileInputValues / std::max<std::size_t>(band_values, 1)),
                                                                kTileWork / std::max(row_work, 1.0))),
                                     1, std::max(ho, 1));
    const int bands = (ho + band_rows - 1) / band_rows;
    const auto run = [&](int first, int last) {
        for (int index = first; index < last; ++index) {
            ConvTile tile = whole;
            tile.oc_begin = (index / bands) * kTileChannels;
            tile.oc_end = std::min(cv.cout, tile.oc_begin + kTileChannels);
            tile.oy_begin = (index % bands) * band_rows;
            tile.oy_end = std::min(ho, tile.oy_begin + band_rows);
            kernel.conv_tile(tile);
        }
    };
    const double work = static_cast<double>(ho) * wo * cv.cout * cv.k * whole.seg;
    if (work < kParallelMinWork) run(0, blocks * bands);
    else parallel_for(blocks * bands, 1, run);
}

// 預排 FP16 的 1×1 卷積（當 res_scale == nullptr 時 out.shape 覆寫；res_scale != nullptr 時直接融合累加進既有 out！）
inline void gemm1x1_fp16(const Gemm1x1Fp16& g, const Map& in, Map& out, const float* res_scale = nullptr,
                         const Kernels& kernel = kernels()) {
    const int total_m = in.h * in.w;
    if (res_scale == nullptr) out.shape(in.h, in.w, g.cout, Map::Init::overwrite);

    const int oc_blocks = (g.cout + kGemmBlockN - 1) / kGemmBlockN;
    const double m_work = static_cast<double>(std::min(g.cout, kGemmBlockN)) * static_cast<double>(g.cin);
    const int m_step = std::clamp(static_cast<int>(5.0e5 / std::max(m_work, 1.0)), 12, std::max(total_m, 12));
    const int m_tiles = (total_m + m_step - 1) / m_step;

    const auto run = [&](int first, int last) {
        for (int idx = first; idx < last; ++idx) {
            const int ob = idx / m_tiles;
            const int mb = idx % m_tiles;
            GemmFp16Tile tile{};
            tile.src = in.v.data();
            tile.packed_w = g.packed_w.data();
            tile.bias = g.b.data();
            tile.res_scale = res_scale;
            tile.dst = out.v.data();
            tile.cin = g.cin;
            tile.cout = g.cout;
            tile.m_begin = mb * m_step;
            tile.m_end = std::min(total_m, tile.m_begin + m_step);
            tile.oc_begin = ob * kGemmBlockN;
            tile.oc_end = std::min(g.cout, tile.oc_begin + kGemmBlockN);
            kernel.gemm_fp16(tile);
        }
    };
    const double work = static_cast<double>(total_m) * static_cast<double>(g.cout) * static_cast<double>(g.cin);
    if (work < 2.5e5 || oc_blocks * m_tiles <= 1) run(0, oc_blocks * m_tiles);
    else parallel_for(oc_blocks * m_tiles, 1, run);
}

// 預排 FP16 的 HWC 逐通道 Depthwise 卷積（out 不可以和 in 是同一個）
inline void dwconv2d_fp16(const DwConvFp16& dw, const Map& in, Map& out, const Kernels& kernel = kernels()) {
    out.shape(in.h, in.w, dw.c, Map::Init::overwrite);
    const double row_work = static_cast<double>(in.w) * static_cast<double>(dw.c) * static_cast<double>(dw.k * dw.k);
    const int rows_per_task = std::clamp(static_cast<int>(2.0e5 / std::max(row_work, 1.0)), 1, std::max(in.h, 1));
    const int tasks = (in.h + rows_per_task - 1) / rows_per_task;

    const auto run = [&](int first, int last) {
        for (int t = first; t < last; ++t) {
            DwConvFp16Rows r{};
            r.src = in.v.data();
            r.packed_w = dw.packed_w.data();
            r.bias = dw.b.data();
            r.dst = out.v.data();
            r.h = in.h;
            r.w = in.w;
            r.c = dw.c;
            r.c_padded = dw.c_padded;
            r.k = dw.k;
            r.pad = dw.pad;
            r.y_begin = t * rows_per_task;
            r.y_end = std::min(in.h, r.y_begin + rows_per_task);
            kernel.dwconv_fp16(r);
        }
    };
    if (row_work * in.h < 2.5e5 || tasks <= 1) run(0, tasks);
    else parallel_for(tasks, 1, run);
}

// GELU（PyTorch 預設的那一種，用誤差函數）。怎麼算的在 learned_kernels*.cpp。
inline void gelu_inplace(float* values, std::size_t count) {
    const Kernels& kernel = kernels();
    if (count < kGeluParallelMin) {
        kernel.gelu(values, count);
        return;
    }
    const int chunks = static_cast<int>((count + kGeluChunk - 1) / kGeluChunk);
    parallel_for(chunks, 1, [&](int first, int last) {
        for (int chunk = first; chunk < last; ++chunk) {
            const std::size_t begin = static_cast<std::size_t>(chunk) * kGeluChunk;
            kernel.gelu(values + begin, std::min(kGeluChunk, count - begin));
        }
    });
}

inline void gelu_inplace(std::vector<float>& v) { gelu_inplace(v.data(), v.size()); }

// 複製並同時套用 GELU（省去 res_block 先整張複製再重掃一遍記憶體的頻寬開銷，分塊內在 L1 快取完成，結果逐位元相同）
inline void gelu_copy(const float* src, float* dst, std::size_t count) {
    const Kernels& kernel = kernels();
    if (count < kGeluParallelMin) {
        std::memcpy(dst, src, count * sizeof(float));
        kernel.gelu(dst, count);
        return;
    }
    const int chunks = static_cast<int>((count + kGeluChunk - 1) / kGeluChunk);
    parallel_for(chunks, 1, [&](int first, int last) {
        for (int chunk = first; chunk < last; ++chunk) {
            const std::size_t begin = static_cast<std::size_t>(chunk) * kGeluChunk;
            const std::size_t len = std::min(kGeluChunk, count - begin);
            std::memcpy(dst + begin, src + begin, len * sizeof(float));
            kernel.gelu(dst + begin, len);
        }
    });
}

inline std::vector<float> apply(const Linear& l, const float* x) {
    std::vector<float> y(static_cast<std::size_t>(l.out));
    for (int o = 0; o < l.out; ++o) {
        const float* w = l.w.data() + static_cast<std::size_t>(o) * static_cast<std::size_t>(l.in);
        float s = l.b[static_cast<std::size_t>(o)];
        for (int i = 0; i < l.in; ++i) s += w[i] * x[i];
        y[static_cast<std::size_t>(o)] = s;
    }
    return y;
}

// 殘差塊：x ← x + c2(gelu(調整(c1(gelu(x)))))。
// 融合複製＋GELU、平行化 FiLM＋GELU 與殘差相加，每個元素算術順序不變（0-ULP 逐位元相容）。
inline void res_block(const Block& b, Map& x, const float* gamma, const float* beta, Map& t1, Map& t2) {
    t1.shape(x.h, x.w, x.c, Map::Init::overwrite);
    gelu_copy(x.v.data(), t1.v.data(), x.v.size());
    conv2d(b.c1, t1, t2);
    if (gamma != nullptr) {
        const std::size_t c = static_cast<std::size_t>(t2.c);
        const std::size_t pixels = static_cast<std::size_t>(t2.h) * static_cast<std::size_t>(t2.w);
        const Kernels& kernel = kernels();
        if (t2.v.size() < kGeluParallelMin) {
            for (std::size_t p = 0; p < pixels; ++p) {
                float* row = t2.v.data() + p * c;
                for (std::size_t ch = 0; ch < c; ++ch) row[ch] = row[ch] * (1.0f + gamma[ch]) + beta[ch];
            }
            kernel.gelu(t2.v.data(), t2.v.size());
        } else {
            const std::size_t px_per_chunk = std::max<std::size_t>(1, kGeluChunk / c);
            const int chunks = static_cast<int>((pixels + px_per_chunk - 1) / px_per_chunk);
            parallel_for(chunks, 1, [&](int first, int last) {
                for (int chunk = first; chunk < last; ++chunk) {
                    const std::size_t p0 = static_cast<std::size_t>(chunk) * px_per_chunk;
                    const std::size_t p1 = std::min(pixels, p0 + px_per_chunk);
                    for (std::size_t p = p0; p < p1; ++p) {
                        float* row = t2.v.data() + p * c;
                        for (std::size_t ch = 0; ch < c; ++ch) row[ch] = row[ch] * (1.0f + gamma[ch]) + beta[ch];
                    }
                    kernel.gelu(t2.v.data() + p0 * c, (p1 - p0) * c);
                }
            });
        }
    } else {
        gelu_inplace(t2.v);
    }
    conv2d(b.c2, t2, t1);
    const std::size_t n = x.v.size();
    if (n < kGeluParallelMin) {
        for (std::size_t i = 0; i < n; ++i) x.v[i] += t1.v[i];
    } else {
        const int chunks = static_cast<int>((n + kGeluChunk - 1) / kGeluChunk);
        parallel_for(chunks, 1, [&](int first, int last) {
            for (int chunk = first; chunk < last; ++chunk) {
                const std::size_t begin = static_cast<std::size_t>(chunk) * kGeluChunk;
                const std::size_t end = std::min(n, begin + kGeluChunk);
                for (std::size_t i = begin; i < end; ++i) x.v[i] += t1.v[i];
            }
        });
    }
}

// 把通道攤成兩倍的解析度：輸入 h×w×4c → 輸出 2h×2w×c（PyTorch 的 PixelShuffle(2)）
inline void pixel_shuffle2(const Map& in, Map& out) {
    const int c = in.c / 4;
    out.shape(in.h * 2, in.w * 2, c, Map::Init::overwrite);
    for (int y = 0; y < in.h; ++y)
        for (int x = 0; x < in.w; ++x) {
            const float* p = in.at(y, x);
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) {
                    float* q = out.at(2 * y + i, 2 * x + j);
                    for (int ch = 0; ch < c; ++ch) q[ch] = p[ch * 4 + i * 2 + j];
                }
        }
}

// 從解析好的張量組出模型：逐一核對名稱與形狀
struct Builder {
    const std::map<std::string, RawTensor>& tensors;
    std::string& error;
    std::size_t used = 0;

    const RawTensor* get(const std::string& name, std::initializer_list<int> dims) {
        const auto it = tensors.find(name);
        bool ok = it != tensors.end() && it->second.dims.size() == dims.size();
        if (ok) {
            std::size_t d = 0;
            for (int size : dims) ok = ok && it->second.dims[d++] == static_cast<std::uint32_t>(size);
        }
        if (!ok) {
            if (error.empty()) error = "權重檔缺少張量或形狀不符：" + name;
            return nullptr;
        }
        ++used;
        return &it->second;
    }

    bool conv(const std::string& name, int cout, int cin, int k, int stride, int pad, Conv& out) {
        const RawTensor* w = get(name + ".weight", {cout, cin, k, k});
        const RawTensor* b = get(name + ".bias", {cout});
        if (w == nullptr || b == nullptr) return false;
        out.cout = cout;
        out.cin = cin;
        out.k = k;
        out.stride = stride;
        out.pad = pad;
        out.b = b->data;
        out.w.resize(w->data.size());
        // PyTorch 的排列是 [輸出][輸入][列][行]，這裡要 [輸出][列][行][輸入]
        const std::size_t ks = static_cast<std::size_t>(k), cins = static_cast<std::size_t>(cin);
        std::size_t src = 0;
        for (std::size_t o = 0; o < static_cast<std::size_t>(cout); ++o)
            for (std::size_t i = 0; i < cins; ++i)
                for (std::size_t ky = 0; ky < ks; ++ky)
                    for (std::size_t kx = 0; kx < ks; ++kx) out.w[((o * ks + ky) * ks + kx) * cins + i] = w->data[src++];
        return true;
    }

    bool linear(const std::string& name, int out_size, int in_size, Linear& out) {
        const RawTensor* w = get(name + ".weight", {out_size, in_size});
        const RawTensor* b = get(name + ".bias", {out_size});
        if (w == nullptr || b == nullptr) return false;
        out.out = out_size;
        out.in = in_size;
        out.w = w->data;
        out.b = b->data;
        return true;
    }

    bool block(const std::string& name, int channels, Block& out) {
        return conv(name + ".c1", channels, channels, 3, 1, 1, out.c1) && conv(name + ".c2", channels, channels, 3, 1, 1, out.c2);
    }
};

// 從零複製切片直接組裝結構 3 大模型：1×1 與 Depthwise 卷積直接打包成半精度預排格式，省一半常駐記憶體與 75% 載入峰值
struct SliceBuilder {
    const std::map<std::string, RawTensorSlice>& tensors;
    std::string& error;
    std::size_t used = 0;

    const RawTensorSlice* get(const std::string& name, std::initializer_list<int> dims) {
        const auto it = tensors.find(name);
        bool ok = it != tensors.end() && it->second.dims.size() == dims.size();
        if (ok) {
            std::size_t d = 0;
            for (int size : dims) ok = ok && it->second.dims[d++] == static_cast<std::uint32_t>(size);
        }
        if (!ok) {
            if (error.empty()) error = "權重檔缺少張量或形狀不符：" + name;
            return nullptr;
        }
        ++used;
        return &it->second;
    }

    static float read_f32(const RawTensorSlice& s, std::size_t idx) {
        if (s.dtype == 1) return half_to_float(le16(s.bytes + 2 * idx));
        float v = 0.0f;
        const std::uint32_t bits = le32(s.bytes + 4 * idx);
        std::memcpy(&v, &bits, sizeof v);
        return v;
    }

    static std::uint16_t read_f16(const RawTensorSlice& s, std::size_t idx) {
        if (s.dtype == 1) return le16(s.bytes + 2 * idx);
        return float_to_half(read_f32(s, idx));
    }

    bool vec(const std::string& name, int n, std::vector<float>& out) {
        const RawTensorSlice* s = get(name, {n});
        if (s == nullptr) return false;
        out.resize(static_cast<std::size_t>(n));
        for (std::size_t i = 0; i < s->count; ++i) out[i] = read_f32(*s, i);
        return true;
    }

    bool mat(const std::string& name, int r, int c, std::vector<float>& out) {
        const RawTensorSlice* s = get(name, {r, c});
        if (s == nullptr) return false;
        out.resize(s->count);
        for (std::size_t i = 0; i < s->count; ++i) out[i] = read_f32(*s, i);
        return true;
    }

    bool linear(const std::string& name, int out_size, int in_size, Linear& out) {
        if (!mat(name + ".weight", out_size, in_size, out.w) || !vec(name + ".bias", out_size, out.b)) return false;
        out.out = out_size;
        out.in = in_size;
        return true;
    }

    bool conv(const std::string& name, int cout, int cin, int k, int stride, int pad, Conv& out) {
        const RawTensorSlice* w = get(name + ".weight", {cout, cin, k, k});
        if (w == nullptr || !vec(name + ".bias", cout, out.b)) return false;
        out.cout = cout;
        out.cin = cin;
        out.k = k;
        out.stride = stride;
        out.pad = pad;
        out.w.resize(w->count);
        const std::size_t ks = static_cast<std::size_t>(k), cins = static_cast<std::size_t>(cin);
        std::size_t src = 0;
        for (std::size_t o = 0; o < static_cast<std::size_t>(cout); ++o)
            for (std::size_t i = 0; i < cins; ++i)
                for (std::size_t ky = 0; ky < ks; ++ky)
                    for (std::size_t kx = 0; kx < ks; ++kx) out.w[((o * ks + ky) * ks + kx) * cins + i] = read_f32(*w, src++);
        return true;
    }

    // PyTorch 1×1 Conv2d 權重 [cout, cin, 1, 1] → 預排 FP16 [cout_blocks, cin, 16]
    bool gemm1x1(const std::string& name, int cout, int cin, Gemm1x1Fp16& out) {
        const RawTensorSlice* w = get(name + ".weight", {cout, cin, 1, 1});
        if (w == nullptr || !vec(name + ".bias", cout, out.b)) return false;
        out.cout = cout;
        out.cin = cin;
        const std::size_t blocks = static_cast<std::size_t>((cout + kGemmBlockN - 1) / kGemmBlockN);
        const std::size_t cins = static_cast<std::size_t>(cin);
        out.packed_w.assign(blocks * cins * kGemmBlockN, std::uint16_t{0});
        for (int o = 0; o < cout; ++o) {
            const std::size_t blk = static_cast<std::size_t>(o / kGemmBlockN);
            const std::size_t lane = static_cast<std::size_t>(o % kGemmBlockN);
            for (std::size_t i = 0; i < cins; ++i) {
                out.packed_w[(blk * cins + i) * kGemmBlockN + lane] = read_f16(*w, static_cast<std::size_t>(o) * cins + i);
            }
        }
        return true;
    }

    // PyTorch Depthwise Conv2d 權重 [c, 1, k, k] → 預排 FP16 [k, k, c_padded]
    bool dwconv(const std::string& name, int c, int k, int pad, DwConvFp16& out) {
        const RawTensorSlice* w = get(name + ".weight", {c, 1, k, k});
        if (w == nullptr || !vec(name + ".bias", c, out.b)) return false;
        out.c = c;
        out.c_padded = ((c + 15) / 16) * 16;
        out.k = k;
        out.pad = pad;
        const std::size_t ks = static_cast<std::size_t>(k);
        const std::size_t cp = static_cast<std::size_t>(out.c_padded);
        out.packed_w.assign(ks * ks * cp, std::uint16_t{0});
        for (int ch = 0; ch < c; ++ch) {
            for (std::size_t ky = 0; ky < ks; ++ky) {
                for (std::size_t kx = 0; kx < ks; ++kx) {
                    const std::size_t src_idx = (static_cast<std::size_t>(ch) * ks + ky) * ks + kx;
                    out.packed_w[(ky * ks + kx) * cp + static_cast<std::size_t>(ch)] = read_f16(*w, src_idx);
                }
            }
        }
        return true;
    }
};

}  // namespace nbtv::nn
