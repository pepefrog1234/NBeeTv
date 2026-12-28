// 結構 3（FastHQJSCC，tools/learned/fast_hq/fast_hq_model.py）的高效能 C++ 推論實作：
//   - 權重以零複製切片直接載入成預排 FP16（1×1 外積 GEMM 與 HWC Depthwise 卷積），常駐記憶體減半；
//   - 融合 ChannelRMSNorm2d + 2D 位置嵌入 + FiLM、GlobalResponseNorm2d、GEGLU 與 2D 多頭 Scaled Dot-Product Attention；
//   - 執行緒本地的工作區（FastHQScratch）重用所有特徵圖緩衝，單幀編碼與解碼過程零動態記憶體配置；
//   - 所有切塊只依層形狀決定，1 條與 N 條執行緒的計算結果逐位元相同。
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "learned_nn.hpp"

namespace nbtv::nn {

inline constexpr float kFastHqMaxSnrDb = 32.0f;
inline constexpr float kFastHqMinSnrDb = -6.0f;

struct RMSNorm2d {
    int c = 0;
    float eps = 1e-6f;
    std::vector<float> weight;
    std::vector<float> bias;
};

struct GRN2d {
    int c = 0;
    float eps = 1e-6f;
    std::vector<float> gamma;
    std::vector<float> beta;
};

struct ConvNeXtV2 {
    int dim = 0;
    int hidden = 0;
    bool has_film = false;
    DwConvFp16 dw;
    RMSNorm2d norm;
    Gemm1x1Fp16 pw1;
    GRN2d grn;
    Gemm1x1Fp16 pw2;
    std::vector<float> gamma_res;
    Linear film;
};

struct HybridTransformer2d {
    int dim = 0;
    int num_heads = 0;
    int head_dim = 0;
    int grid_h = 0;
    int grid_w = 0;
    int hidden = 0;
    bool has_film = false;
    std::vector<float> pos_hwc;  // 預先展開好的 [grid_h * grid_w * dim]
    RMSNorm2d norm1;
    Gemm1x1Fp16 qkv;
    Gemm1x1Fp16 proj;
    std::vector<float> ls1;
    RMSNorm2d norm2;
    Gemm1x1Fp16 ffn_in;
    DwConvFp16 ffn_dw;
    Gemm1x1Fp16 ffn_out;
    std::vector<float> ls2;
    Linear film;
};

struct FastHQSubspaceFrame {
    std::span<const float> values;     // 原始等化後的 y [1920]（尚未乘 reliability）
    std::span<const float> noise_var;  // 各實數的複數雜訊變異數 bvar [1920]
    int phase = -1;                    // 0..3；-1 表示由正交微信標自動辨識
};

struct FastHQModel {
    bool is_subspace = false;  // false = 結構 3（單相位），true = 結構 4（四相位子空間漸進補細節）
    int image_w = 192;
    int image_h = 144;
    int reals = 1920;
    int widths[5] = {48, 96, 192, 384, 512};
    int cond_dim = 128;

    int c6x8_ch = 0;
    int c9_luma_ch = 0;
    int c9_chroma_ch = 0;
    int f18_luma_ch = 0;

    int gh6() const { return image_h / 24; }
    int gw6() const { return image_w / 24; }
    int gh9() const { return image_h / 16; }
    int gw9() const { return image_w / 16; }
    int gh18() const { return image_h / 8; }
    int gw18() const { return image_w / 8; }

    int c6_vals() const { return c6x8_ch * gh6() * gw6(); }
    int c9_luma_vals() const { return c9_luma_ch * gh9() * gw9(); }
    int c9_chroma_vals() const { return c9_chroma_ch * gh9() * gw9(); }
    int f18_vals() const { return f18_luma_ch * gh18() * gw18(); }

    // ── Encoder ──
    Conv enc_stem;
    ConvNeXtV2 enc_s0[2];
    RMSNorm2d enc_d1_norm;
    Conv enc_d1_conv;
    ConvNeXtV2 enc_s1[3];
    RMSNorm2d enc_d2_norm;
    Conv enc_d2_conv;
    ConvNeXtV2 enc_s2[4];
    RMSNorm2d enc_d3_norm;
    Conv enc_d3_conv;
    ConvNeXtV2 enc_s3_cnx0, enc_s3_cnx2;
    HybridTransformer2d enc_s3_tr1, enc_s3_tr3, enc_s3_tr4;
    RMSNorm2d enc_d4_norm;
    Conv enc_d4_conv;
    HybridTransformer2d enc_s4[3];

    // Optional 6×8 anchor
    RMSNorm2d enc_to6_norm;
    Conv enc_to6_c1;
    Gemm1x1Fp16 enc_to6_c2;
    Conv enc_pred6_c1;
    Gemm1x1Fp16 enc_pred6_c2;

    RMSNorm2d enc_h9y_norm;
    Gemm1x1Fp16 enc_h9y_conv;
    RMSNorm2d enc_h9c_norm;
    Gemm1x1Fp16 enc_h9c_c1;
    Gemm1x1Fp16 enc_h9c_c2;

    Conv enc_c2f_c1;
    Gemm1x1Fp16 enc_c2f_c2;
    RMSNorm2d enc_fin_norm0;
    Gemm1x1Fp16 enc_fin_c1;
    ConvNeXtV2 enc_fin_cnx;
    RMSNorm2d enc_fin_norm3;
    Gemm1x1Fp16 enc_fin_c4;
    // 結構 4 新增：四相位子空間編碼頭與跨相位時空動作閘
    ConvNeXtV2 enc_sub_cnx;
    RMSNorm2d enc_sub_norm;
    Gemm1x1Fp16 enc_sub_head;  // [12, w3] = 4 相位 × 3 通道
    Conv motion_sketch_c0[4];
    Gemm1x1Fp16 motion_sketch_c2[4];
    Conv motion_est0, motion_est2, motion_est4, motion_est6;
    Linear motion_rule0, motion_rule2, motion_rule4;
    std::array<int, 8 * 18 * 24> coarse_to_18_gather{};
    std::array<float, 4> enc_scale_gains{};

    // ── Decoder ──
    Linear dec_cond0, dec_cond2, dec_cond4;
    Conv dec_inp9;
    HybridTransformer2d dec_s4[4];
    RMSNorm2d dec_up43_norm;
    Gemm1x1Fp16 dec_up43_conv;

    Gemm1x1Fp16 dec_fuse18;          // 結構 3：[w3, w3 + 9]；結構 4：[w3, w3 + 40]
    ConvNeXtV2 dec_sub_post_cnx;     // 結構 4：四相位融合後的殘差細化區塊
    HybridTransformer2d dec_s3_tr0, dec_s3_tr2, dec_s3_tr4;
    ConvNeXtV2 dec_s3_cnx1, dec_s3_cnx3;
    RMSNorm2d dec_up32_norm;
    Conv dec_up32_conv;

    ConvNeXtV2 dec_s2[4];
    RMSNorm2d dec_up21_norm;
    Conv dec_up21_conv;

    ConvNeXtV2 dec_s1[3];
    RMSNorm2d dec_up10_norm;
    Conv dec_up10_conv;

    ConvNeXtV2 dec_s0[2];
    RMSNorm2d dec_norm_out;
    Conv dec_head_y;
    DwConvFp16 dec_cbcr_dw;
    Gemm1x1Fp16 dec_cbcr_pw1;
    Gemm1x1Fp16 dec_cbcr_pw2;
    Linear dec_achrom0, dec_achrom2;

    double enc_work = 0.0;
    double dec_work = 0.0;
};

// ---------------------------------------------------------------- 融合逐元素、正規化與注意力算子

// 融合：[+ pos_hwc] → ChannelRMSNorm2d → [* (1 + film_g) + film_b]
// 每個像素在 L1 快取內一次讀寫完成，避免拆成三次獨立的全圖掃描。
inline void rmsnorm_film_2d(const RMSNorm2d& rn, const Map& in, Map& out, const float* pos_hwc = nullptr,
                            const float* film_g = nullptr, const float* film_b = nullptr) {
    if (&out != &in) out.shape(in.h, in.w, in.c, Map::Init::overwrite);
    const std::size_t pixels = static_cast<std::size_t>(in.h) * static_cast<std::size_t>(in.w);
    const std::size_t c = static_cast<std::size_t>(rn.c);
    const float inv_c = 1.0f / static_cast<float>(c);
    const float eps = rn.eps;
    const float* w = rn.weight.data();
    const float* b = rn.bias.data();

    const auto run_range = [&](std::size_t p0, std::size_t p1) {
        for (std::size_t p = p0; p < p1; ++p) {
            const float* xp = in.v.data() + p * c;
            float* yp = out.v.data() + p * c;
            const float* pp = pos_hwc != nullptr ? (pos_hwc + p * c) : nullptr;
            float sum_sq = 0.0f;
            if (pp != nullptr) {
                for (std::size_t i = 0; i < c; ++i) {
                    const float v = xp[i] + pp[i];
                    yp[i] = v;
                    sum_sq += v * v;
                }
                const float inv_rms = 1.0f / std::sqrt(sum_sq * inv_c + eps);
                if (film_g != nullptr) {
                    for (std::size_t i = 0; i < c; ++i)
                        yp[i] = (yp[i] * inv_rms * w[i] + b[i]) * (1.0f + film_g[i]) + film_b[i];
                } else {
                    for (std::size_t i = 0; i < c; ++i) yp[i] = yp[i] * inv_rms * w[i] + b[i];
                }
            } else {
                for (std::size_t i = 0; i < c; ++i) sum_sq += xp[i] * xp[i];
                const float inv_rms = 1.0f / std::sqrt(sum_sq * inv_c + eps);
                if (film_g != nullptr) {
                    for (std::size_t i = 0; i < c; ++i)
                        yp[i] = (xp[i] * inv_rms * w[i] + b[i]) * (1.0f + film_g[i]) + film_b[i];
                } else {
                    for (std::size_t i = 0; i < c; ++i) yp[i] = xp[i] * inv_rms * w[i] + b[i];
                }
            }
        }
    };

    if (pixels * c < kGeluParallelMin) {
        run_range(0, pixels);
    } else {
        const std::size_t grain = std::max<std::size_t>(16, 8192 / c);
        const int tasks = static_cast<int>((pixels + grain - 1) / grain);
        parallel_for(tasks, 1, [&](int first, int last) {
            for (int t = first; t < last; ++t) {
                const std::size_t p0 = static_cast<std::size_t>(t) * grain;
                run_range(p0, std::min(pixels, p0 + grain));
            }
        });
    }
}

// GlobalResponseNorm2d：gx[c] = sqrt(mean_{y,x}(x^2) + eps)，nx[c] = gx[c] / (mean_c(gx) + eps)，
// x[y,x,c] ← x[y,x,c] * (1 + gamma[c] * nx[c]) + beta[c]
inline void grn_inplace_2d(const GRN2d& grn, Map& x, std::vector<float>& scale_buf) {
    const std::size_t pixels = static_cast<std::size_t>(x.h) * static_cast<std::size_t>(x.w);
    const std::size_t c = static_cast<std::size_t>(grn.c);
    scale_buf.assign(c, 0.0f);

    // 為確保 1 條與 N 條執行緒逐位元一致，當像素多時先按固定分塊各自對像素求和，再依分塊順序加總
    constexpr std::size_t kBlockPx = 256;
    if (pixels <= kBlockPx) {
        for (std::size_t p = 0; p < pixels; ++p) {
            const float* row = x.v.data() + p * c;
            for (std::size_t ch = 0; ch < c; ++ch) scale_buf[ch] += row[ch] * row[ch];
        }
    } else {
        const int blocks = static_cast<int>((pixels + kBlockPx - 1) / kBlockPx);
        std::vector<float> partials(static_cast<std::size_t>(blocks) * c, 0.0f);
        parallel_for(blocks, 1, [&](int first, int last) {
            for (int b = first; b < last; ++b) {
                const std::size_t p0 = static_cast<std::size_t>(b) * kBlockPx;
                const std::size_t p1 = std::min(pixels, p0 + kBlockPx);
                float* acc = partials.data() + static_cast<std::size_t>(b) * c;
                for (std::size_t p = p0; p < p1; ++p) {
                    const float* row = x.v.data() + p * c;
                    for (std::size_t ch = 0; ch < c; ++ch) acc[ch] += row[ch] * row[ch];
                }
            }
        });
        for (int b = 0; b < blocks; ++b) {
            const float* acc = partials.data() + static_cast<std::size_t>(b) * c;
            for (std::size_t ch = 0; ch < c; ++ch) scale_buf[ch] += acc[ch];
        }
    }

    const float inv_px = 1.0f / static_cast<float>(pixels);
    float sum_gx = 0.0f;
    for (std::size_t ch = 0; ch < c; ++ch) {
        const float gx = std::sqrt(scale_buf[ch] * inv_px + grn.eps);
        scale_buf[ch] = gx;
        sum_gx += gx;
    }
    const float inv_mean_gx = 1.0f / (sum_gx / static_cast<float>(c) + grn.eps);
    for (std::size_t ch = 0; ch < c; ++ch) {
        scale_buf[ch] = 1.0f + grn.gamma[ch] * (scale_buf[ch] * inv_mean_gx);
    }

    const float* sc = scale_buf.data();
    const float* bt = grn.beta.data();
    const auto apply_px = [&](std::size_t p0, std::size_t p1) {
        for (std::size_t p = p0; p < p1; ++p) {
            float* row = x.v.data() + p * c;
            for (std::size_t ch = 0; ch < c; ++ch) row[ch] = row[ch] * sc[ch] + bt[ch];
        }
    };
    if (pixels * c < kGeluParallelMin) {
        apply_px(0, pixels);
    } else {
        const std::size_t grain = std::max<std::size_t>(16, 8192 / c);
        const int tasks = static_cast<int>((pixels + grain - 1) / grain);
        parallel_for(tasks, 1, [&](int first, int last) {
            for (int t = first; t < last; ++t) {
                const std::size_t p0 = static_cast<std::size_t>(t) * grain;
                apply_px(p0, std::min(pixels, p0 + grain));
            }
        });
    }
}

// 融合 GEGLU：in 為 [h, w, 2*hidden]（前半 u、後半 gate），out 為 [h, w, hidden] = u * gelu(gate)
inline void geglu_2d(Map& in_2h, Map& out_h) {
    const int hidden = in_2h.c / 2;
    out_h.shape(in_2h.h, in_2h.w, hidden, Map::Init::overwrite);
    const std::size_t pixels = static_cast<std::size_t>(in_2h.h) * static_cast<std::size_t>(in_2h.w);
    const std::size_t hid = static_cast<std::size_t>(hidden);
    const Kernels& kernel = kernels();

    const auto run_px = [&](std::size_t p0, std::size_t p1) {
        for (std::size_t p = p0; p < p1; ++p) {
            float* src = in_2h.v.data() + p * (2 * hid);
            float* gate = src + hid;
            kernel.gelu(gate, hid);
            float* dst = out_h.v.data() + p * hid;
            for (std::size_t c = 0; c < hid; ++c) dst[c] = src[c] * gate[c];
        }
    };
    if (pixels * hid < kGeluParallelMin) {
        run_px(0, pixels);
    } else {
        const std::size_t grain = std::max<std::size_t>(8, 4096 / hid);
        const int tasks = static_cast<int>((pixels + grain - 1) / grain);
        parallel_for(tasks, 1, [&](int first, int last) {
            for (int t = first; t < last; ++t) {
                const std::size_t p0 = static_cast<std::size_t>(t) * grain;
                run_px(p0, std::min(pixels, p0 + grain));
            }
        });
    }
}

// 2D 多頭 Scaled Dot-Product Attention：qkv 為 HWC [H, W, 3*dim]（依序 Q[dim]、K[dim]、V[dim]），輸出 HWC [H, W, dim]
inline void sdpa_2d(const Map& qkv, int num_heads, int head_dim, Map& attn_out) {
    const int n_tok = qkv.h * qkv.w;
    const int dim = num_heads * head_dim;
    attn_out.shape(qkv.h, qkv.w, dim, Map::Init::overwrite);
    const float scale = 1.0f / std::sqrt(static_cast<float>(head_dim));
    const std::size_t stride3 = static_cast<std::size_t>(3 * dim);
    const std::size_t d_sz = static_cast<std::size_t>(head_dim);

    // 24×18 (432 tokens, 6 heads) 與 12×9 (108 tokens, 8 heads)：以 (head × 36 query tokens) 為確定性工作塊平行化
    constexpr int kQueryBlock = 36;
    const int q_blocks = (n_tok + kQueryBlock - 1) / kQueryBlock;
    const int total_tasks = num_heads * q_blocks;

    parallel_for(total_tasks, 1, [&](int first, int last) {
        std::vector<float> scores(static_cast<std::size_t>(n_tok));
        for (int task = first; task < last; ++task) {
            const int hd = task / q_blocks;
            const int qb = task % q_blocks;
            const int q0 = qb * kQueryBlock;
            const int q1 = std::min(n_tok, q0 + kQueryBlock);
            const std::size_t h_off = static_cast<std::size_t>(hd * head_dim);

            for (int t = q0; t < q1; ++t) {
                const float* q_ptr = qkv.v.data() + static_cast<std::size_t>(t) * stride3 + h_off;
                float max_s = -1e30f;
                for (int s = 0; s < n_tok; ++s) {
                    const float* k_ptr = qkv.v.data() + static_cast<std::size_t>(s) * stride3 + static_cast<std::size_t>(dim) + h_off;
                    float dot = 0.0f;
                    for (std::size_t d = 0; d < d_sz; ++d) dot += q_ptr[d] * k_ptr[d];
                    const float sc = dot * scale;
                    scores[static_cast<std::size_t>(s)] = sc;
                    if (sc > max_s) max_s = sc;
                }
                float sum_exp = 0.0f;
                for (int s = 0; s < n_tok; ++s) {
                    const float p = std::exp(scores[static_cast<std::size_t>(s)] - max_s);
                    scores[static_cast<std::size_t>(s)] = p;
                    sum_exp += p;
                }
                const float inv_sum = 1.0f / sum_exp;
                float* out_ptr = attn_out.v.data() + static_cast<std::size_t>(t * dim) + h_off;
                std::fill_n(out_ptr, d_sz, 0.0f);
                for (int s = 0; s < n_tok; ++s) {
                    const float w = scores[static_cast<std::size_t>(s)] * inv_sum;
                    const float* v_ptr = qkv.v.data() + static_cast<std::size_t>(s) * stride3 + static_cast<std::size_t>(2 * dim) + h_off;
                    for (std::size_t d = 0; d < d_sz; ++d) out_ptr[d] += w * v_ptr[d];
                }
            }
        }
    });
}

// PyTorch F.interpolate(..., mode="bilinear", align_corners=False) 的精確 HWC 實作
inline void bilinear_resize_hwc(const Map& in, int out_h, int out_w, Map& out) {
    out.shape(out_h, out_w, in.c, Map::Init::overwrite);
    const float scale_y = static_cast<float>(in.h) / static_cast<float>(out_h);
    const float scale_x = static_cast<float>(in.w) / static_cast<float>(out_w);
    const int c = in.c;

    for (int oy = 0; oy < out_h; ++oy) {
        const float sy = scale_y * (static_cast<float>(oy) + 0.5f) - 0.5f;
        int y0 = 0, y1 = 0;
        float wy = 0.0f;
        if (sy <= 0.0f) {
            y0 = y1 = 0;
            wy = 0.0f;
        } else if (sy >= static_cast<float>(in.h - 1)) {
            y0 = y1 = in.h - 1;
            wy = 0.0f;
        } else {
            y0 = static_cast<int>(std::floor(sy));
            y1 = y0 + 1;
            wy = sy - static_cast<float>(y0);
        }
        const float wy0 = 1.0f - wy;

        for (int ox = 0; ox < out_w; ++ox) {
            const float sx = scale_x * (static_cast<float>(ox) + 0.5f) - 0.5f;
            int x0 = 0, x1 = 0;
            float wx = 0.0f;
            if (sx <= 0.0f) {
                x0 = x1 = 0;
                wx = 0.0f;
            } else if (sx >= static_cast<float>(in.w - 1)) {
                x0 = x1 = in.w - 1;
                wx = 0.0f;
            } else {
                x0 = static_cast<int>(std::floor(sx));
                x1 = x0 + 1;
                wx = sx - static_cast<float>(x0);
            }
            const float wx0 = 1.0f - wx;
            const float w00 = wy0 * wx0, w01 = wy0 * wx, w10 = wy * wx0, w11 = wy * wx;
            const float* p00 = in.at(y0, x0);
            const float* p01 = in.at(y0, x1);
            const float* p10 = in.at(y1, x0);
            const float* p11 = in.at(y1, x1);
            float* dst = out.at(oy, ox);
            for (int ch = 0; ch < c; ++ch) dst[ch] = w00 * p00[ch] + w01 * p01[ch] + w10 * p10[ch] + w11 * p11[ch];
        }
    }
}

struct FastHQScratch {
    Map m0, m1, m2, m3, m4, tmp_a, tmp_b, tmp_c;
    std::vector<float> grn_buf;
};

inline void run_convnext_v2(const ConvNeXtV2& blk, Map& x, const float* cond, FastHQScratch& sc) {
    dwconv2d_fp16(blk.dw, x, sc.tmp_a);
    if (blk.has_film && cond != nullptr) {
        const std::vector<float> gb = apply(blk.film, cond);
        rmsnorm_film_2d(blk.norm, sc.tmp_a, sc.tmp_a, nullptr, gb.data(), gb.data() + blk.dim);
    } else {
        rmsnorm_film_2d(blk.norm, sc.tmp_a, sc.tmp_a);
    }
    gemm1x1_fp16(blk.pw1, sc.tmp_a, sc.tmp_b);
    gelu_inplace(sc.tmp_b.v);
    grn_inplace_2d(blk.grn, sc.tmp_b, sc.grn_buf);
    gemm1x1_fp16(blk.pw2, sc.tmp_b, x, blk.gamma_res.data());
}

inline void run_hybrid_transformer(const HybridTransformer2d& blk, Map& x, const float* cond, FastHQScratch& sc) {
    std::vector<float> film_gb;
    const float *g1 = nullptr, *b1 = nullptr, *g2 = nullptr, *b2 = nullptr;
    if (blk.has_film && cond != nullptr) {
        film_gb = apply(blk.film, cond);
        g1 = film_gb.data();
        b1 = g1 + blk.dim;
        g2 = b1 + blk.dim;
        b2 = g2 + blk.dim;
    }

    rmsnorm_film_2d(blk.norm1, x, sc.tmp_a, blk.pos_hwc.data(), g1, b1);
    gemm1x1_fp16(blk.qkv, sc.tmp_a, sc.tmp_b);
    sdpa_2d(sc.tmp_b, blk.num_heads, blk.head_dim, sc.tmp_a);
    gemm1x1_fp16(blk.proj, sc.tmp_a, x, blk.ls1.data());

    rmsnorm_film_2d(blk.norm2, x, sc.tmp_a, nullptr, g2, b2);
    gemm1x1_fp16(blk.ffn_in, sc.tmp_a, sc.tmp_b);
    dwconv2d_fp16(blk.ffn_dw, sc.tmp_b, sc.tmp_c);
    geglu_2d(sc.tmp_c, sc.tmp_a);
    gemm1x1_fp16(blk.ffn_out, sc.tmp_a, x, blk.ls2.data());
}

// ---------------------------------------------------------------- 組裝結構 3 模型與計算工作量

inline bool load_rmsnorm(SliceBuilder& b, const std::string& name, int c, RMSNorm2d& out) {
    out.c = c;
    return b.vec(name + ".weight", c, out.weight) && b.vec(name + ".bias", c, out.bias);
}

inline bool load_grn(SliceBuilder& b, const std::string& name, int c, GRN2d& out) {
    out.c = c;
    return b.vec(name + ".gamma", c, out.gamma) && b.vec(name + ".beta", c, out.beta);
}

inline bool load_convnext_v2(SliceBuilder& b, const std::string& name, int dim, int expand, int k, int cond_dim, ConvNeXtV2& out) {
    out.dim = dim;
    out.hidden = dim * expand;
    out.has_film = cond_dim > 0;
    bool ok = b.dwconv(name + ".dw", dim, k, k / 2, out.dw) &&
              load_rmsnorm(b, name + ".norm", dim, out.norm) &&
              b.gemm1x1(name + ".pw1", out.hidden, dim, out.pw1) &&
              load_grn(b, name + ".grn", out.hidden, out.grn) &&
              b.gemm1x1(name + ".pw2", dim, out.hidden, out.pw2) &&
              b.vec(name + ".gamma_res", dim, out.gamma_res);
    if (ok && out.has_film) ok = b.linear(name + ".film", 2 * dim, cond_dim, out.film);
    return ok;
}

inline bool load_hybrid_tr(SliceBuilder& b, const std::string& name, int dim, int heads, int gh, int gw, int mlp_ratio, int cond_dim,
                           HybridTransformer2d& out) {
    out.dim = dim;
    out.num_heads = heads;
    out.head_dim = dim / heads;
    out.grid_h = gh;
    out.grid_w = gw;
    out.hidden = dim * mlp_ratio;
    out.has_film = cond_dim > 0;

    std::vector<float> pos_h, pos_w;
    bool ok = b.mat(name + ".pos_h", dim, gh, pos_h) &&
              b.mat(name + ".pos_w", dim, gw, pos_w) &&
              load_rmsnorm(b, name + ".norm1", dim, out.norm1) &&
              b.gemm1x1(name + ".qkv", 3 * dim, dim, out.qkv) &&
              b.gemm1x1(name + ".proj", dim, dim, out.proj) &&
              b.vec(name + ".ls1", dim, out.ls1) &&
              load_rmsnorm(b, name + ".norm2", dim, out.norm2) &&
              b.gemm1x1(name + ".ffn_in", 2 * out.hidden, dim, out.ffn_in) &&
              b.dwconv(name + ".ffn_dw", 2 * out.hidden, 3, 1, out.ffn_dw) &&
              b.gemm1x1(name + ".ffn_out", dim, out.hidden, out.ffn_out) &&
              b.vec(name + ".ls2", dim, out.ls2);
    if (ok && out.has_film) ok = b.linear(name + ".film", 4 * dim, cond_dim, out.film);
    if (ok) {
        out.pos_hwc.resize(static_cast<std::size_t>(gh * gw * dim));
        for (int y = 0; y < gh; ++y)
            for (int x = 0; x < gw; ++x) {
                float* dst = out.pos_hwc.data() + static_cast<std::size_t>((y * gw + x) * dim);
                for (int c = 0; c < dim; ++c)
                    dst[c] = pos_h[static_cast<std::size_t>(c * gh + y)] + pos_w[static_cast<std::size_t>(c * gw + x)];
            }
    }
    return ok;
}

inline void add_cnx_work(ForwardWork& w, const ConvNeXtV2& blk) {
    w.dwconv(blk.dw);
    w.gemm1x1(blk.pw1);
    w.gemm1x1(blk.pw2);
}

inline void add_tr_work(ForwardWork& w, const HybridTransformer2d& blk) {
    w.gemm1x1(blk.qkv);
    const double n = static_cast<double>(w.h * w.w);
    w.total += 2.0 * n * n * static_cast<double>(blk.dim);  // Q·K^T + Attn·V
    w.gemm1x1(blk.proj);
    w.gemm1x1(blk.ffn_in);
    w.dwconv(blk.ffn_dw);
    w.gemm1x1(blk.ffn_out);
}

inline constexpr float kFastHqBeaconAmp = 0.045f;

// 結構 4 的 4 組零直流、兩兩正交 2×4 Walsh-Hadamard 微信標（攤平索引 i = c * 432 + y * 24 + x，共 1296 個值）
inline float fast_hq_beacon_at(int phase, int flat_idx) {
    static constexpr float kTiles[4][2][4] = {
        {{+1.0f, -1.0f, +1.0f, -1.0f}, {-1.0f, +1.0f, -1.0f, +1.0f}},
        {{+1.0f, -1.0f, +1.0f, -1.0f}, {+1.0f, -1.0f, +1.0f, -1.0f}},
        {{+1.0f, +1.0f, -1.0f, -1.0f}, {-1.0f, -1.0f, +1.0f, +1.0f}},
        {{+1.0f, -1.0f, -1.0f, +1.0f}, {-1.0f, +1.0f, +1.0f, -1.0f}},
    };
    const int c = flat_idx / 432;
    const int rem = flat_idx - c * 432;
    const int y = rem / 24;
    const int x = rem - y * 24;
    const float ch_sign = (c == 1) ? -1.0f : 1.0f;
    return ch_sign * kTiles[phase & 3][y & 1][x & 3];
}

inline int fast_hq_detect_phase(std::span<const float> values, std::span<const float> noise_var) {
    if (values.size() < 1920) return 0;
    const bool has_bv = (noise_var.size() >= 1920);
    double scores[4] = {0.0, 0.0, 0.0, 0.0};
    for (int i = 0; i < 1296; ++i) {
        const float y = std::isfinite(values[624 + i]) ? values[624 + i] : 0.0f;
        const float bv = (has_bv && std::isfinite(noise_var[624 + i])) ? std::clamp(noise_var[624 + i], 1e-4f, 100.0f) : 0.01f;
        const double yp = static_cast<double>(y) / (0.25 + static_cast<double>(bv));
        for (int p = 0; p < 4; ++p) scores[p] += yp * static_cast<double>(fast_hq_beacon_at(p, i));
    }
    int best = 0;
    for (int p = 1; p < 4; ++p) {
        if (scores[p] > scores[best]) best = p;
    }
    return best;
}

inline bool build_fast_hq(const std::map<std::string, RawTensorSlice>& slices, const FileHeader& header, FastHQModel& fm,
                          std::string& error) {
    fm.is_subspace = (header.structure == 4);
    if (header.extra == 0) {
        error = "結構 3／4 的權重檔必須明確記錄畫面大小";
        return false;
    }
    const int w = static_cast<int>(header.extra >> 16), h = static_cast<int>(header.extra & 0xFFFFu);
    if (w <= 0 || h <= 0 || w % 16 != 0 || h % 16 != 0 || w > kMaxImageWidth || h > kMaxImageHeight) {
        error = "權重檔記的畫面大小不是結構 3／4 支援的尺寸";
        return false;
    }
    fm.image_w = w;
    fm.image_h = h;
    fm.reals = static_cast<int>(header.latent);

    const std::string ep = fm.is_subspace ? "enc.base." : "enc.";
    const std::string dp = fm.is_subspace ? "dec.base." : "dec.";

    const std::string width_keys[5] = {ep + "stem.weight", ep + "d1.1.weight", ep + "d2.1.weight", ep + "d3.1.weight", ep + "d4.1.weight"};
    for (int i = 0; i < 5; ++i) {
        const auto it = slices.find(width_keys[i]);
        if (it == slices.end() || it->second.dims.size() != 4 || it->second.dims[0] == 0 || it->second.dims[0] > kMaxWidth) {
            error = std::string("權重檔缺少張量或形狀不符：") + width_keys[i];
            return false;
        }
        fm.widths[i] = static_cast<int>(it->second.dims[0]);
    }
    const int w0 = fm.widths[0], w1 = fm.widths[1], w2 = fm.widths[2], w3 = fm.widths[3], w4 = fm.widths[4];

    const auto find_ch = [&](const std::string& key) -> int {
        const auto it = slices.find(key);
        return (it != slices.end() && !it->second.dims.empty()) ? static_cast<int>(it->second.dims[0]) : 0;
    };
    fm.c6x8_ch = find_ch(ep + "to_6x8.3.weight");
    fm.c9_luma_ch = find_ch(ep + "head_9x12_luma.1.weight");
    fm.c9_chroma_ch = find_ch(ep + "head_9x12_chroma.3.weight");
    fm.f18_luma_ch = fm.is_subspace ? (find_ch("enc.subspace_head.weight") / 4) : find_ch(ep + "fine_innov_fuse.4.weight");
    fm.cond_dim = find_ch(dp + "cond_mlp.0.weight");

    if (fm.c6x8_ch > 0 && (w % 24 != 0 || h % 24 != 0)) {
        error = "含 6×8 全局錨點的結構 3／4 模型畫面寬高須為 24 的倍數";
        return false;
    }
    if (fm.is_subspace && (w != 192 || h != 144 || fm.c6x8_ch != 4 || fm.c9_luma_ch != 2 || fm.c9_chroma_ch != 2 || fm.f18_luma_ch != 3)) {
        error = "結構 4 四相位子空間模型僅支援 192×144（1920 實數）金字塔配置";
        return false;
    }
    if (fm.c9_luma_ch <= 0 || fm.c9_chroma_ch <= 0 || fm.f18_luma_ch <= 0 || fm.cond_dim <= 0 || fm.cond_dim > 512 ||
        fm.c6_vals() + fm.c9_luma_vals() + fm.c9_chroma_vals() + fm.f18_vals() != fm.reals) {
        error = "多尺度金字塔的通道總數與標頭實數個數不符";
        return false;
    }

    const int gh9 = fm.gh9(), gw9 = fm.gw9(), gh18 = fm.gh18(), gw18 = fm.gw18();
    SliceBuilder b{slices, error};
    bool ok = b.conv(ep + "stem", w0, 3, 3, 1, 1, fm.enc_stem) &&
              load_convnext_v2(b, ep + "s0.0", w0, 3, 5, 0, fm.enc_s0[0]) &&
              load_convnext_v2(b, ep + "s0.1", w0, 3, 5, 0, fm.enc_s0[1]) &&
              load_rmsnorm(b, ep + "d1.0", w0, fm.enc_d1_norm) &&
              b.conv(ep + "d1.1", w1, w0, 2, 2, 0, fm.enc_d1_conv);
    for (int i = 0; i < 3; ++i) ok = ok && load_convnext_v2(b, ep + "s1." + std::to_string(i), w1, 4, 7, 0, fm.enc_s1[i]);
    ok = ok && load_rmsnorm(b, ep + "d2.0", w1, fm.enc_d2_norm) && b.conv(ep + "d2.1", w2, w1, 2, 2, 0, fm.enc_d2_conv);
    for (int i = 0; i < 4; ++i) ok = ok && load_convnext_v2(b, ep + "s2." + std::to_string(i), w2, 4, 7, 0, fm.enc_s2[i]);

    ok = ok && load_rmsnorm(b, ep + "d3.0", w2, fm.enc_d3_norm) && b.conv(ep + "d3.1", w3, w2, 2, 2, 0, fm.enc_d3_conv) &&
         load_convnext_v2(b, ep + "s3.0", w3, 4, 7, 0, fm.enc_s3_cnx0) &&
         load_hybrid_tr(b, ep + "s3.1", w3, 6, gh18, gw18, 4, 0, fm.enc_s3_tr1) &&
         load_convnext_v2(b, ep + "s3.2", w3, 4, 7, 0, fm.enc_s3_cnx2) &&
         load_hybrid_tr(b, ep + "s3.3", w3, 6, gh18, gw18, 4, 0, fm.enc_s3_tr3) &&
         load_hybrid_tr(b, ep + "s3.4", w3, 6, gh18, gw18, 4, 0, fm.enc_s3_tr4);

    ok = ok && load_rmsnorm(b, ep + "d4.0", w3, fm.enc_d4_norm) && b.conv(ep + "d4.1", w4, w3, 2, 2, 0, fm.enc_d4_conv);
    for (int i = 0; i < 3; ++i) ok = ok && load_hybrid_tr(b, ep + "s4." + std::to_string(i), w4, 8, gh9, gw9, 4, 0, fm.enc_s4[i]);

    if (fm.c6x8_ch > 0) {
        ok = ok && load_rmsnorm(b, ep + "to_6x8.0", w4, fm.enc_to6_norm) &&
             b.conv(ep + "to_6x8.1", w4 / 2, w4, 3, 1, 1, fm.enc_to6_c1) &&
             b.gemm1x1(ep + "to_6x8.3", fm.c6x8_ch, w4 / 2, fm.enc_to6_c2) &&
             b.conv(ep + "pred_6x8_to_9x12.0", w4 / 2, fm.c6x8_ch, 3, 1, 1, fm.enc_pred6_c1) &&
             b.gemm1x1(ep + "pred_6x8_to_9x12.2", w4, w4 / 2, fm.enc_pred6_c2);
    }

    const int coarse9_tot = fm.c6x8_ch + fm.c9_luma_ch + fm.c9_chroma_ch;
    std::vector<float> log_gain;
    ok = ok && load_rmsnorm(b, ep + "head_9x12_luma.0", w4, fm.enc_h9y_norm) &&
         b.gemm1x1(ep + "head_9x12_luma.1", fm.c9_luma_ch, w4, fm.enc_h9y_conv) &&
         load_rmsnorm(b, ep + "head_9x12_chroma.0", w4 + 4, fm.enc_h9c_norm) &&
         b.gemm1x1(ep + "head_9x12_chroma.1", 128, w4 + 4, fm.enc_h9c_c1) &&
         b.gemm1x1(ep + "head_9x12_chroma.3", fm.c9_chroma_ch, 128, fm.enc_h9c_c2) &&
         b.conv(ep + "coarse_to_fine_up.0", w3, coarse9_tot, 3, 1, 1, fm.enc_c2f_c1) &&
         b.gemm1x1(ep + "coarse_to_fine_up.2", w3 * 4, w3, fm.enc_c2f_c2) &&
         load_rmsnorm(b, ep + "fine_innov_fuse.0", w3 * 2, fm.enc_fin_norm0) &&
         b.gemm1x1(ep + "fine_innov_fuse.1", w3, w3 * 2, fm.enc_fin_c1) &&
         load_convnext_v2(b, ep + "fine_innov_fuse.2", w3, 3, 5, 0, fm.enc_fin_cnx) &&
         load_rmsnorm(b, ep + "fine_innov_fuse.3", w3, fm.enc_fin_norm3) &&
         b.vec(ep + "scale_log_gain", 4, log_gain);
    if (fm.is_subspace) {
        ok = ok && load_convnext_v2(b, "enc.subspace_cnx", w3, 2, 5, 0, fm.enc_sub_cnx) &&
             load_rmsnorm(b, "enc.subspace_norm", w3, fm.enc_sub_norm) &&
             b.gemm1x1("enc.subspace_head", 4 * fm.f18_luma_ch, w3, fm.enc_sub_head);
        for (int p = 0; p < 4; ++p) {
            const std::string sp = "motion.sketch_convs." + std::to_string(p);
            ok = ok && b.conv(sp + ".0", 24, fm.f18_luma_ch, 3, 1, 1, fm.motion_sketch_c0[p]) &&
                 b.gemm1x1(sp + ".2", 8, 24, fm.motion_sketch_c2[p]);
        }
        const int est_in_ch = coarse9_tot * 3 + 8 + 4;  // 36
        ok = ok && b.conv("motion.est.0", 64, est_in_ch, 3, 1, 1, fm.motion_est0) &&
             b.conv("motion.est.2", 64, 64, 3, 1, 1, fm.motion_est2) &&
             b.conv("motion.est.4", 64, 64, 3, 1, 1, fm.motion_est4) &&
             b.conv("motion.est.6", 1, 64, 1, 1, 0, fm.motion_est6) &&
             b.linear("motion.rule.0", 32, 4, fm.motion_rule0) &&
             b.linear("motion.rule.2", 32, 32, fm.motion_rule2) &&
             b.linear("motion.rule.4", 1, 32, fm.motion_rule4);

        // 預先建立 coarse[624] → CHW [8, 18, 24] 的對齊索引表（與 build_coarse_to_18x24_gather 一致）
        int ch_off = 0, base = 0;
        for (int c = 0; c < fm.c6x8_ch; ++c)
            for (int y = 0; y < 18; ++y)
                for (int x = 0; x < 24; ++x)
                    fm.coarse_to_18_gather[static_cast<std::size_t>((ch_off + c) * 432 + y * 24 + x)] = base + c * 48 + (y / 3) * 8 + (x / 3);
        ch_off += fm.c6x8_ch;
        base += fm.c6_vals();
        for (int c = 0; c < fm.c9_luma_ch; ++c)
            for (int y = 0; y < 18; ++y)
                for (int x = 0; x < 24; ++x)
                    fm.coarse_to_18_gather[static_cast<std::size_t>((ch_off + c) * 432 + y * 24 + x)] = base + c * 108 + (y / 2) * 12 + (x / 2);
        ch_off += fm.c9_luma_ch;
        base += fm.c9_luma_vals();
        for (int c = 0; c < fm.c9_chroma_ch; ++c)
            for (int y = 0; y < 18; ++y)
                for (int x = 0; x < 24; ++x)
                    fm.coarse_to_18_gather[static_cast<std::size_t>((ch_off + c) * 432 + y * 24 + x)] = base + c * 108 + (y / 2) * 12 + (x / 2);
    } else {
        ok = ok && b.gemm1x1(ep + "fine_innov_fuse.4", fm.f18_luma_ch, w3, fm.enc_fin_c4);
    }
    if (ok) {
        for (int i = 0; i < 4; ++i) fm.enc_scale_gains[static_cast<std::size_t>(i)] = std::exp(std::clamp(log_gain[static_cast<std::size_t>(i)], -1.5f, 1.5f));
    }

    // Decoder
    const int cd = fm.cond_dim;
    ok = ok && b.linear(dp + "cond_mlp.0", cd, 6, fm.dec_cond0) &&
         b.linear(dp + "cond_mlp.2", cd, cd, fm.dec_cond2) &&
         b.linear(dp + "cond_mlp.4", cd, cd, fm.dec_cond4) &&
         b.conv(dp + "inp_9x12", w4, 3 * coarse9_tot, 3, 1, 1, fm.dec_inp9);
    for (int i = 0; i < 4; ++i) ok = ok && load_hybrid_tr(b, dp + "s4." + std::to_string(i), w4, 8, gh9, gw9, 4, cd, fm.dec_s4[i]);
    ok = ok && load_rmsnorm(b, dp + "up4to3.0", w4, fm.dec_up43_norm) &&
         b.gemm1x1(dp + "up4to3.1", w3 * 4, w4, fm.dec_up43_conv);
    if (fm.is_subspace) {
        ok = ok && b.gemm1x1("dec.subspace_fuse_18x24", w3, w3 + 4 * (3 * fm.f18_luma_ch) + 4, fm.dec_fuse18) &&
             load_convnext_v2(b, "dec.subspace_post_cnx", w3, 3, 5, cd, fm.dec_sub_post_cnx);
    } else {
        ok = ok && b.gemm1x1(dp + "fuse_18x24", w3, w3 + 3 * fm.f18_luma_ch, fm.dec_fuse18);
    }
    ok = ok && load_hybrid_tr(b, dp + "s3.0", w3, 6, gh18, gw18, 4, cd, fm.dec_s3_tr0) &&
         load_convnext_v2(b, dp + "s3.1", w3, 4, 7, cd, fm.dec_s3_cnx1) &&
         load_hybrid_tr(b, dp + "s3.2", w3, 6, gh18, gw18, 4, cd, fm.dec_s3_tr2) &&
         load_convnext_v2(b, dp + "s3.3", w3, 4, 7, cd, fm.dec_s3_cnx3) &&
         load_hybrid_tr(b, dp + "s3.4", w3, 6, gh18, gw18, 4, cd, fm.dec_s3_tr4) &&
         load_rmsnorm(b, dp + "up3to2.0", w3, fm.dec_up32_norm) &&
         b.conv(dp + "up3to2.1", w2 * 4, w3, 3, 1, 1, fm.dec_up32_conv);
    for (int i = 0; i < 4; ++i) ok = ok && load_convnext_v2(b, dp + "s2." + std::to_string(i), w2, 4, 7, cd, fm.dec_s2[i]);
    ok = ok && load_rmsnorm(b, dp + "up2to1.0", w2, fm.dec_up21_norm) &&
         b.conv(dp + "up2to1.1", w1 * 4, w2, 3, 1, 1, fm.dec_up21_conv);
    for (int i = 0; i < 3; ++i) ok = ok && load_convnext_v2(b, dp + "s1." + std::to_string(i), w1, 4, 7, cd, fm.dec_s1[i]);
    ok = ok && load_rmsnorm(b, dp + "up1to0.0", w1, fm.dec_up10_norm) &&
         b.conv(dp + "up1to0.1", w0 * 4, w1, 3, 1, 1, fm.dec_up10_conv) &&
         load_convnext_v2(b, dp + "s0.0", w0, 3, 5, cd, fm.dec_s0[0]) &&
         load_convnext_v2(b, dp + "s0.1", w0, 3, 5, cd, fm.dec_s0[1]) &&
         load_rmsnorm(b, dp + "norm_out", w0, fm.dec_norm_out) &&
         b.conv(dp + "head_y", 1, w0, 3, 1, 1, fm.dec_head_y) &&
         b.dwconv(dp + "head_cbcr.0", w0, 3, 1, fm.dec_cbcr_dw) &&
         b.gemm1x1(dp + "head_cbcr.1", 32, w0, fm.dec_cbcr_pw1) &&
         b.gemm1x1(dp + "head_cbcr.3", 2, 32, fm.dec_cbcr_pw2) &&
         b.linear(dp + "achrom_gate_mlp.0", 16, 3, fm.dec_achrom0) &&
         b.linear(dp + "achrom_gate_mlp.2", 1, 16, fm.dec_achrom2);

    if (!ok) return false;
    if (b.used != slices.size()) {
        error = "權重檔裡有這個模型用不到的張量";
        return false;
    }

    // 計算編碼與解碼的乘加次數並檢查上限
    ForwardWork ew{fm.image_h, fm.image_w};
    ew.conv(fm.enc_stem);
    add_cnx_work(ew, fm.enc_s0[0]);
    add_cnx_work(ew, fm.enc_s0[1]);
    ew.conv(fm.enc_d1_conv);
    for (const auto& blk : fm.enc_s1) add_cnx_work(ew, blk);
    ew.conv(fm.enc_d2_conv);
    for (const auto& blk : fm.enc_s2) add_cnx_work(ew, blk);
    ew.conv(fm.enc_d3_conv);
    add_cnx_work(ew, fm.enc_s3_cnx0);
    add_tr_work(ew, fm.enc_s3_tr1);
    add_cnx_work(ew, fm.enc_s3_cnx2);
    add_tr_work(ew, fm.enc_s3_tr3);
    add_tr_work(ew, fm.enc_s3_tr4);
    ew.conv(fm.enc_d4_conv);
    for (const auto& blk : fm.enc_s4) add_tr_work(ew, blk);
    if (fm.c6x8_ch > 0) {
        ForwardWork w6{fm.gh6(), fm.gw6()};
        w6.conv(fm.enc_to6_c1);
        w6.gemm1x1(fm.enc_to6_c2);
        ew.total += w6.total;
        ew.conv(fm.enc_pred6_c1);
        ew.gemm1x1(fm.enc_pred6_c2);
    }
    ew.gemm1x1(fm.enc_h9y_conv);
    ew.gemm1x1(fm.enc_h9c_c1);
    ew.gemm1x1(fm.enc_h9c_c2);
    ew.conv(fm.enc_c2f_c1);
    ew.gemm1x1(fm.enc_c2f_c2);
    ew.shuffle2();
    ew.gemm1x1(fm.enc_fin_c1);
    add_cnx_work(ew, fm.enc_fin_cnx);
    if (fm.is_subspace) {
        add_cnx_work(ew, fm.enc_sub_cnx);
        ew.gemm1x1(fm.enc_sub_head);
    } else {
        ew.gemm1x1(fm.enc_fin_c4);
    }
    fm.enc_work = ew.total;

    ForwardWork dw{gh9, gw9};
    dw.conv(fm.dec_inp9);
    for (const auto& blk : fm.dec_s4) add_tr_work(dw, blk);
    dw.gemm1x1(fm.dec_up43_conv);
    dw.shuffle2();
    dw.gemm1x1(fm.dec_fuse18);
    if (fm.is_subspace) add_cnx_work(dw, fm.dec_sub_post_cnx);
    add_tr_work(dw, fm.dec_s3_tr0);
    add_cnx_work(dw, fm.dec_s3_cnx1);
    add_tr_work(dw, fm.dec_s3_tr2);
    add_cnx_work(dw, fm.dec_s3_cnx3);
    add_tr_work(dw, fm.dec_s3_tr4);
    dw.conv(fm.dec_up32_conv);
    dw.shuffle2();
    for (const auto& blk : fm.dec_s2) add_cnx_work(dw, blk);
    dw.conv(fm.dec_up21_conv);
    dw.shuffle2();
    for (const auto& blk : fm.dec_s1) add_cnx_work(dw, blk);
    dw.conv(fm.dec_up10_conv);
    dw.shuffle2();
    add_cnx_work(dw, fm.dec_s0[0]);
    add_cnx_work(dw, fm.dec_s0[1]);
    dw.conv(fm.dec_head_y);
    dw.dwconv(fm.dec_cbcr_dw);
    dw.gemm1x1(fm.dec_cbcr_pw1);
    dw.gemm1x1(fm.dec_cbcr_pw2);
    fm.dec_work = dw.total;

    if (std::max(fm.enc_work, fm.dec_work) > kMaxForwardWork) {
        error = "權重檔的模型太大：一張畫面的運算量超過這個版本的上限";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- 前向推論（Encode / Decode）

inline void fast_hq_encode(const FastHQModel& fm, std::span<const std::uint8_t> rgb, std::span<float> values, int phase = 0) {
    thread_local FastHQScratch sc;
    const int H = fm.image_h, W = fm.image_w;
    const int gh6 = fm.gh6(), gw6 = fm.gw6(), gh9 = fm.gh9(), gw9 = fm.gw9(), gh18 = fm.gh18(), gw18 = fm.gw18();

    sc.m0.shape(H, W, 3, Map::Init::overwrite);
    for (std::size_t i = 0; i < rgb.size(); ++i) sc.m0.v[i] = static_cast<float>(rgb[i]) * (1.0f / 255.0f);

    // 預先從輸入 sRGB 計算 16×16 區塊的 CbCr 平均值、峰值與無彩色飽和度遮罩（對應 fast_hq_model.py:394-431）
    std::vector<float> cbcr_stats(static_cast<std::size_t>(gh9 * gw9 * 4), 0.0f);  // [avg_cb, avg_cr, peak_cb, peak_cr]
    std::vector<float> tx_chr_gate(static_cast<std::size_t>(gh9 * gw9), 0.0f);
    for (int by = 0; by < gh9; ++by) {
        for (int bx = 0; bx < gw9; ++bx) {
            float sum_cb = 0.0f, sum_cr = 0.0f;
            float max_cb = -1e9f, min_cb = 1e9f, max_cr = -1e9f, min_cr = 1e9f, max_sat = 0.0f;
            for (int dy = 0; dy < 16; ++dy) {
                const float* row = sc.m0.at(by * 16 + dy, bx * 16);
                for (int dx = 0; dx < 16; ++dx) {
                    const float r = row[3 * dx], g = row[3 * dx + 1], b = row[3 * dx + 2];
                    const float y = 0.299f * r + 0.587f * g + 0.114f * b;
                    const float cb = (b - y) * (1.0f / 1.772f);
                    const float cr = (r - y) * (1.0f / 1.402f);
                    sum_cb += cb;
                    sum_cr += cr;
                    max_cb = std::max(max_cb, cb);
                    min_cb = std::min(min_cb, cb);
                    max_cr = std::max(max_cr, cr);
                    min_cr = std::min(min_cr, cr);
                    max_sat = std::max(max_sat, std::max(std::fabs(cb), std::fabs(cr)));
                }
            }
            const std::size_t cell = static_cast<std::size_t>(by * gw9 + bx);
            cbcr_stats[cell * 4 + 0] = sum_cb * (1.0f / 256.0f);
            cbcr_stats[cell * 4 + 1] = sum_cr * (1.0f / 256.0f);
            cbcr_stats[cell * 4 + 2] = max_cb + min_cb;
            cbcr_stats[cell * 4 + 3] = max_cr + min_cr;
            tx_chr_gate[cell] = std::clamp((max_sat - 0.004f) * (1.0f / 0.010f), 0.0f, 1.0f);
        }
    }

    // Stage 0..4
    conv2d(fm.enc_stem, sc.m0, sc.m1);
    run_convnext_v2(fm.enc_s0[0], sc.m1, nullptr, sc);
    run_convnext_v2(fm.enc_s0[1], sc.m1, nullptr, sc);

    rmsnorm_film_2d(fm.enc_d1_norm, sc.m1, sc.m0);
    conv2d(fm.enc_d1_conv, sc.m0, sc.m1);
    for (const auto& blk : fm.enc_s1) run_convnext_v2(blk, sc.m1, nullptr, sc);

    rmsnorm_film_2d(fm.enc_d2_norm, sc.m1, sc.m0);
    conv2d(fm.enc_d2_conv, sc.m0, sc.m1);
    for (const auto& blk : fm.enc_s2) run_convnext_v2(blk, sc.m1, nullptr, sc);

    rmsnorm_film_2d(fm.enc_d3_norm, sc.m1, sc.m0);
    conv2d(fm.enc_d3_conv, sc.m0, sc.m3);  // f3 保存在 sc.m3 (18×24×w3)
    run_convnext_v2(fm.enc_s3_cnx0, sc.m3, nullptr, sc);
    run_hybrid_transformer(fm.enc_s3_tr1, sc.m3, nullptr, sc);
    run_convnext_v2(fm.enc_s3_cnx2, sc.m3, nullptr, sc);
    run_hybrid_transformer(fm.enc_s3_tr3, sc.m3, nullptr, sc);
    run_hybrid_transformer(fm.enc_s3_tr4, sc.m3, nullptr, sc);

    rmsnorm_film_2d(fm.enc_d4_norm, sc.m3, sc.m0);
    conv2d(fm.enc_d4_conv, sc.m0, sc.m4);  // f4 保存在 sc.m4 (9×12×w4)
    for (const auto& blk : fm.enc_s4) run_hybrid_transformer(blk, sc.m4, nullptr, sc);

    std::size_t out_pos = 0;
    const auto append_chw = [&](const Map& m, float scale) {
        for (int c = 0; c < m.c; ++c)
            for (int y = 0; y < m.h; ++y)
                for (int x = 0; x < m.w; ++x) values[out_pos++] = m.at(y, x)[c] * scale;
    };

    const int coarse9_tot = fm.c6x8_ch + fm.c9_luma_ch + fm.c9_chroma_ch;
    Map coarse9;
    coarse9.shape(gh9, gw9, coarse9_tot, Map::Init::overwrite);
    int c9_off = 0;

    Map f4_res;
    if (fm.c6x8_ch > 0) {
        bilinear_resize_hwc(sc.m4, gh6, gw6, sc.m0);
        rmsnorm_film_2d(fm.enc_to6_norm, sc.m0, sc.m0);
        conv2d(fm.enc_to6_c1, sc.m0, sc.m1);
        gelu_inplace(sc.m1.v);
        gemm1x1_fp16(fm.enc_to6_c2, sc.m1, sc.m0);  // z_6x8 (unscaled by gain yet; multiply gain[0])
        for (float& v : sc.m0.v) v *= fm.enc_scale_gains[0];
        append_chw(sc.m0, 1.0f);

        bilinear_resize_hwc(sc.m0, gh9, gw9, sc.m1);  // z_6x8_up (9×12×c6x8_ch)
        for (int p = 0; p < gh9 * gw9; ++p)
            std::memcpy(coarse9.v.data() + static_cast<std::size_t>(p * coarse9_tot),
                        sc.m1.v.data() + static_cast<std::size_t>(p * fm.c6x8_ch),
                        static_cast<std::size_t>(fm.c6x8_ch) * sizeof(float));
        c9_off += fm.c6x8_ch;

        conv2d(fm.enc_pred6_c1, sc.m1, sc.m2);
        gelu_inplace(sc.m2.v);
        gemm1x1_fp16(fm.enc_pred6_c2, sc.m2, f4_res);
        for (std::size_t i = 0; i < f4_res.v.size(); ++i) f4_res.v[i] = sc.m4.v[i] - f4_res.v[i];
    } else {
        f4_res = sc.m4;
    }

    // z_9x12_luma
    rmsnorm_film_2d(fm.enc_h9y_norm, f4_res, sc.m0);
    gemm1x1_fp16(fm.enc_h9y_conv, sc.m0, sc.m1);
    for (float& v : sc.m1.v) v *= fm.enc_scale_gains[1];
    append_chw(sc.m1, 1.0f);
    for (int p = 0; p < gh9 * gw9; ++p)
        std::memcpy(coarse9.v.data() + static_cast<std::size_t>(p * coarse9_tot + c9_off),
                    sc.m1.v.data() + static_cast<std::size_t>(p * fm.c9_luma_ch),
                    static_cast<std::size_t>(fm.c9_luma_ch) * sizeof(float));
    c9_off += fm.c9_luma_ch;

    // z_9x12_chroma：拼接 [f4 (w4), cbcr_avg16 (2), cbcr_peak16 (2)]
    const int w4 = fm.widths[4];
    sc.m0.shape(gh9, gw9, w4 + 4, Map::Init::overwrite);
    for (int p = 0; p < gh9 * gw9; ++p) {
        float* dst = sc.m0.v.data() + static_cast<std::size_t>(p * (w4 + 4));
        std::memcpy(dst, sc.m4.v.data() + static_cast<std::size_t>(p * w4), static_cast<std::size_t>(w4) * sizeof(float));
        std::memcpy(dst + w4, cbcr_stats.data() + static_cast<std::size_t>(p * 4), 4 * sizeof(float));
    }
    rmsnorm_film_2d(fm.enc_h9c_norm, sc.m0, sc.m0);
    gemm1x1_fp16(fm.enc_h9c_c1, sc.m0, sc.m1);
    gelu_inplace(sc.m1.v);
    gemm1x1_fp16(fm.enc_h9c_c2, sc.m1, sc.m2);
    for (int p = 0; p < gh9 * gw9; ++p) {
        const float g = fm.enc_scale_gains[2] * tx_chr_gate[static_cast<std::size_t>(p)];
        float* row = sc.m2.v.data() + static_cast<std::size_t>(p * fm.c9_chroma_ch);
        for (int c = 0; c < fm.c9_chroma_ch; ++c) row[c] *= g;
        std::memcpy(coarse9.v.data() + static_cast<std::size_t>(p * coarse9_tot + c9_off),
                    row, static_cast<std::size_t>(fm.c9_chroma_ch) * sizeof(float));
    }
    append_chw(sc.m2, 1.0f);

    // Predictive Coarse→Fine Innovation Predictor (18×24)
    conv2d(fm.enc_c2f_c1, coarse9, sc.m0);
    gelu_inplace(sc.m0.v);
    gemm1x1_fp16(fm.enc_c2f_c2, sc.m0, sc.m1);
    pixel_shuffle2(sc.m1, sc.m2);  // pred_f3 (18×24×w3)

    const int w3 = fm.widths[3];
    sc.m0.shape(gh18, gw18, 2 * w3, Map::Init::overwrite);
    for (int p = 0; p < gh18 * gw18; ++p) {
        const float* f3p = sc.m3.v.data() + static_cast<std::size_t>(p * w3);
        const float* prp = sc.m2.v.data() + static_cast<std::size_t>(p * w3);
        float* dst = sc.m0.v.data() + static_cast<std::size_t>(p * 2 * w3);
        for (int c = 0; c < w3; ++c) {
            dst[c] = f3p[c] - prp[c];
            dst[w3 + c] = prp[c];
        }
    }
    rmsnorm_film_2d(fm.enc_fin_norm0, sc.m0, sc.m0);
    gemm1x1_fp16(fm.enc_fin_c1, sc.m0, sc.m1);
    run_convnext_v2(fm.enc_fin_cnx, sc.m1, nullptr, sc);
    rmsnorm_film_2d(fm.enc_fin_norm3, sc.m1, sc.m1);

    if (fm.is_subspace) {
        run_convnext_v2(fm.enc_sub_cnx, sc.m1, nullptr, sc);
        rmsnorm_film_2d(fm.enc_sub_norm, sc.m1, sc.m1);
        gemm1x1_fp16(fm.enc_sub_head, sc.m1, sc.m0);  // 18×24×(4*f18_luma_ch = 12)

        const int p_sel = phase & 3;
        float* fine = values.data() + out_pos;  // out_pos == 624, length == 1296
        out_pos += 1296;

        // 1. 對全部 4 個相位執行 4 維微導頻正交消除，並透過 Walsh-Hadamard 4 向量 Gram-Schmidt 正交化（6 次內積），
        //    保證 d ⊥ a1 ⊥ a2 ⊥ a3，使四個相位的細尺度能量 ||u_p||^2 與整幀功率 E[z_p^2] === 0.5000000 恆等一致，
        //    同時粗尺度 [0..623] 跨 4 相位逐位元 100% 相同、四相位創新量總和嚴格為零！
        std::array<std::array<double, 1296>, 4> u_b_orth{};
        for (int p = 0; p < 4; ++p) {
            for (int c = 0; c < fm.f18_luma_ch; ++c) {
                const int ch = p * fm.f18_luma_ch + c;
                for (int y = 0; y < gh18; ++y)
                    for (int x = 0; x < gw18; ++x)
                        u_b_orth[static_cast<std::size_t>(p)][static_cast<std::size_t>(c * 432 + y * 24 + x)] =
                            static_cast<double>(sc.m0.at(y, x)[ch] * fm.enc_scale_gains[3]);
            }
            double proj[4] = {0.0, 0.0, 0.0, 0.0};
            for (int i = 0; i < 1296; ++i) {
                const double fv = u_b_orth[static_cast<std::size_t>(p)][static_cast<std::size_t>(i)];
                for (int q = 0; q < 4; ++q) proj[q] += fv * static_cast<double>(fast_hq_beacon_at(q, i));
            }
            for (int q = 0; q < 4; ++q) proj[q] *= (1.0 / 1296.0);
            for (int i = 0; i < 1296; ++i) {
                double sub = 0.0;
                for (int q = 0; q < 4; ++q) sub += proj[q] * static_cast<double>(fast_hq_beacon_at(q, i));
                u_b_orth[static_cast<std::size_t>(p)][static_cast<std::size_t>(i)] -= sub;
            }
        }

        std::array<double, 1296> d_vec{}, a1{}, a2{}, a3{};
        double nd = 1e-6;
        for (std::size_t i = 0; i < 1296; ++i) {
            const double u0 = u_b_orth[0][i], u1 = u_b_orth[1][i], u2 = u_b_orth[2][i], u3 = u_b_orth[3][i];
            d_vec[i] = 0.25 * (u0 + u1 + u2 + u3);
            a1[i] = 0.25 * (u0 + u1 - u2 - u3);
            a2[i] = 0.25 * (u0 - u1 + u2 - u3);
            a3[i] = 0.25 * (u0 - u1 - u2 + u3);
            nd += d_vec[i] * d_vec[i];
        }
        double dot_a1_d = 0.0;
        for (std::size_t i = 0; i < 1296; ++i) dot_a1_d += a1[i] * d_vec[i];
        const double c_a1_d = dot_a1_d / nd;
        double n1 = 1e-6;
        for (std::size_t i = 0; i < 1296; ++i) {
            a1[i] -= c_a1_d * d_vec[i];
            n1 += a1[i] * a1[i];
        }
        double dot_a2_d = 0.0, dot_a2_1 = 0.0;
        for (std::size_t i = 0; i < 1296; ++i) {
            dot_a2_d += a2[i] * d_vec[i];
            dot_a2_1 += a2[i] * a1[i];
        }
        const double c_a2_d = dot_a2_d / nd, c_a2_1 = dot_a2_1 / n1;
        double n2 = 1e-6;
        for (std::size_t i = 0; i < 1296; ++i) {
            a2[i] -= c_a2_d * d_vec[i] + c_a2_1 * a1[i];
            n2 += a2[i] * a2[i];
        }
        double dot_a3_d = 0.0, dot_a3_1 = 0.0, dot_a3_2 = 0.0;
        for (std::size_t i = 0; i < 1296; ++i) {
            dot_a3_d += a3[i] * d_vec[i];
            dot_a3_1 += a3[i] * a1[i];
            dot_a3_2 += a3[i] * a2[i];
        }
        const double c_a3_d = dot_a3_d / nd, c_a3_1 = dot_a3_1 / n1, c_a3_2 = dot_a3_2 / n2;
        double f_pow_acc = 0.0;
        std::array<float, 1296> fine_sel{};
        const double s1 = (p_sel == 0 || p_sel == 1) ? 1.0 : -1.0;
        const double s2 = (p_sel == 0 || p_sel == 2) ? 1.0 : -1.0;
        const double s3 = (p_sel == 0 || p_sel == 3) ? 1.0 : -1.0;
        for (std::size_t i = 0; i < 1296; ++i) {
            a3[i] -= c_a3_d * d_vec[i] + c_a3_1 * a1[i] + c_a3_2 * a2[i];
            f_pow_acc += d_vec[i] * d_vec[i] + a1[i] * a1[i] + a2[i] * a2[i] + a3[i] * a3[i];
            fine_sel[i] = static_cast<float>(d_vec[i] + s1 * a1[i] + s2 * a2[i] + s3 * a3[i]);
        }

        double c_pow = 0.0;
        for (std::size_t i = 0; i < 624; ++i) c_pow += static_cast<double>(values[i]) * static_cast<double>(values[i]);
        c_pow /= 624.0;
        const double f_pow = f_pow_acc / 1296.0;
        const double p_tot = (624.0 * c_pow + 1296.0 * f_pow) * (1.0 / 1920.0);

        constexpr double kBeaconPow = static_cast<double>(kFastHqBeaconAmp) * static_cast<double>(kFastHqBeaconAmp);
        constexpr double kMaxCPow = (960.0 - 1296.0 * (kBeaconPow + 1e-3)) / 624.0;
        const float c_scale = static_cast<float>(1.0 / std::sqrt(2.0 * p_tot + 1e-9));
        double c_act_pow = 0.0;
        for (std::size_t i = 0; i < 624; ++i) {
            values[i] *= c_scale;
            c_act_pow += static_cast<double>(values[i]) * static_cast<double>(values[i]);
        }
        c_act_pow /= 624.0;
        const float c_clamp = static_cast<float>(std::sqrt(std::min(1.0, kMaxCPow / std::max(1e-9, c_act_pow))));
        double c_final_pow = 0.0;
        for (std::size_t i = 0; i < 624; ++i) {
            values[i] *= c_clamp;
            c_final_pow += static_cast<double>(values[i]) * static_cast<double>(values[i]);
        }
        c_final_pow /= 624.0;

        const double target_f_pow = std::max(1e-4, (960.0 - 624.0 * c_final_pow) * (1.0 / 1296.0) - kBeaconPow);
        const float f_scale = static_cast<float>(std::sqrt(target_f_pow / (f_pow + 1e-9)));
        for (int i = 0; i < 1296; ++i) {
            fine[i] = fine_sel[static_cast<std::size_t>(i)] * f_scale + kFastHqBeaconAmp * fast_hq_beacon_at(p_sel, i);
        }
        return;
    } else {
        gemm1x1_fp16(fm.enc_fin_c4, sc.m1, sc.m0);
        append_chw(sc.m0, fm.enc_scale_gains[3]);
    }

    // 整幀功率正規化：E[z^2] = 0.5（對應 normalize_flat_latent）
    double power = 0.0;
    for (float v : values) power += static_cast<double>(v) * static_cast<double>(v);
    power /= static_cast<double>(values.size());
    const float norm_scale = static_cast<float>(1.0 / std::sqrt(2.0 * power + 1e-9));
    for (float& v : values) v *= norm_scale;
}

// 結構 4 四相位正交子空間漸進解碼（支援 K = 1..4 幀，含 18×24 跨相位動態閘門與 1/K_active 空間尺度不變融合）
inline void fast_hq_decode_subspace(const FastHQModel& fm, const FastHQSubspaceFrame& current,
                                    std::span<const FastHQSubspaceFrame> earlier, std::span<std::uint8_t> rgb,
                                    float* out_snr_db = nullptr) {
    thread_local FastHQScratch sc;
    constexpr std::size_t kTotal = 1920;
    constexpr std::size_t kCoarse = 624;
    constexpr std::size_t kFine = 1296;
    constexpr int kMaxK = 4;

    struct CleanFrame {
        std::array<float, kTotal> y{};
        std::array<float, kTotal> bv{};
        int phase = 0;
    };
    std::array<CleanFrame, kMaxK> frames;
    int k_tot = 0;

    const auto ingest = [&](const FastHQSubspaceFrame& src) {
        if (src.values.size() != kTotal || k_tot >= kMaxK) return;
        CleanFrame& dst = frames[static_cast<std::size_t>(k_tot)];
        const bool has_bv = (src.noise_var.size() == kTotal);
        const float default_bv = std::pow(10.0f, -kFastHqMaxSnrDb * 0.1f);
        for (std::size_t i = 0; i < kTotal; ++i) {
            const float yi = src.values[i];
            dst.y[i] = std::isfinite(yi) ? yi : 0.0f;
            const float bvi = (has_bv && std::isfinite(src.noise_var[i]) && src.noise_var[i] > 0.0f) ? src.noise_var[i] : default_bv;
            dst.bv[i] = std::clamp(bvi, 1e-5f, 1e4f);
        }
        dst.phase = (src.phase >= 0) ? (src.phase & 3) : fast_hq_detect_phase(dst.y, dst.bv);
        ++k_tot;
    };
    ingest(current);
    for (const auto& e : earlier) {
        if (k_tot >= kMaxK) break;
        if (e.values.size() == kTotal) ingest(e);
    }

    const float beacon_scale = kFastHqBeaconAmp;
    std::array<std::array<float, kFine>, kMaxK> y18_clean{};
    for (int k = 0; k < k_tot; ++k) {
        const int pk = frames[static_cast<std::size_t>(k)].phase;
        for (int i = 0; i < static_cast<int>(kFine); ++i) {
            y18_clean[static_cast<std::size_t>(k)][static_cast<std::size_t>(i)] =
                frames[static_cast<std::size_t>(k)].y[kCoarse + static_cast<std::size_t>(i)] -
                beacon_scale * fast_hq_beacon_at(pk, i);
        }
    }

    std::array<float, kCoarse> coarse_y{};
    std::array<float, kCoarse> coarse_bv{};
    std::array<std::array<float, 432>, kMaxK - 1> gates_18{};

    if (k_tot <= 1) {
        std::copy_n(frames[0].y.begin(), kCoarse, coarse_y.begin());
        std::copy_n(frames[0].bv.begin(), kCoarse, coarse_bv.begin());
    } else {
        // 1. 計算各幀的相位專屬 18×24 規範邊緣草圖（sketch_convs[phase]：3 → 24 → 8）
        std::array<Map, kMaxK> sk_maps;
        Map sk_in, sk_mid;
        for (int k = 0; k < k_tot; ++k) {
            sk_in.shape(18, 24, 3, Map::Init::overwrite);
            for (int p = 0; p < 432; ++p) {
                float* row = sk_in.v.data() + static_cast<std::size_t>(p * 3);
                for (int c = 0; c < 3; ++c) {
                    const std::size_t idx = static_cast<std::size_t>(c * 432 + p);
                    const float w_mmse = std::clamp(1.0f / (1.0f + frames[static_cast<std::size_t>(k)].bv[kCoarse + idx]), 0.0f, 1.0f);
                    row[c] = y18_clean[static_cast<std::size_t>(k)][idx] * w_mmse;
                }
            }
            const int pk = frames[static_cast<std::size_t>(k)].phase;
            conv2d(fm.motion_sketch_c0[pk], sk_in, sk_mid);
            gelu_inplace(sk_mid.v);
            gemm1x1_fp16(fm.motion_sketch_c2[pk], sk_mid, sk_maps[static_cast<std::size_t>(k)]);
        }

        // 2. 逐對評估 18×24 跨相位動態一致性閘門（CrossPhaseMotionGate）
        Map est_in, est_a, est_b;
        std::array<std::array<float, 108>, kMaxK - 1> g_9x12{};
        std::array<std::array<float, 48>, kMaxK - 1> g_6x8{};

        for (int k = 1; k < k_tot; ++k) {
            est_in.shape(18, 24, 36, Map::Init::overwrite);
            std::array<float, 432> chi2_mean{};
            std::array<float, 432> lv0_c_arr{};
            std::array<float, 432> lvk_c_arr{};

            for (int p = 0; p < 432; ++p) {
                float* dst = est_in.v.data() + static_cast<std::size_t>(p * 36);
                float sum_vc0 = 0.0f, sum_vck = 0.0f, sum_chi2 = 0.0f;
                for (int c = 0; c < 8; ++c) {
                    const std::size_t g_idx = static_cast<std::size_t>(fm.coarse_to_18_gather[static_cast<std::size_t>(c * 432 + p)]);
                    const float yc0 = frames[0].y[g_idx];
                    const float vc0 = frames[0].bv[g_idx];
                    const float yck = frames[static_cast<std::size_t>(k)].y[g_idx];
                    const float vck = frames[static_cast<std::size_t>(k)].bv[g_idx];
                    const float pair_v = std::max(1e-5f, vc0 + vck + 0.003f);
                    const float diff = yc0 - yck;
                    const float chi2_raw = (diff * diff) / pair_v;
                    dst[c] = yc0 / std::sqrt(1.0f + vc0);
                    dst[8 + c] = diff / std::sqrt(1.0f + pair_v);
                    dst[16 + c] = (std::min(25.0f, chi2_raw) - 1.0f) * 0.25f;
                    sum_vc0 += vc0;
                    sum_vck += vck;
                    sum_chi2 += chi2_raw;
                }
                const float* sk0 = sk_maps[0].v.data() + static_cast<std::size_t>(p * 8);
                const float* skk = sk_maps[static_cast<std::size_t>(k)].v.data() + static_cast<std::size_t>(p * 8);
                for (int c = 0; c < 8; ++c) dst[24 + c] = std::fabs(sk0[c] - skk[c]);

                float sum_vf0 = 0.0f, sum_vfk = 0.0f;
                for (int c = 0; c < 3; ++c) {
                    const std::size_t f_idx = kCoarse + static_cast<std::size_t>(c * 432 + p);
                    sum_vf0 += frames[0].bv[f_idx];
                    sum_vfk += frames[static_cast<std::size_t>(k)].bv[f_idx];
                }
                const float lv0_c = std::clamp(std::log10(sum_vc0 * (1.0f / 8.0f)), -4.0f, 3.0f) * 0.25f;
                const float lvk_c = std::clamp(std::log10(sum_vck * (1.0f / 8.0f)), -4.0f, 3.0f) * 0.25f;
                const float lv0_f = std::clamp(std::log10(sum_vf0 * (1.0f / 3.0f)), -4.0f, 3.0f) * 0.25f;
                const float lvk_f = std::clamp(std::log10(sum_vfk * (1.0f / 3.0f)), -4.0f, 3.0f) * 0.25f;
                dst[32] = lv0_c;
                dst[33] = lvk_c;
                dst[34] = lv0_f;
                dst[35] = lvk_f;

                chi2_mean[static_cast<std::size_t>(p)] = sum_chi2 * (1.0f / 8.0f);
                lv0_c_arr[static_cast<std::size_t>(p)] = lv0_c;
                lvk_c_arr[static_cast<std::size_t>(p)] = lvk_c;
            }

            conv2d(fm.motion_est0, est_in, est_a);
            gelu_inplace(est_a.v);
            conv2d(fm.motion_est2, est_a, est_b);
            gelu_inplace(est_b.v);
            conv2d(fm.motion_est4, est_b, est_a);
            gelu_inplace(est_a.v);
            conv2d(fm.motion_est6, est_a, est_b);

            auto& g18 = gates_18[static_cast<std::size_t>(k - 1)];
            for (int y = 0; y < 18; ++y) {
                const int y1 = std::min(y + 1, 17);
                for (int x = 0; x < 24; ++x) {
                    const int x1 = std::min(x + 1, 23);
                    const std::size_t p = static_cast<std::size_t>(y * 24 + x);
                    const float local_2x2 = 0.25f * (chi2_mean[static_cast<std::size_t>(y * 24 + x)] +
                                                     chi2_mean[static_cast<std::size_t>(y * 24 + x1)] +
                                                     chi2_mean[static_cast<std::size_t>(y1 * 24 + x)] +
                                                     chi2_mean[static_cast<std::size_t>(y1 * 24 + x1)]);
                    const float excess = std::max(0.0f, local_2x2 - 1.35f);
                    const float damping = std::exp(-0.90f * excess * excess);
                    const float raw_change = std::clamp(est_b.v[p], -4.0f, 4.0f);
                    const float rule_in[4] = {
                        raw_change,
                        lv0_c_arr[p],
                        lvk_c_arr[p],
                        std::clamp(local_2x2 - 1.0f, -1.0f, 10.0f) * 0.25f,
                    };
                    std::vector<float> r = apply(fm.motion_rule0, rule_in);
                    gelu_inplace(r);
                    r = apply(fm.motion_rule2, r.data());
                    gelu_inplace(r);
                    r = apply(fm.motion_rule4, r.data());
                    g18[p] = (1.0f / (1.0f + std::exp(-r[0]))) * damping;
                }
            }

            // 保守最小值池化至 9×12 與 6×8，防止移動物體邊緣的粗尺度色度溢色
            for (int by = 0; by < 9; ++by) {
                for (int bx = 0; bx < 12; ++bx) {
                    float m = 1.0f;
                    for (int dy = 0; dy < 2; ++dy)
                        for (int dx = 0; dx < 2; ++dx)
                            m = std::min(m, g18[static_cast<std::size_t>((2 * by + dy) * 24 + (2 * bx + dx))]);
                    g_9x12[static_cast<std::size_t>(k - 1)][static_cast<std::size_t>(by * 12 + bx)] = m;
                }
            }
            for (int by = 0; by < 6; ++by) {
                for (int bx = 0; bx < 8; ++bx) {
                    float m = 1.0f;
                    for (int dy = 0; dy < 3; ++dy)
                        for (int dx = 0; dx < 3; ++dx)
                            m = std::min(m, g18[static_cast<std::size_t>((3 * by + dy) * 24 + (3 * bx + dx))]);
                    g_6x8[static_cast<std::size_t>(k - 1)][static_cast<std::size_t>(by * 8 + bx)] = m;
                }
            }
        }

        // 3. 逆變異數加權合併 624 維跨相位不變粗尺度錨點
        for (std::size_t i = 0; i < kCoarse; ++i) {
            double w_tot = 1.0 / static_cast<double>(frames[0].bv[i]);
            double y_acc = w_tot * static_cast<double>(frames[0].y[i]);
            for (int k = 1; k < k_tot; ++k) {
                const float gk = (i < 192) ? g_6x8[static_cast<std::size_t>(k - 1)][i % 48]
                                           : g_9x12[static_cast<std::size_t>(k - 1)][(i - 192) % 108];
                const double wk = static_cast<double>(gk) / static_cast<double>(frames[static_cast<std::size_t>(k)].bv[i]);
                w_tot += wk;
                y_acc += wk * static_cast<double>(frames[static_cast<std::size_t>(k)].y[i]);
            }
            coarse_y[i] = static_cast<float>(y_acc / w_tot);
            coarse_bv[i] = static_cast<float>(1.0 / w_tot);
        }
    }

    // 4. 將各幀 18×24 高頻創新量依相位歸位至 4 個正交標準槽 q ∈ {0, 1, 2, 3}
    std::array<std::array<float, kFine>, 4> slot_num{};
    std::array<std::array<float, kFine>, 4> slot_prec{};
    std::array<std::array<float, 432>, 4> slot_trust{};
    for (int k = 0; k < k_tot; ++k) {
        const int q = frames[static_cast<std::size_t>(k)].phase;
        for (int p = 0; p < 432; ++p) {
            const float eff_t = (k == 0) ? 1.0f : gates_18[static_cast<std::size_t>(k - 1)][static_cast<std::size_t>(p)];
            if (eff_t > slot_trust[static_cast<std::size_t>(q)][static_cast<std::size_t>(p)])
                slot_trust[static_cast<std::size_t>(q)][static_cast<std::size_t>(p)] = eff_t;
            for (int c = 0; c < 3; ++c) {
                const std::size_t idx = static_cast<std::size_t>(c * 432 + p);
                const float prec_k = eff_t / frames[static_cast<std::size_t>(k)].bv[kCoarse + idx];
                slot_num[static_cast<std::size_t>(q)][idx] += prec_k * y18_clean[static_cast<std::size_t>(k)][idx];
                slot_prec[static_cast<std::size_t>(q)][idx] += prec_k;
            }
        }
    }

    std::array<std::array<float, kFine>, 4> slot_y18{};
    std::array<std::array<float, kFine>, 4> slot_bv18{};
    for (std::size_t q = 0; q < 4; ++q) {
        for (std::size_t idx = 0; idx < kFine; ++idx) {
            const float sp = slot_prec[q][idx];
            if (sp > 1e-7f) {
                slot_y18[q][idx] = slot_num[q][idx] / sp;
                slot_bv18[q][idx] = 1.0f / sp;
            } else {
                slot_y18[q][idx] = 0.0f;
                slot_bv18[q][idx] = 100.0f;
            }
        }
    }

    // 5. 精確貝氏逆變異數加權 DC 估計（sigma_ac^2 = 0.08）與參考雜訊中位數（與 FastHQSubspaceDecoder.forward_progressive 對齊）
    std::array<float, kFine> y_dc{};
    std::array<float, kFine> dc_bv18{};
    std::array<std::array<float, kFine>, 4> pi_arr{};
    for (int p = 0; p < 432; ++p) {
        float t_clamped[4];
        for (int q = 0; q < 4; ++q) {
            t_clamped[q] = std::clamp(slot_trust[static_cast<std::size_t>(q)][static_cast<std::size_t>(p)], 0.0f, 1.0f);
        }
        for (int c = 0; c < 3; ++c) {
            const std::size_t idx = static_cast<std::size_t>(c * 432 + p);
            float dc_prec[4];
            float dc_prec_sum = 0.0f;
            for (int q = 0; q < 4; ++q) {
                dc_prec[q] = t_clamped[q] / (0.08f + slot_bv18[static_cast<std::size_t>(q)][idx]);
                dc_prec_sum += dc_prec[q];
            }
            dc_prec_sum = std::max(1e-8f, dc_prec_sum);
            float y_acc = 0.0f, bv_acc = 0.0f;
            for (int q = 0; q < 4; ++q) {
                const float pi_q = dc_prec[q] / dc_prec_sum;
                pi_arr[static_cast<std::size_t>(q)][idx] = pi_q;
                y_acc += pi_q * slot_y18[static_cast<std::size_t>(q)][idx];
                bv_acc += pi_q * pi_q * slot_bv18[static_cast<std::size_t>(q)][idx];
            }
            y_dc[idx] = y_acc;
            dc_bv18[idx] = std::clamp(bv_acc, 1e-5f, 100.0f);
        }
    }

    std::array<float, kTotal> ref_buf{};
    std::copy(coarse_bv.begin(), coarse_bv.end(), ref_buf.begin());
    std::copy(dc_bv18.begin(), dc_bv18.end(), ref_buf.begin() + kCoarse);
    std::nth_element(ref_buf.begin(), ref_buf.begin() + 960, ref_buf.end());
    const float ref_lo = std::pow(10.0f, -kFastHqMaxSnrDb * 0.1f);
    const float ref_hi = std::pow(10.0f, -kFastHqMinSnrDb * 0.1f);
    const float ref = std::clamp(ref_buf[960], ref_lo, ref_hi);
    const float snr_db = -10.0f * std::log10(std::max(ref, 1e-12f));
    if (out_snr_db != nullptr) *out_snr_db = snr_db;

    std::array<float, kCoarse> w_c{}, v_c{}, esnr_c{};
    for (std::size_t i = 0; i < kCoarse; ++i) {
        w_c[i] = std::min(1.0f, (1.0f + ref) / (1.0f + coarse_bv[i]));
        v_c[i] = coarse_y[i] * w_c[i];
        esnr_c[i] = (-10.0f * std::log10(std::clamp(coarse_bv[i], 1e-4f, 100.0f)) - 12.0f) * (1.0f / 12.0f);
    }

    // 4 個 18×24 相位槽經精確 4×4 Hadamard-Wiener LDL^T 求解器提取 (u_mean, hat_a1, hat_a2, hat_a3, hat_dw*w_dc) 打包成 40 通道 HWC
    Map p18_all;
    p18_all.shape(18, 24, 40, Map::Init::overwrite);
    std::array<float, kFine> w_active_fine{};
    double e_slot_acc = 0.0, e_dc_acc = 0.0;
    constexpr float kLamD = 2.5f;
    constexpr float kLamA = 16.0f;
    for (int p = 0; p < 432; ++p) {
        float* row = p18_all.v.data() + static_cast<std::size_t>(p * 40);
        float t_clamped[4];
        float sum_t = 0.0f;
        for (int q = 0; q < 4; ++q) {
            t_clamped[q] = std::clamp(slot_trust[static_cast<std::size_t>(q)][static_cast<std::size_t>(p)], 0.0f, 1.0f);
            sum_t += t_clamped[q];
        }
        const float sum_t_eff = std::max(1.0f, sum_t);
        float rel_mean_acc = 0.0f;
        for (int c = 0; c < 3; ++c) {
            const std::size_t idx = static_cast<std::size_t>(c * 432 + p);
            const float dcbv = dc_bv18[idx];
            const float w_dc = std::min(1.0f, (1.0f + ref) / (1.0f + dcbv));
            const float w_dc2 = w_dc * w_dc;
            const float u_dc_raw = y_dc[idx] * w_dc;
            const float esnr_dc = (-10.0f * std::log10(std::clamp(dcbv, 1e-4f, 100.0f)) - 12.0f) * (1.0f / 12.0f);

            float tau[4], ty[4];
            float slot_sig_p = 0.0f;
            for (int q = 0; q < 4; ++q) {
                const float bv = slot_bv18[static_cast<std::size_t>(q)][idx];
                const float yq = slot_y18[static_cast<std::size_t>(q)][idx];
                const float pi_q = pi_arr[static_cast<std::size_t>(q)][idx];
                tau[q] = t_clamped[q] / (0.5f * bv + 0.002f);
                ty[q] = tau[q] * yq;
                slot_sig_p += pi_q * std::max(0.0f, w_dc2 * (yq * yq - 0.5f * bv));
            }
            e_slot_acc += static_cast<double>(slot_sig_p);
            e_dc_acc += static_cast<double>(std::max(0.0f, u_dc_raw * u_dc_raw - 0.5f * w_dc2 * dcbv));

            const float s0 = tau[0] + tau[1] + tau[2] + tau[3];
            const float s1 = tau[0] + tau[1] - tau[2] - tau[3];
            const float s2 = tau[0] - tau[1] + tau[2] - tau[3];
            const float s3 = tau[0] - tau[1] - tau[2] + tau[3];

            const float b0 = ty[0] + ty[1] + ty[2] + ty[3];
            const float b1 = ty[0] + ty[1] - ty[2] - ty[3];
            const float b2 = ty[0] - ty[1] + ty[2] - ty[3];
            const float b3 = ty[0] - ty[1] - ty[2] + ty[3];

            const float d0 = kLamD + s0;
            const float maa = kLamA + s0;
            const float l10 = s1 / d0;
            const float l20 = s2 / d0;
            const float l30 = s3 / d0;
            const float d1 = std::max(1e-4f, maa - l10 * s1);
            const float l21 = (s3 - l20 * s1) / d1;
            const float l31 = (s2 - l30 * s1) / d1;
            const float d2 = std::max(1e-4f, maa - l20 * s2 - l21 * (d1 * l21));
            const float l32 = (s1 - l30 * s2 - l31 * (d1 * l21)) / d2;
            const float d3 = std::max(1e-4f, maa - l30 * s3 - l31 * (d1 * l31) - l32 * (d2 * l32));

            const float z0 = b0;
            const float z1 = b1 - l10 * z0;
            const float z2 = b2 - l20 * z0 - l21 * z1;
            const float z3 = b3 - l30 * z0 - l31 * z1 - l32 * z2;

            const float hat_a3 = z3 / d3;
            const float hat_a2 = z2 / d2 - l32 * hat_a3;
            const float hat_a1 = z1 / d1 - l21 * hat_a2 - l31 * hat_a3;
            const float hat_dw = z0 / d0 - l10 * hat_a1 - l20 * hat_a2 - l30 * hat_a3;

            const float c33 = 1.0f / d3;
            const float c22 = 1.0f / d2 + (l32 * l32) * c33;
            const float u31 = l32 * l21 - l31;
            const float c11 = 1.0f / d1 + (l21 * l21) / d2 + (u31 * u31) * c33;

            const float rel_a1 = std::clamp(1.0f - kLamA * c11, 0.0f, 1.0f);
            const float rel_a2 = std::clamp(1.0f - kLamA * c22, 0.0f, 1.0f);
            const float rel_a3 = std::clamp(1.0f - kLamA * c33, 0.0f, 1.0f);
            const float rel_ac_m = (rel_a1 + rel_a2 + rel_a3) * (1.0f / 3.0f);
            rel_mean_acc += rel_ac_m;

            row[0 + c] = u_dc_raw;
            row[3 + c] = hat_a1;
            row[6 + c] = hat_a2;
            row[9 + c] = hat_a3;
            row[12 + c] = hat_dw * w_dc;
            row[15 + c] = w_dc;
            row[18 + c] = esnr_dc;
            row[21 + c] = rel_a1;
            row[24 + c] = rel_a2;
            row[27 + c] = rel_a3;
            row[30 + c] = rel_ac_m;
            w_active_fine[idx] = w_dc;
        }
        for (int q = 0; q < 4; ++q) row[33 + q] = t_clamped[q];
        row[37] = std::clamp((sum_t_eff - 1.0f) * (1.0f / 3.0f), 0.0f, 1.0f);
        row[38] = std::clamp(rel_mean_acc * (1.0f / 3.0f), 0.0f, 1.0f);
        row[39] = std::clamp(sum_t_eff - 1.0f, 0.0f, 1.0f);
    }
    const float e_slot_mean = static_cast<float>(e_slot_acc / 1296.0);
    const float e_dc_mean = static_cast<float>(e_dc_acc / 1296.0);
    const float dc_restore = std::clamp(std::sqrt((e_slot_mean + 1e-4f) / (e_dc_mean + 1e-4f)), 1.0f, 1.55f);
    for (int p = 0; p < 432; ++p) {
        float* row = p18_all.v.data() + static_cast<std::size_t>(p * 40);
        row[0] *= dc_restore;
        row[1] *= dc_restore;
        row[2] *= dc_restore;
    }

    const int gh6 = fm.gh6(), gw6 = fm.gw6(), gh9 = fm.gh9(), gw9 = fm.gw9(), gh18 = fm.gh18(), gw18 = fm.gw18();
    const std::size_t i0 = 0;
    const std::size_t i1 = i0 + static_cast<std::size_t>(fm.c6_vals());
    const std::size_t i2 = i1 + static_cast<std::size_t>(fm.c9_luma_vals());
    const std::size_t i3 = i2 + static_cast<std::size_t>(fm.c9_chroma_vals());

    // 6-D FiLM 通道摘要
    double w_sum = 0.0;
    int faded_cnt = 0, clean_cnt = 0;
    for (std::size_t i = 0; i < kCoarse; ++i) {
        w_sum += w_c[i];
        if (w_c[i] < 0.25f) ++faded_cnt;
        if (w_c[i] > 0.85f) ++clean_cnt;
    }
    for (std::size_t i = 0; i < kFine; ++i) {
        w_sum += w_active_fine[i];
        if (w_active_fine[i] < 0.25f) ++faded_cnt;
        if (w_active_fine[i] > 0.85f) ++clean_cnt;
    }
    const float w_mean = static_cast<float>(w_sum / static_cast<double>(kTotal));
    double w_var_sum = 0.0;
    for (std::size_t i = 0; i < kCoarse; ++i) {
        const double d = static_cast<double>(w_c[i]) - static_cast<double>(w_mean);
        w_var_sum += d * d;
    }
    for (std::size_t i = 0; i < kFine; ++i) {
        const double d = static_cast<double>(w_active_fine[i]) - static_cast<double>(w_mean);
        w_var_sum += d * d;
    }
    const float w_std = static_cast<float>(std::sqrt(w_var_sum / static_cast<double>(kTotal)));
    const float w_faded = static_cast<float>(faded_cnt) / static_cast<float>(kTotal);
    const float w_clean_frac = static_cast<float>(clean_cnt) / static_cast<float>(kTotal);

    double w_chr_sum = 0.0, obs_v2_sum = 0.0, exp_noise_v2_sum = 0.0;
    float peak_chr = 0.0f;
    const std::size_t n_chr = i3 - i2;
    for (std::size_t i = i2; i < i3; ++i) {
        const float vc = v_c[i], wc = w_c[i];
        w_chr_sum += wc;
        obs_v2_sum += static_cast<double>(vc) * static_cast<double>(vc);
        exp_noise_v2_sum += static_cast<double>(wc * wc) * static_cast<double>(coarse_bv[i]) * 0.5;
        peak_chr = std::max(peak_chr, std::fabs(vc));
    }
    const float w_chroma = static_cast<float>(w_chr_sum / static_cast<double>(n_chr));
    const float snr_norm = (snr_db - 12.0f) * (1.0f / 12.0f);

    const float cond_in[6] = {snr_norm, w_mean, w_std, w_faded, w_clean_frac, w_chroma};
    std::vector<float> cond = apply(fm.dec_cond0, cond_in);
    gelu_inplace(cond);
    cond = apply(fm.dec_cond2, cond.data());
    gelu_inplace(cond);
    cond = apply(fm.dec_cond4, cond.data());
    gelu_inplace(cond);

    const float obs_v2 = static_cast<float>(obs_v2_sum / static_cast<double>(n_chr));
    const float exp_v2 = static_cast<float>(exp_noise_v2_sum / static_cast<double>(n_chr));
    const float excess_chr = std::max(0.0f, obs_v2 - exp_v2);
    const float achrom_in[3] = {std::sqrt(excess_chr + 1e-6f) * 6.0f, peak_chr * 2.0f, snr_norm};
    std::vector<float> ag = apply(fm.dec_achrom0, achrom_in);
    gelu_inplace(ag);
    ag = apply(fm.dec_achrom2, ag.data());
    const float chr_gate = 1.0f / (1.0f + std::exp(-ag[0]));

    const auto pack3_coarse_hwc = [&](std::size_t base, int ch_n, int gh, int gw, Map& dst) {
        dst.shape(gh, gw, 3 * ch_n, Map::Init::overwrite);
        const std::size_t plane = static_cast<std::size_t>(gh * gw);
        for (int p = 0; p < gh * gw; ++p) {
            float* row = dst.v.data() + static_cast<std::size_t>(p * 3 * ch_n);
            for (int c = 0; c < ch_n; ++c) {
                const std::size_t idx = base + static_cast<std::size_t>(c) * plane + static_cast<std::size_t>(p);
                row[c] = v_c[idx];
                row[ch_n + c] = w_c[idx];
                row[2 * ch_n + c] = esnr_c[idx];
            }
        }
    };
    const auto copy_cols = [&](const Map& src, Map& dst, int col_off) {
        for (int p = 0; p < src.h * src.w; ++p) {
            std::memcpy(dst.v.data() + static_cast<std::size_t>(p * dst.c + col_off),
                        src.v.data() + static_cast<std::size_t>(p * src.c),
                        static_cast<std::size_t>(src.c) * sizeof(float));
        }
    };

    const int coarse9_tot3 = 3 * (fm.c6x8_ch + fm.c9_luma_ch + fm.c9_chroma_ch);
    sc.m0.shape(gh9, gw9, coarse9_tot3, Map::Init::overwrite);
    int c9_dst_off = 0;
    if (fm.c6x8_ch > 0) {
        pack3_coarse_hwc(i0, fm.c6x8_ch, gh6, gw6, sc.m1);
        bilinear_resize_hwc(sc.m1, gh9, gw9, sc.m2);
        copy_cols(sc.m2, sc.m0, c9_dst_off);
        c9_dst_off += 3 * fm.c6x8_ch;
    }
    pack3_coarse_hwc(i1, fm.c9_luma_ch, gh9, gw9, sc.m1);
    copy_cols(sc.m1, sc.m0, c9_dst_off);
    c9_dst_off += 3 * fm.c9_luma_ch;
    pack3_coarse_hwc(i2, fm.c9_chroma_ch, gh9, gw9, sc.m1);
    copy_cols(sc.m1, sc.m0, c9_dst_off);

    // Stage 4 RX (9×12)
    conv2d(fm.dec_inp9, sc.m0, sc.m1);
    for (const auto& blk : fm.dec_s4) run_hybrid_transformer(blk, sc.m1, cond.data(), sc);
    rmsnorm_film_2d(fm.dec_up43_norm, sc.m1, sc.m1);
    gemm1x1_fp16(fm.dec_up43_conv, sc.m1, sc.m0);
    pixel_shuffle2(sc.m0, sc.m1);  // 18×24×w3

    // Stage 3 RX (18×24 四相位正交融合)
    sc.m0.shape(gh18, gw18, sc.m1.c + p18_all.c, Map::Init::overwrite);
    copy_cols(sc.m1, sc.m0, 0);
    copy_cols(p18_all, sc.m0, sc.m1.c);
    gemm1x1_fp16(fm.dec_fuse18, sc.m0, sc.m1);
    run_convnext_v2(fm.dec_sub_post_cnx, sc.m1, cond.data(), sc);
    run_hybrid_transformer(fm.dec_s3_tr0, sc.m1, cond.data(), sc);
    run_convnext_v2(fm.dec_s3_cnx1, sc.m1, cond.data(), sc);
    run_hybrid_transformer(fm.dec_s3_tr2, sc.m1, cond.data(), sc);
    run_convnext_v2(fm.dec_s3_cnx3, sc.m1, cond.data(), sc);
    run_hybrid_transformer(fm.dec_s3_tr4, sc.m1, cond.data(), sc);

    // Stage 2..0 RX
    rmsnorm_film_2d(fm.dec_up32_norm, sc.m1, sc.m1);
    conv2d(fm.dec_up32_conv, sc.m1, sc.m0);
    pixel_shuffle2(sc.m0, sc.m1);
    for (const auto& blk : fm.dec_s2) run_convnext_v2(blk, sc.m1, cond.data(), sc);

    rmsnorm_film_2d(fm.dec_up21_norm, sc.m1, sc.m1);
    conv2d(fm.dec_up21_conv, sc.m1, sc.m0);
    pixel_shuffle2(sc.m0, sc.m1);
    for (const auto& blk : fm.dec_s1) run_convnext_v2(blk, sc.m1, cond.data(), sc);

    rmsnorm_film_2d(fm.dec_up10_norm, sc.m1, sc.m1);
    conv2d(fm.dec_up10_conv, sc.m1, sc.m0);
    pixel_shuffle2(sc.m0, sc.m1);
    run_convnext_v2(fm.dec_s0[0], sc.m1, cond.data(), sc);
    run_convnext_v2(fm.dec_s0[1], sc.m1, cond.data(), sc);

    rmsnorm_film_2d(fm.dec_norm_out, sc.m1, sc.m1);
    conv2d(fm.dec_head_y, sc.m1, sc.m0);
    dwconv2d_fp16(fm.dec_cbcr_dw, sc.m1, sc.m2);
    gemm1x1_fp16(fm.dec_cbcr_pw1, sc.m2, sc.m3);
    gelu_inplace(sc.m3.v);
    gemm1x1_fp16(fm.dec_cbcr_pw2, sc.m3, sc.m2);

    const std::size_t pixels = static_cast<std::size_t>(fm.image_h) * static_cast<std::size_t>(fm.image_w);
    const float chr_scale = 0.55f * chr_gate;
    for (std::size_t p = 0; p < pixels; ++p) {
        const float y_val = 1.0f / (1.0f + std::exp(-sc.m0.v[p]));
        const float cb = std::tanh(sc.m2.v[2 * p]) * chr_scale;
        const float cr = std::tanh(sc.m2.v[2 * p + 1]) * chr_scale;
        float r = y_val + 1.402f * cr;
        float b = y_val + 1.772f * cb;
        float g = (y_val - 0.299f * r - 0.114f * b) * (1.0f / 0.587f);
        const auto to_u8 = [](float v) -> std::uint8_t {
            v = !(v > 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
            return static_cast<std::uint8_t>(std::nearbyint(v * 255.0f));
        };
        rgb[3 * p + 0] = to_u8(r);
        rgb[3 * p + 1] = to_u8(g);
        rgb[3 * p + 2] = to_u8(b);
    }
}

inline void fast_hq_decode(const FastHQModel& fm, std::span<const float> values, std::span<const float> reliability, float snr_db,
                           std::span<const float> noise_var, std::span<std::uint8_t> rgb) {
    if (fm.is_subspace) {
        const std::size_t n = static_cast<std::size_t>(fm.reals);
        const float clamped_snr = std::isnan(snr_db) ? 10.0f : std::clamp(snr_db, kFastHqMinSnrDb, kFastHqMaxSnrDb);
        const float ref_var = std::pow(10.0f, -clamped_snr * 0.1f);
        std::vector<float> raw_y(n), bvar(n);
        const bool has_bvar = (noise_var.size() == n);
        for (std::size_t i = 0; i < n; ++i) {
            const float vi = std::isfinite(values[i]) ? values[i] : 0.0f;
            const float wi = reliability.empty() ? 1.0f : reliability[i];
            const float w_ok = (wi >= 0.0f && wi <= 1.0f) ? wi : (wi > 1.0f ? 1.0f : 0.0f);
            raw_y[i] = (w_ok > 1e-7f) ? (vi / w_ok) : 0.0f;
            if (has_bvar && std::isfinite(noise_var[i]) && noise_var[i] > 0.0f) {
                bvar[i] = noise_var[i];
            } else if (w_ok < 1.0f) {
                bvar[i] = (1.0f + ref_var) / std::max(w_ok, 1e-6f) - 1.0f;
            } else {
                bvar[i] = ref_var;
            }
        }
        FastHQSubspaceFrame cur{raw_y, bvar, -1};
        fast_hq_decode_subspace(fm, cur, {}, rgb, nullptr);
        return;
    }
    thread_local FastHQScratch sc;
    const std::size_t n = static_cast<std::size_t>(fm.reals);
    const float clamped_snr = std::isnan(snr_db) ? 10.0f : std::clamp(snr_db, kFastHqMinSnrDb, kFastHqMaxSnrDb);
    const float ref_var = std::pow(10.0f, -clamped_snr * 0.1f);

    std::vector<float> v_clean(n), w_clean(n), bvar(n), elem_snr(n);
    const bool has_bvar = (noise_var.size() == n);
    for (std::size_t i = 0; i < n; ++i) {
        const float vi = values[i];
        v_clean[i] = std::isfinite(vi) ? vi : 0.0f;
        const float wi = reliability.empty() ? 1.0f : reliability[i];
        const float w_ok = (wi >= 0.0f && wi <= 1.0f) ? wi : (wi > 1.0f ? 1.0f : 0.0f);
        w_clean[i] = w_ok;

        float bvi = ref_var;
        if (has_bvar && std::isfinite(noise_var[i]) && noise_var[i] > 0.0f) {
            bvi = std::max(noise_var[i], ref_var);
        } else if (w_ok < 1.0f) {
            bvi = (1.0f + ref_var) / std::max(w_ok, 1e-6f) - 1.0f;
        }
        bvar[i] = bvi;
        const float bv_clamped = std::clamp(bvi, 1e-4f, 100.0f);
        elem_snr[i] = (-10.0f * std::log10(bv_clamped) - 12.0f) * (1.0f / 12.0f);
    }

    const int gh6 = fm.gh6(), gw6 = fm.gw6(), gh9 = fm.gh9(), gw9 = fm.gw9(), gh18 = fm.gh18(), gw18 = fm.gw18();
    const std::size_t i0 = 0;
    const std::size_t i1 = i0 + static_cast<std::size_t>(fm.c6_vals());
    const std::size_t i2 = i1 + static_cast<std::size_t>(fm.c9_luma_vals());
    const std::size_t i3 = i2 + static_cast<std::size_t>(fm.c9_chroma_vals());

    // 6-D 通道衰落輪廓 → cond_mlp (3 層 Linear + 3 次 GELU)
    double w_sum = 0.0;
    int faded_cnt = 0, clean_cnt = 0;
    for (std::size_t i = 0; i < n; ++i) {
        w_sum += w_clean[i];
        if (w_clean[i] < 0.25f) ++faded_cnt;
        if (w_clean[i] > 0.85f) ++clean_cnt;
    }
    const float w_mean = static_cast<float>(w_sum / static_cast<double>(n));
    double w_var_sum = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double d = static_cast<double>(w_clean[i]) - static_cast<double>(w_mean);
        w_var_sum += d * d;
    }
    const float w_std = static_cast<float>(std::sqrt(w_var_sum / static_cast<double>(n)));
    const float w_faded = static_cast<float>(faded_cnt) / static_cast<float>(n);
    const float w_clean_frac = static_cast<float>(clean_cnt) / static_cast<float>(n);

    double w_chr_sum = 0.0, obs_v2_sum = 0.0, exp_noise_v2_sum = 0.0;
    float peak_chr = 0.0f;
    const std::size_t n_chr = i3 - i2;
    for (std::size_t i = i2; i < i3; ++i) {
        const float vc = v_clean[i], wc = w_clean[i];
        w_chr_sum += wc;
        obs_v2_sum += static_cast<double>(vc) * static_cast<double>(vc);
        exp_noise_v2_sum += static_cast<double>(wc * wc) * static_cast<double>(bvar[i]) * 0.5;
        peak_chr = std::max(peak_chr, std::fabs(vc));
    }
    const float w_chroma = static_cast<float>(w_chr_sum / static_cast<double>(n_chr));
    const float snr_norm = (clamped_snr - 12.0f) * (1.0f / 12.0f);

    const float cond_in[6] = {snr_norm, w_mean, w_std, w_faded, w_clean_frac, w_chroma};
    std::vector<float> cond = apply(fm.dec_cond0, cond_in);
    gelu_inplace(cond);
    cond = apply(fm.dec_cond2, cond.data());
    gelu_inplace(cond);
    cond = apply(fm.dec_cond4, cond.data());
    gelu_inplace(cond);

    // 無彩色信心閘（achrom_gate_mlp）
    const float obs_v2 = static_cast<float>(obs_v2_sum / static_cast<double>(n_chr));
    const float exp_v2 = static_cast<float>(exp_noise_v2_sum / static_cast<double>(n_chr));
    const float excess_chr = std::max(0.0f, obs_v2 - exp_v2);
    const float achrom_in[3] = {std::sqrt(excess_chr + 1e-6f) * 6.0f, peak_chr * 2.0f, snr_norm};
    std::vector<float> ag = apply(fm.dec_achrom0, achrom_in);
    gelu_inplace(ag);
    ag = apply(fm.dec_achrom2, ag.data());
    const float chr_gate = 1.0f / (1.0f + std::exp(-ag[0]));

    // 把平面 [reals] 切片打包成 HWC 的 [v (ch_n), w (ch_n), elem_snr (ch_n)] = 3*ch_n 通道
    const auto pack3_hwc = [&](std::size_t base, int ch_n, int gh, int gw, Map& dst) {
        dst.shape(gh, gw, 3 * ch_n, Map::Init::overwrite);
        const std::size_t plane = static_cast<std::size_t>(gh * gw);
        for (int p = 0; p < gh * gw; ++p) {
            float* row = dst.v.data() + static_cast<std::size_t>(p * 3 * ch_n);
            for (int c = 0; c < ch_n; ++c) {
                const std::size_t idx = base + static_cast<std::size_t>(c) * plane + static_cast<std::size_t>(p);
                row[c] = v_clean[idx];
                row[ch_n + c] = w_clean[idx];
                row[2 * ch_n + c] = elem_snr[idx];
            }
        }
    };

    const int coarse9_tot3 = 3 * (fm.c6x8_ch + fm.c9_luma_ch + fm.c9_chroma_ch);
    sc.m0.shape(gh9, gw9, coarse9_tot3, Map::Init::overwrite);
    int c9_dst_off = 0;
    const auto copy_cols = [&](const Map& src, Map& dst, int col_off) {
        for (int p = 0; p < src.h * src.w; ++p) {
            std::memcpy(dst.v.data() + static_cast<std::size_t>(p * dst.c + col_off),
                        src.v.data() + static_cast<std::size_t>(p * src.c),
                        static_cast<std::size_t>(src.c) * sizeof(float));
        }
    };

    if (fm.c6x8_ch > 0) {
        pack3_hwc(i0, fm.c6x8_ch, gh6, gw6, sc.m1);
        bilinear_resize_hwc(sc.m1, gh9, gw9, sc.m2);
        copy_cols(sc.m2, sc.m0, c9_dst_off);
        c9_dst_off += 3 * fm.c6x8_ch;
    }
    pack3_hwc(i1, fm.c9_luma_ch, gh9, gw9, sc.m1);
    copy_cols(sc.m1, sc.m0, c9_dst_off);
    c9_dst_off += 3 * fm.c9_luma_ch;
    pack3_hwc(i2, fm.c9_chroma_ch, gh9, gw9, sc.m1);
    copy_cols(sc.m1, sc.m0, c9_dst_off);

    // Stage 4 RX (9×12)
    conv2d(fm.dec_inp9, sc.m0, sc.m1);
    for (const auto& blk : fm.dec_s4) run_hybrid_transformer(blk, sc.m1, cond.data(), sc);
    rmsnorm_film_2d(fm.dec_up43_norm, sc.m1, sc.m1);
    gemm1x1_fp16(fm.dec_up43_conv, sc.m1, sc.m0);
    pixel_shuffle2(sc.m0, sc.m1);  // 18×24×w3

    // Stage 3 RX (18×24)
    pack3_hwc(i3, fm.f18_luma_ch, gh18, gw18, sc.m2);
    sc.m0.shape(gh18, gw18, sc.m1.c + sc.m2.c, Map::Init::overwrite);
    copy_cols(sc.m1, sc.m0, 0);
    copy_cols(sc.m2, sc.m0, sc.m1.c);
    gemm1x1_fp16(fm.dec_fuse18, sc.m0, sc.m1);
    run_hybrid_transformer(fm.dec_s3_tr0, sc.m1, cond.data(), sc);
    run_convnext_v2(fm.dec_s3_cnx1, sc.m1, cond.data(), sc);
    run_hybrid_transformer(fm.dec_s3_tr2, sc.m1, cond.data(), sc);
    run_convnext_v2(fm.dec_s3_cnx3, sc.m1, cond.data(), sc);
    run_hybrid_transformer(fm.dec_s3_tr4, sc.m1, cond.data(), sc);

    // Stage 2 RX (36×48)
    rmsnorm_film_2d(fm.dec_up32_norm, sc.m1, sc.m1);
    conv2d(fm.dec_up32_conv, sc.m1, sc.m0);
    pixel_shuffle2(sc.m0, sc.m1);
    for (const auto& blk : fm.dec_s2) run_convnext_v2(blk, sc.m1, cond.data(), sc);

    // Stage 1 RX (72×96)
    rmsnorm_film_2d(fm.dec_up21_norm, sc.m1, sc.m1);
    conv2d(fm.dec_up21_conv, sc.m1, sc.m0);
    pixel_shuffle2(sc.m0, sc.m1);
    for (const auto& blk : fm.dec_s1) run_convnext_v2(blk, sc.m1, cond.data(), sc);

    // Stage 0 RX (144×192)
    rmsnorm_film_2d(fm.dec_up10_norm, sc.m1, sc.m1);
    conv2d(fm.dec_up10_conv, sc.m1, sc.m0);
    pixel_shuffle2(sc.m0, sc.m1);
    run_convnext_v2(fm.dec_s0[0], sc.m1, cond.data(), sc);
    run_convnext_v2(fm.dec_s0[1], sc.m1, cond.data(), sc);

    // Orthogonal Y + Achromatic-Gated CbCr Synthesis Head
    rmsnorm_film_2d(fm.dec_norm_out, sc.m1, sc.m1);
    conv2d(fm.dec_head_y, sc.m1, sc.m0);         // [H, W, 1]
    dwconv2d_fp16(fm.dec_cbcr_dw, sc.m1, sc.m2); // [H, W, w0]
    gemm1x1_fp16(fm.dec_cbcr_pw1, sc.m2, sc.m3); // [H, W, 32]
    gelu_inplace(sc.m3.v);
    gemm1x1_fp16(fm.dec_cbcr_pw2, sc.m3, sc.m2); // [H, W, 2]

    const std::size_t pixels = static_cast<std::size_t>(fm.image_h) * static_cast<std::size_t>(fm.image_w);
    const float chr_scale = 0.55f * chr_gate;
    for (std::size_t p = 0; p < pixels; ++p) {
        const float y_val = 1.0f / (1.0f + std::exp(-sc.m0.v[p]));
        const float cb = std::tanh(sc.m2.v[2 * p]) * chr_scale;
        const float cr = std::tanh(sc.m2.v[2 * p + 1]) * chr_scale;
        float r = y_val + 1.402f * cr;
        float b = y_val + 1.772f * cb;
        float g = (y_val - 0.299f * r - 0.114f * b) * (1.0f / 0.587f);
        const auto to_u8 = [](float v) -> std::uint8_t {
            v = !(v > 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
            return static_cast<std::uint8_t>(std::nearbyint(v * 255.0f));
        };
        rgb[3 * p + 0] = to_u8(r);
        rgb[3 * p + 1] = to_u8(g);
        rgb[3 * p + 2] = to_u8(b);
    }
}

}  // namespace nbtv::nn
