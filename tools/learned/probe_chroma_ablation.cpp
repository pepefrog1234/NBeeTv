/*
 * 獨立診斷工具：量測學習式影像模型對「不同半徑高彩度小色斑」的空間色度保留率，以及「單一潛在通道抹除」的亮度／色差敏感度。
 * 不修改核心、不須在 LearnedCodec::hq_mode() 預先登記新權重的 CRC-32，可直接餵入外接碟上的歷代中間權重（如 CC0、S2、A3、T3、B3）。
 *
 * 編譯（macOS Clang 或 Linux GCC 皆適用，於專案根目錄執行）：
 *   c++ -O3 -std=c++20 -pthread -Icore/include -Icore/src \
 *     tools/learned/probe_chroma_ablation.cpp \
 *     core/src/bits.cpp core/src/learned_codec.cpp core/src/learned_kernels.cpp \
 *     core/src/learned_kernels_avx2.cpp core/src/learned_kernels_neon.cpp core/src/parallel.cpp \
 *     -o /tmp/probe_chroma_ablation
 *
 * 執行：
 *   1) 不帶參數：預設比對版本庫內 Mode 8、10、14 三組新舊權重
 *      /tmp/probe_chroma_ablation
 *   2) 指定模式與任意多份權重並列比較（例如比較現行、CC0、A3、B1、B3）：
 *      /tmp/probe_chroma_ablation --mode 8 models/261201-1.bin /path/to/cc0.bin /path/to/a3.bin models/261225-6.bin /path/to/b3.bin
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numeric>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "learned_codec.hpp"
#include "modes.hpp"

using namespace nbtv;

namespace {

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// 對尚未在 LearnedCodec::hq_mode() 登記 CRC-32 的中間實驗權重，補做與正式 HQ 模式完全相同的分塊功率正規化（均方 0.5）。
void ensure_mode_normalization(const Mode& mode, const LearnedCodec& codec, std::vector<float>& values) {
    if (codec.is_hq() || mode.groups <= 1) return;
    const int gw = mode.image_width / 8;
    const int gh = mode.image_height / 8;
    const auto group_size = static_cast<std::size_t>(mode.group_values());
    const auto clean_size = static_cast<std::size_t>(mode.clean_channels * gw * gh);
    auto norm_span = [](std::span<float> s) {
        if (s.empty()) return;
        double power = 0.0;
        for (float v : s) power += static_cast<double>(v) * static_cast<double>(v);
        power /= static_cast<double>(s.size());
        const auto scale = static_cast<float>(std::sqrt(0.5 / (power + 1e-9)));
        for (float& v : s) v *= scale;
    };
    for (int g = 0; g < mode.groups; ++g) {
        auto grp = std::span<float>(values).subspan(static_cast<std::size_t>(g) * group_size, group_size);
        norm_span(grp.first(clean_size));
        norm_span(grp.subspan(clean_size));
    }
}

void rgb_to_ycbcr(const std::uint8_t* p, double& y, double& cb, double& cr) {
    y = 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
    cb = (p[2] - y) / 1.772;
    cr = (p[0] - y) / 1.402;
}

struct Metrics {
    double psnr_rgb = 0.0;
    double y_mae = 0.0;
    double c8 = 0.0;
    double chroma_gain = 1.0;
};

Metrics compute_metrics(const std::vector<std::uint8_t>& ref, const std::vector<std::uint8_t>& test, int w, int h) {
    Metrics m{};
    double mse = 0.0, y_err = 0.0;
    for (int i = 0; i < w * h; ++i) {
        for (int c = 0; c < 3; ++c) {
            const double d = static_cast<double>(ref[3 * i + c]) - test[3 * i + c];
            mse += d * d;
        }
        double yr, cbr, crr, yt, cbt, crt;
        rgb_to_ycbcr(&ref[3 * i], yr, cbr, crr);
        rgb_to_ycbcr(&test[3 * i], yt, cbt, crt);
        y_err += std::fabs(yr - yt);
    }
    mse /= (w * h * 3.0);
    m.psnr_rgb = 10.0 * std::log10(255.0 * 255.0 / std::max(mse, 1e-9));
    m.y_mae = y_err / (w * h);

    const int bw = w / 8, bh = h / 8, nb = bw * bh;
    std::vector<std::pair<double, double>> a_blk(nb), b_blk(nb);
    double sum_ax = 0.0, sum_ay = 0.0, sum_bx = 0.0, sum_by = 0.0;
    for (int by = 0; by < bh; ++by) {
        for (int bx = 0; bx < bw; ++bx) {
            double acb = 0.0, acr = 0.0, bcb = 0.0, bcr = 0.0;
            for (int dy = 0; dy < 8; ++dy) {
                for (int dx = 0; dx < 8; ++dx) {
                    const int idx = (by * 8 + dy) * w + (bx * 8 + dx);
                    double y0, cb0, cr0, y1, cb1, cr1;
                    rgb_to_ycbcr(&ref[3 * idx], y0, cb0, cr0);
                    rgb_to_ycbcr(&test[3 * idx], y1, cb1, cr1);
                    acb += cb0;
                    acr += cr0;
                    bcb += cb1;
                    bcr += cr1;
                }
            }
            acb /= 64.0;
            acr /= 64.0;
            bcb /= 64.0;
            bcr /= 64.0;
            a_blk[by * bw + bx] = {acb, acr};
            b_blk[by * bw + bx] = {bcb, bcr};
            sum_ax += acb;
            sum_ay += acr;
            sum_bx += bcb;
            sum_by += bcr;
            m.c8 += std::hypot(bcb - acb, bcr - acr);
        }
    }
    m.c8 /= nb;
    sum_ax /= nb;
    sum_ay /= nb;
    sum_bx /= nb;
    sum_by /= nb;
    double num = 0.0, den = 0.0;
    for (int i = 0; i < nb; ++i) {
        const double ax = a_blk[i].first - sum_ax, ay = a_blk[i].second - sum_ay;
        const double bx = b_blk[i].first - sum_bx, by = b_blk[i].second - sum_by;
        num += ax * bx + ay * by;
        den += ax * ax + ay * ay;
    }
    m.chroma_gain = den > 1e-9 ? num / den : 1.0;
    return m;
}

// 合成測試圖 1：帶自然起伏紋理的綠葉底色上，放置指定半徑的高彩度紅斑（原圖斑點內 R−G = 165.0）。
std::vector<std::uint8_t> make_red_spot_scene(int w, int h, int radius) {
    std::vector<std::uint8_t> img(static_cast<std::size_t>(w * h * 3));
    const int cx = w / 2, cy = h / 2;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int tex = static_cast<int>(12.0 * std::sin(x * 0.25) * std::cos(y * 0.20));
            int r = std::clamp(58 + tex, 0, 255);
            int g = std::clamp(112 + tex, 0, 255);
            int b = std::clamp(48 + tex / 2, 0, 255);
            if (std::hypot(x - cx, y - cy) <= radius) {
                r = 210;
                g = 45;
                b = 45;
            }
            const auto idx = static_cast<std::size_t>((y * w + x) * 3);
            img[idx + 0] = static_cast<std::uint8_t>(r);
            img[idx + 1] = static_cast<std::uint8_t>(g);
            img[idx + 2] = static_cast<std::uint8_t>(b);
        }
    }
    return img;
}

// 合成測試圖 2：中性灰紋理背景上排列 8 種色相區塊（紅、橙、黃、綠、青、藍、洋紅、膚色）。
std::vector<std::uint8_t> make_color_patches(int w, int h) {
    std::vector<std::uint8_t> img(static_cast<std::size_t>(w * h * 3));
    const std::array<std::array<int, 3>, 8> colors{{
        {215, 45, 45},   // Red
        {225, 130, 35},  // Orange
        {220, 205, 40},  // Yellow
        {45, 180, 60},   // Green
        {40, 185, 195},  // Cyan
        {50, 85, 215},   // Blue
        {195, 55, 190},  // Magenta
        {205, 150, 125}, // Skin
    }};
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int bg = std::clamp(120 + static_cast<int>(18.0 * std::sin(x * 0.15) * std::cos(y * 0.15)), 0, 255);
            const auto idx = static_cast<std::size_t>((y * w + x) * 3);
            img[idx + 0] = static_cast<std::uint8_t>(bg);
            img[idx + 1] = static_cast<std::uint8_t>(bg);
            img[idx + 2] = static_cast<std::uint8_t>(bg);
        }
    }
    const int pw = std::max(8, w / 9), ph = std::max(8, h / 6);
    for (int k = 0; k < 8; ++k) {
        const int gx = k % 4, gy = k / 4;
        const int x0 = (gx + 1) * w / 5 - pw / 2;
        const int y0 = (gy + 1) * h / 3 - ph / 2;
        for (int dy = 0; dy < ph; ++dy) {
            for (int dx = 0; dx < pw; ++dx) {
                const auto idx = static_cast<std::size_t>(((y0 + dy) * w + (x0 + dx)) * 3);
                img[idx + 0] = static_cast<std::uint8_t>(colors[k][0]);
                img[idx + 1] = static_cast<std::uint8_t>(colors[k][1]);
                img[idx + 2] = static_cast<std::uint8_t>(colors[k][2]);
            }
        }
    }
    return img;
}

struct LoadedModel {
    std::string label;
    std::unique_ptr<LearnedCodec> codec;
};

bool run_suite(int mode_id, const std::vector<std::string>& paths) {
    const Mode* mode_ptr = find_mode(mode_id);
    if (!mode_ptr) {
        std::fprintf(stderr, "找不到模式 %d\n", mode_id);
        return false;
    }
    const Mode& mode = *mode_ptr;
    const int w = mode.image_width, h = mode.image_height;

    std::vector<LoadedModel> models;
    for (const auto& path : paths) {
        auto bytes = read_file(path);
        std::string err;
        auto codec = LearnedCodec::load(bytes, &err);
        if (!codec) {
            std::fprintf(stderr, "無法載入 %s：%s\n", path.c_str(), err.c_str());
            return false;
        }
        if (codec->image_width() != w || codec->image_height() != h || codec->value_count() != mode.learned_values) {
            std::fprintf(stderr, "%s 尺寸或實數個數與模式 %d 不符\n", path.c_str(), mode_id);
            return false;
        }
        models.push_back({std::filesystem::path(path).stem().string(), std::move(codec)});
    }

    auto encode_full = [&](const LearnedCodec& c, const std::vector<std::uint8_t>& rgb) {
        std::vector<float> z(static_cast<std::size_t>(c.value_count()));
        c.encode(rgb, z);
        ensure_mode_normalization(mode, c, z);
        return z;
    };

    auto decode_full = [&](const LearnedCodec& c, const std::vector<float>& z, float snr_db) {
        std::vector<float> rel(z.size(), 1.0f);
        std::vector<std::uint8_t> out(static_cast<std::size_t>(c.rgb_bytes()));
        c.decode(z, rel, snr_db, out);
        return out;
    };

    std::printf("================================================================\n");
    std::printf("Mode %d (%dx%d, groups=%d, group_ch=%d, clean_ch=%d)\n",
                mode.id, w, h, mode.groups, mode.group_channels(), mode.clean_channels);
    for (const auto& m : models) {
        const char* norm_tag = mode.groups <= 1 ? "whole-norm" : (m.codec->is_hq() ? "registered HQ" : "auto block-norm");
        std::printf("  %-14s CRC-32 = %08X (%s)\n", m.label.c_str(), m.codec->model_id(), norm_tag);
    }

    // (1) 紅斑半徑掃描（無通道收齊，SNR = 30 dB）
    std::printf("\n[1] 綠底紅斑半徑掃描（無通道收齊 SNR=30dB，原圖斑點中心 R-G = 165.0）：\n");
    std::printf("  %-11s", "Radius");
    for (const auto& m : models) std::printf(" | %-19s", m.label.c_str());
    std::printf("\n");
    for (int rad : {2, 4, 8, 16, 28}) {
        if (rad * 2 >= h) continue;
        const auto img = make_red_spot_scene(w, h, rad);
        std::printf("  r = %2d px  ", rad);
        const int cx = w / 2, cy = h / 2, half = std::max(1, rad / 2);
        for (const auto& m : models) {
            const auto z = encode_full(*m.codec, img);
            const auto dec = decode_full(*m.codec, z, 30.0f);
            double rg_sum = 0.0;
            int cnt = 0;
            for (int y = cy - half; y <= cy + half; ++y) {
                for (int x = cx - half; x <= cx + half; ++x) {
                    if (std::hypot(x - cx, y - cy) <= std::max(1.0, rad * 0.6)) {
                        const int idx = (y * w + x) * 3;
                        rg_sum += static_cast<int>(dec[idx + 0]) - static_cast<int>(dec[idx + 1]);
                        ++cnt;
                    }
                }
            }
            const double rg = rg_sum / std::max(1, cnt);
            std::printf(" | %6.1f (%6.1f%%)   ", rg, 100.0 * rg / 165.0);
        }
        std::printf("\n");
    }

    // (2) 八色塊無通道指標與逐通道單獨抹除敏感度
    // 注意：單通道抹除量測的是「相對於模型自身完整輸出的變動幅度（敏感度）」，並非偏離原圖的方向。
    const auto patches = make_color_patches(w, h);
    std::printf("\n[2] 八色塊無通道重建（SNR=30dB）與單一潛在通道抹除敏感度（SNR=20dB，相對自身完整輸出）：\n");
    for (const auto& m : models) {
        const auto z = encode_full(*m.codec, patches);
        const auto dec30 = decode_full(*m.codec, z, 30.0f);
        const auto clean_m = compute_metrics(patches, dec30, w, h);

        const auto base20 = decode_full(*m.codec, z, 20.0f);
        const int latent = m.codec->latent_channels();
        const int plane = (w / 8) * (h / 8);
        std::vector<double> dy(static_cast<std::size_t>(latent)), dc8(static_cast<std::size_t>(latent));
        for (int c = 0; c < latent; ++c) {
            auto z_drop = z;
            std::vector<float> rel_drop(z.size(), 1.0f);
            for (int i = 0; i < plane; ++i) {
                const auto idx = static_cast<std::size_t>(c * plane + i);
                z_drop[idx] = 0.0f;
                rel_drop[idx] = 0.0f;
            }
            std::vector<std::uint8_t> out(static_cast<std::size_t>(m.codec->rgb_bytes()));
            m.codec->decode(z_drop, rel_drop, 20.0f, out);
            const auto diff_m = compute_metrics(base20, out, w, h);
            dy[static_cast<std::size_t>(c)] = diff_m.y_mae;
            dc8[static_cast<std::size_t>(c)] = diff_m.c8;
        }
        auto sum_and_top6 = [](std::vector<double> v) {
            const double total = std::accumulate(v.begin(), v.end(), 0.0);
            std::sort(v.rbegin(), v.rend());
            const int k = std::max(1, static_cast<int>(v.size()) / 6);
            const double top = std::accumulate(v.begin(), v.begin() + k, 0.0);
            return std::make_pair(total, total > 1e-9 ? 100.0 * top / total : 0.0);
        };
        const auto [sum_y, top_y] = sum_and_top6(dy);
        const auto [sum_c, top_c] = sum_and_top6(dc8);
        std::printf("  %-14s | PSNR=%5.2fdB Y-MAE=%4.2f C8=%4.2f Gain=%5.3f | Sum(dY)=%5.2f (top1/6=%4.1f%%) Sum(dC8)=%5.2f (top1/6=%4.1f%%)\n",
                    m.label.c_str(), clean_m.psnr_rgb, clean_m.y_mae, clean_m.c8, clean_m.chroma_gain,
                    sum_y, top_y, sum_c, top_c);
    }
    std::printf("\n");
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 1) {
        return (run_suite(8, {"models/261201-1.bin", "models/261225-6.bin"}) &&
                run_suite(10, {"models/261201-3.bin", "models/261224-30.bin"}) &&
                run_suite(14, {"models/261123-4.bin", "models/261224-20.bin"}))
                   ? 0
                   : 1;
    }
    if (argc >= 4 && std::string(argv[1]) == "--mode") {
        const int mode_id = std::atoi(argv[2]);
        std::vector<std::string> paths(argv + 3, argv + argc);
        return run_suite(mode_id, paths) ? 0 : 1;
    }
    std::fprintf(stderr, "用法：%s [--mode <模式編號> <權重1.bin> <權重2.bin> ...]\n", argv[0]);
    return 2;
}
