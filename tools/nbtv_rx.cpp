// nbtv-rx：解 WAV 檔裡的訊號，把每個空中幀收到的畫面存成該模式大小的 PPM。
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "args.hpp"
#include "dsp.hpp"
#include "learned_codec.hpp"
#include "learned_merge.hpp"
#include "model_file.hpp"
#include "modes.hpp"
#include "nbtv/nbtv.h"
#include "ppm.hpp"
#include "receiver.hpp"
#include "startup.hpp"
#include "wav.hpp"

using namespace nbtv;
using namespace nbtv::tools;

namespace {

// --json 用：數字印成 JSON 的值（不是有限的數印 null）、字串加上引號並跳脫
std::string json_number(double v, const char* format) {
    if (!std::isfinite(v)) return "null";
    char text[32];
    std::snprintf(text, sizeof text, format, v);
    return text;
}

std::string json_string(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char escaped[8];
            std::snprintf(escaped, sizeof escaped, "\\u%04x", c);
            out += escaped;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

}  // namespace

int main(int argc, char** argv) {
    tool_startup();
    const Args args(argc, argv, {"trace", "help", "merge", "json", "hf-split-v2", "no-motion", "no-local-motion",
                                 "no-stabilize", "no-header-list", "no-hq-edge-recovery", "no-hq-tone-suppression", "no-quiet-edges"});
    if (args.positional.empty() || args.has("help")) {
        std::printf(
            "用法：nbtv-rx [選項] 錄音.wav\n"
            "  --out-dir 目錄   收到的畫面存到這裡（預設不存檔，只列出結果）\n"
            "  --model 檔名     權重檔，取代同模式與同組數配置的預設權重\n"
            "                   （沒有給的話每個模式都用 models/ 裡的，找不到就不解那個模式的畫面）\n"
            "  --merge          解每一幀之前把前面幾幀收到的值合進來：畫面沒變的地方比較清楚，訊號弱時差別最大。\n"
            "                   用的是 models/ 裡各個模型配的權重（或模型內建漸進融合）；也可搭配 --merge-file 檔名 額外指定\n"
            "  --hf-split-v2   讀取 nbtv-duplex demux --layout narrow 分出的畫面 WAV，搜尋短波 8–14（模式 8–10 依標頭選單組或原版）\n"
            "  --band-shift Hz  這段錄音在別處被整段往下移過這麼多 Hz（以 12 kHz 取樣為準；語音與畫面共用 FM 語音通道時\n"
            "                   由 nbtv-duplex 分出來的畫面訊號，它會印出該給多少）。短波分頻預設選用窄版面位移，其他預設為 0\n"
            "  --trace          印出同步與解碼的過程\n"
            "  --no-stabilize         與 --merge 一起用，模式 14 保留第二階段的局部殘影抑制，關閉背景穩定與對比補償\n"
            "  --no-local-motion      與 --merge 一起用，模式 14 保留全畫面位移補償與切鏡保護，關閉局部殘影抑制與背景穩定\n"
            "  --no-motion            與 --merge 一起用，模式 14 沿用原本的合併，關閉位移補償、切鏡保護、局部殘影抑制與背景穩定\n"
            "  --no-header-list       略過標頭 CRC 失敗後的清單解碼（回放比較用）\n"
            "  --no-hq-edge-recovery  關閉 HQ 首尾組的軟判回補（回放比較用）\n"
            "  --no-hq-tone-suppression  關閉模式 8–10 的窄頻單音降權（回放比較用）\n"
            "  --no-quiet-edges       關閉對頻帶兩端乾淨載波的額外加權（回放比較用）\n"
            "  --json           給程式讀的輸出：每一幀印一行 JSON、印完立刻送出，最後一行是總數\n"
            "                   （frame 是第幾幀，存檔時檔名是 frame_<frame>.ppm；標頭沒解出來時 callsign 是 null；\n"
            "                   decoded_model_id 是解出畫面的模型 CRC32，無畫面時為 0。width、height 是畫面大小。HQ 更新的 hq_reception_id 在同張圖內相同，\n"
            "                   hq_picture_number 與 hq_callsign 來自這張圖已通過 CRC 的標頭）\n"
            "WAV 的取樣率必須是 12000 或 48000。\n"
            "權重檔預設從執行檔旁邊的 models/ 找，沒有的話用建置時專案的 models/；環境變數 NBTV_MODEL_DIR 可以另外指定目錄。\n");
        return args.has("help") ? 0 : 2;
    }
    std::vector<float> audio;
    int rate = 0;
    if (!read_wav(args.positional[0], audio, rate)) {
        std::fprintf(stderr, "讀不了 %s（需要 16 位元 PCM 或 32 位元浮點的 WAV）\n", args.positional[0].c_str());
        return 1;
    }
    if (rate == 48000) {
        std::vector<float> down;
        Decimator4().process(audio, down);
        audio.swap(down);
    } else if (rate != 12000) {
        std::fprintf(stderr, "取樣率 %d 不支援，請先轉成 12000 或 48000\n", rate);
        return 1;
    }
    const std::string dir = args.str("out-dir", "");
    Receiver rx;
    rx.set_trace(args.has("trace"));
    rx.tuning().motion_compensation = !args.has("no-motion");
    rx.tuning().local_motion = !args.has("no-local-motion");
    rx.tuning().stabilization = !args.has("no-stabilize");
    rx.tuning().header_list = !args.has("no-header-list");
    rx.tuning().hq_recover_edges = !args.has("no-hq-edge-recovery");
    rx.tuning().hq_tone_suppression = !args.has("no-hq-tone-suppression");
    rx.tuning().quiet_carriers = !args.has("no-quiet-edges");
    const bool split = args.has("hf-split-v2");
    if (split) rx.set_mode_family(ModeFamily::Shortwave);
    rx.tuning().band_shift_hz = args.num("band-shift", split ? nbtv_duplex_band_shift_hz(NBTV_DUPLEX_NARROW) : 0.0);
    // 先登錄各模式的原始模型與 HQ 單組權重，再以 --model 取代相同用途的權重。
    auto load_model = [&](const std::string& path, bool required) {
        std::vector<std::uint8_t> bytes;
        std::string error = "讀不到檔案";
        std::shared_ptr<const LearnedCodec> model;
        if (read_file(path, bytes)) model = LearnedCodec::load(bytes, &error);
        const bool loaded = model != nullptr;
        if (loaded) rx.set_model(std::move(model));
        else if (required || !bytes.empty()) std::fprintf(stderr, "%s：%s\n", path.c_str(), error.c_str());
        return loaded || !required;
    };
    for (const Mode& m : kModes) {
        load_model(default_model_path(m.id), false);
        const std::string clean = clean_model_path(m.id);
        if (!clean.empty() && clean != default_model_path(m.id)) load_model(clean, false);
    }
    for (int id : {8, 9, 10}) {
        load_model(default_model_path(id, 1), false);
        load_model(clean_model_path(id, 1), false);
    }
    if (args.has("model") && !load_model(args.str("model", ""), true)) return 1;
    if (args.has("merge") || args.has("merge-file")) {
        // 合併最近幾幀用的權重，每個模式的舊版與新版模型各配一份；接收機依權重裡記的模型識別碼自動對應
        int merges = 0;
        auto load_merge = [&](const std::string& path, bool required) {
            std::vector<std::uint8_t> bytes;
            if (path.empty() || !read_file(path, bytes)) {
                if (required) std::fprintf(stderr, "%s：讀不到檔案\n", path.c_str());
                return !required;
            }
            std::string error;
            std::shared_ptr<const LearnedMerge> merge = LearnedMerge::load(bytes, &error);
            if (merge == nullptr) {
                std::fprintf(stderr, "%s：%s\n", path.c_str(), error.c_str());
                return !required;
            }
            rx.set_merge(std::move(merge));
            ++merges;
            return true;
        };
        for (const Mode& m : kModes) {
            const std::string legacy_merge = default_merge_path(m.id);
            const std::string clean_merge = clean_merge_path(m.id);
            load_merge(legacy_merge, false);
            if (clean_merge != legacy_merge) load_merge(clean_merge, false);
        }
        if (args.has("merge-file") && !load_merge(args.str("merge-file", ""), true)) return 1;
        if (merges == 0) {
            std::fprintf(stderr, "找不到合併最近幾幀用的權重檔（models/ 底下）\n");
            return 1;
        }
        rx.tuning().learned_merge = true;
    }
    const bool json = args.has("json");
    int index = 0, good = 0;
    auto drain = [&] {
        RxFrame f;
        while (rx.poll(f)) {
            const double at = static_cast<double>(f.start_sample) / kSampleRate;
            if (!dir.empty() && f.decoded) write_ppm(dir + "/frame_" + std::to_string(index) + ".ppm", f.rgb, f.image_width, f.image_height);
            if (json) {
                // 畫面先存好才印這一行，另一頭讀到這一行時檔案已經在了
                std::printf("{\"frame\":%d,\"time\":%s,\"mode\":%d,\"picture\":%s,\"header\":%s,\"callsign\":%s,\"sequence\":%d,"
                            "\"snr_db\":%s,\"offset_hz\":%s,\"model_missing\":%s,\"width\":%d,\"height\":%d",
                            index, json_number(at, "%.3f").c_str(), f.mode_id, f.decoded ? "true" : "false",
                            f.header_ok ? "true" : "false", f.header_ok ? json_string(f.callsign).c_str() : "null", f.sequence,
                            json_number(f.snr_db, "%.2f").c_str(), json_number(f.freq_offset_hz, "%.2f").c_str(),
                            f.model_missing ? "true" : "false", f.image_width, f.image_height);
                std::printf(",\"decoded_model_id\":%" PRIu32, f.decoded_model_id);
                if (f.mode_id == 8 || f.mode_id == 9 || f.mode_id == 10) std::printf(",\"hq_groups\":%d,\"hq_received\":%d", f.hq_groups, f.hq_received);
                if (f.hq_reception_id != 0) {
                    std::printf(",\"hq_reception_id\":%llu,\"hq_picture_number\":%d,\"hq_callsign\":%s",
                                static_cast<unsigned long long>(f.hq_reception_id), f.hq_picture_number, json_string(f.hq_callsign).c_str());
                }
                std::printf("}\n");
                std::fflush(stdout);
            } else {
                std::printf("%7.2f 秒  模式 %2d  %s  呼號 %-9s 序號 %3d  訊雜比 %5.1f dB  頻偏 %+6.1f Hz", at, f.mode_id,
                            f.decoded ? "有畫面" : "沒畫面", f.header_ok ? f.callsign.c_str() : "?", f.sequence, f.snr_db, f.freq_offset_hz);
                if (f.model_missing) std::printf("  沒有模型，或權重和對方的不同");
                if (f.hq_groups) std::printf("  已收 %d/%d 組", f.hq_received, f.hq_groups);
                std::printf("\n");
            }
            good += f.decoded ? 1 : 0;
            ++index;
        }
    };
    for (std::size_t pos = 0; pos < audio.size(); pos += 1200) {
        rx.push(std::span<const float>(audio).subspan(pos, std::min<std::size_t>(1200, audio.size() - pos)));
        drain();
    }
    // 錄音到此為止：留著等下一幀的那一幀（如果有）現在交出來
    rx.finish();
    drain();
    if (json) std::printf("{\"end\":true,\"frames\":%d,\"pictures\":%d}\n", index, good);
    else std::printf("共 %d 幀，%d 幀有畫面\n", index, good);
    return 0;
}
