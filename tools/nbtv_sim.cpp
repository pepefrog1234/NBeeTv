// nbtv-sim：發射 → 通道模擬 → 接收，統計收到幾幀、標頭解出幾成，以及畫質。
// 每一輪是一次連續發射（幾幀），前面先放一段只有雜訊的時間；每一輪用不同的通道亂數。
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include "args.hpp"
#include "channel.hpp"
#include "learned_codec.hpp"
#include "learned_frame.hpp"
#include "learned_merge.hpp"
#include "model_file.hpp"
#include "modes.hpp"
#include "ppm.hpp"
#include "receiver.hpp"
#include "rng.hpp"
#include "startup.hpp"
#include "transmitter.hpp"

using namespace nbtv;
using namespace nbtv::tools;

namespace {

struct Totals {
    long sent = 0, decoded = 0, received = 0;
    double snr_sum = 0, psnr_sum = 0;
    long psnr_count = 0;
};

double psnr(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    double mse = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const double d = static_cast<double>(a[i]) - b[i];
        mse += d * d;
    }
    mse /= static_cast<double>(a.size());
    return mse <= 0 ? 99.0 : 10 * std::log10(255.0 * 255.0 / mse);
}

bool g_noise_map = true;
bool g_quiet_carriers = true;
bool g_follow = true;
std::shared_ptr<const LearnedCodec> g_model;  // 載入後不再改變，各執行緒共用
std::shared_ptr<const LearnedMerge> g_merge;  // 不是空的：接收機把最近幾幀合起來解
bool g_use_merge = false;
bool g_learned_median = true, g_learned_attenuate = true, g_learned_floor = true;

Totals run_round(const Mode& mode, sim::ChannelParams params, int burst, const std::vector<std::uint8_t>& image, std::uint64_t seed,
                 float papr_db, int groups) {
    Rng rng(seed);
    Transmitter tx;
    tx.set_callsign("BX4ACP");
    tx.set_papr_db(papr_db);
    tx.set_model(g_model);
    if (mode.id == 10) tx.set_hq_groups(groups);
    std::vector<float> signal;
    for (int i = 0; i < burst; ++i) {
        const std::vector<float> frame = tx.learned_frame(mode, image);
        signal.insert(signal.end(), frame.begin(), frame.end());
    }
    double power = 0;
    for (float v : signal) power += static_cast<double>(v) * v;
    power /= static_cast<double>(signal.size());

    // 開頭 0.5–1.5 秒只有雜訊（長度隨機，讓幀的起點落在任意位置），結尾再留 1 秒
    std::vector<float> audio(6000 + rng.below(12000), 0.0f);
    audio.insert(audio.end(), signal.begin(), signal.end());
    audio.insert(audio.end(), 12000, 0.0f);
    params.seed = seed * 7919 + 13;
    sim::Channel channel(params, power);
    std::vector<float> received;
    channel.process(audio, received);

    Receiver rx;
    rx.tuning().noise_map = g_noise_map;
    rx.tuning().quiet_carriers = g_quiet_carriers;
    rx.tuning().follow = g_follow;
    rx.tuning().learned_median_snr = g_learned_median;
    rx.tuning().learned_attenuate = g_learned_attenuate;
    rx.tuning().learned_floor = g_learned_floor;
    rx.set_model(g_model);
    if (g_merge != nullptr) rx.set_merge(g_merge);
    if (g_use_merge) rx.tuning().learned_merge = true;
    Totals t;
    t.sent = burst * groups;
    auto drain = [&] {
        RxFrame f;
        while (rx.poll(f)) {
            if (f.decoded && f.rgb.size() == image.size()) {
                ++t.received;
                t.decoded += f.header_ok ? 1 : 0;
                t.snr_sum += f.snr_db;
                t.psnr_sum += psnr(f.rgb, image);
                ++t.psnr_count;
            }
        }
    };
    for (std::size_t pos = 0; pos < received.size(); pos += 1024) {
        rx.push(std::span<const float>(received).subspan(pos, std::min<std::size_t>(1024, received.size() - pos)));
        drain();
    }
    rx.finish();  // 音訊到此為止：留著等下一幀的那一幀現在交出來
    drain();
    return t;
}

}  // namespace

int main(int argc, char** argv) {
    tool_startup();
    const Args args(argc, argv, {"help", "flat-noise", "no-quiet-edges", "no-follow", "learned-mean", "learned-plain", "learned-nofloor", "merge"});
    g_noise_map = !args.has("flat-noise");
    g_quiet_carriers = !args.has("no-quiet-edges");
    g_follow = !args.has("no-follow");
    g_learned_median = !args.has("learned-mean");
    g_learned_attenuate = !args.has("learned-plain");
    g_learned_floor = !args.has("learned-nofloor");
    if (args.has("help")) {
        std::printf(
            "用法：nbtv-sim [選項]\n"
            "  --mode N          模式編號 8–15 或 3–7（預設 11）。3–7 的幀沒有導頻，是給 FM 用的：\n"
            "                    這裡的衰落通道與頻偏都不適用，只有 awgn 有意義\n"
            "  --channel 名稱    awgn、poor、moderate、slow（預設 awgn）\n"
            "  --snr 清單        訊雜比，可用逗號列出多個，例如 3,4,5（3 kHz 雜訊頻寬）\n"
            "  --frames N        每個訊雜比送幾張圖（預設 200）\n"
            "  --burst N         每次連續發射幾張圖（預設 4）\n"
            "  --hq-groups K     模式 10 每張圖送 4–11 組（預設 11），各次漸進重建均計入平均 PSNR\n"
            "  --offset Hz       頻率偏移；--ppm N 取樣時脈誤差\n"
            "  --tone Hz         單頻載波干擾的頻率；--tone-db dB 它相對於訊號的功率（預設 0）\n"
            "  --impulse N       每秒 N 次脈衝雜訊；--impulse-db dB 脈衝期間的雜訊功率（預設 20）；--impulse-ms 持續時間（預設 20）\n"
            "  --image 檔.ppm    要送的畫面（模式 9、10 為 288×216，其餘依模式為 96×72 或 192×144）\n"
            "  --model 檔名      權重檔（預設用 models/ 裡給那個模式的）\n"
            "  --learned-mean    告訴解碼器的訊雜比用各格點雜訊的平均值，不用中位數（比較用）\n"
            "  --learned-plain   雜訊特別大的格點不壓小（比較用）\n"
            "  --learned-nofloor 訊雜比低於解碼器認得的下限時不另外處理（比較用）\n"
            "  --merge           接收機把最近幾幀合起來解（每次連續發射的是同一張畫面，所以量到的是畫面靜止時的效果；\n"
            "                    --burst 給大一點才看得出來）；--merge-file 檔名 指定合併用的權重檔\n"
            "  --papr dB         包絡峰均比目標（0 用預設值，負值不削波）\n"
            "  --flat-noise      接收機不用逐符號、逐載波的雜訊估計（比較用）\n"
        "  --no-quiet-edges  接收機不另外看頻帶兩端的載波是不是比較乾淨（比較用；有別的訊號疊在頻帶中間時才有差別）\n"
            "  --no-follow       接收機不照幀的節拍接著收：每一幀都要靠自己的標頭或前導符號（比較用；訊號弱時差很多）\n"
            "  --threads N       執行緒數（預設用全部核心）\n"
            "  --seed N          亂數種子\n"
            "權重檔預設從執行檔旁邊的 models/ 找，沒有的話用建置時專案的 models/；環境變數 NBTV_MODEL_DIR 可以另外指定目錄。\n");
        return 0;
    }
    const Mode* mode = find_mode(args.integer("mode", 11));
    if (mode == nullptr) {
        std::fprintf(stderr, "沒有這個模式\n");
        return 2;
    }
    sim::ChannelParams params;
    const int groups = args.integer("hq-groups", mode->groups);
    if (args.has("hq-groups") && (mode->id != 10 || groups < 4 || groups > mode->groups)) {
        std::fprintf(stderr, "--hq-groups 適用模式 10，可選 4–11 組\n");
        return 2;
    }
    const std::string channel_name = args.str("channel", "awgn");
    if (!sim::channel_preset(channel_name, params)) {
        std::fprintf(stderr, "沒有這個通道\n");
        return 2;
    }
    params.freq_offset_hz = args.num("offset", 0.0);
    params.clock_ppm = args.num("ppm", 0.0);
    params.tone_hz = args.num("tone", 0.0);
    params.tone_db = args.num("tone-db", 0.0);
    params.impulse_rate = args.num("impulse", 0.0);
    params.impulse_db = args.num("impulse-db", 20.0);
    params.impulse_ms = args.num("impulse-ms", 20.0);
    std::vector<double> snrs;
    {
        std::stringstream ss(args.str("snr", "10"));
        for (std::string item; std::getline(ss, item, ',');) snrs.push_back(std::atof(item.c_str()));
    }
    const int burst = std::max(1, args.integer("burst", 4));
    const int rounds = std::max(1, (args.integer("frames", 200) + burst - 1) / burst);
    const unsigned threads = static_cast<unsigned>(std::max(1, args.integer("threads", static_cast<int>(std::thread::hardware_concurrency()))));
    const std::uint64_t seed = static_cast<std::uint64_t>(args.integer("seed", 1));
    const float papr = static_cast<float>(args.num("papr", 0.0));

    std::vector<std::uint8_t> image;
    {
        int w = 0, h = 0;
        if (!args.has("image") || !read_ppm(args.str("image", ""), image, &w, &h) || w != mode->image_width || h != mode->image_height) {
            std::fprintf(stderr, "需要 --image 指定 %d×%d 的 PPM（模式 %d 的畫面大小）\n", mode->image_width, mode->image_height, mode->id);
            return 2;
        }
        const std::string model_path = args.str("model", default_model_path(mode->id));
        std::vector<std::uint8_t> bytes;
        std::string error = "讀不到檔案";
        if (read_file(model_path, bytes)) g_model = LearnedCodec::load(bytes, &error);
        if (g_model == nullptr || !learned_model_fits(*mode, *g_model)) {
            std::fprintf(stderr, "需要權重檔 %s：%s\n", model_path.c_str(), g_model == nullptr ? error.c_str() : "不是給這個模式用的");
            return 2;
        }
        if (args.has("merge") || args.has("merge-file")) {
            if (!args.has("merge-file") && g_model->has_progressive_subspace()) {
                g_use_merge = true;
            } else {
                const std::string merge_path = args.str("merge-file", default_merge_path(mode->id));
                std::vector<std::uint8_t> merge_bytes;
                error = merge_path.empty() ? "這個模式沒有預設的" : "讀不到檔案";
                if (!merge_path.empty() && read_file(merge_path, merge_bytes)) g_merge = LearnedMerge::load(merge_bytes, &error);
                if (g_merge == nullptr || g_merge->model_id() != g_model->model_id()) {
                    std::fprintf(stderr, "需要合併用的權重檔 %s：%s\n", merge_path.c_str(), g_merge == nullptr ? error.c_str() : "不是配這個模型的");
                    return 2;
                }
                g_use_merge = true;
            }
        }
    }

    std::printf("模式 %d，通道 %s", mode->id, channel_name.c_str());
    if (g_merge != nullptr) std::printf("，合併最近 %d 幀", g_merge->frames());
    else if (g_use_merge && g_model->has_progressive_subspace()) std::printf("，四相位漸進合併最近 4 幀");
    if (params.freq_offset_hz != 0.0) std::printf("，頻偏 %+.1f Hz", params.freq_offset_hz);
    if (params.clock_ppm != 0.0) std::printf("，時脈 %+.0f ppm", params.clock_ppm);
    if (params.tone_hz > 0.0) std::printf("，載波干擾 %.0f Hz／%+.0f dB", params.tone_hz, params.tone_db);
    if (params.impulse_rate > 0.0) std::printf("，脈衝雜訊每秒 %.1f 次／%+.0f dB／%.0f ms", params.impulse_rate, params.impulse_db, params.impulse_ms);
    std::printf("；每點 %d 個空中幀（每次連續 %d 張，每張 %d 幀）\n", rounds * burst * groups, burst, groups);
    std::printf("  訊雜比   送出   收到   標頭正確   平均 PSNR   量到的訊雜比\n");
    for (double snr : snrs) {
        params.snr_db = snr;
        Totals total;
        std::mutex lock;
        std::atomic<int> next{0};
        std::vector<std::thread> pool;
        for (unsigned t = 0; t < threads; ++t) {
            pool.emplace_back([&] {
                for (int r; (r = next.fetch_add(1)) < rounds;) {
                    const Totals one = run_round(*mode, params, burst, image, seed * 1000003ULL + static_cast<std::uint64_t>(r), papr, groups);
                    const std::lock_guard<std::mutex> guard(lock);
                    total.sent += one.sent;
                    total.decoded += one.decoded;
                    total.received += one.received;
                    total.snr_sum += one.snr_sum;
                    total.psnr_sum += one.psnr_sum;
                    total.psnr_count += one.psnr_count;
                }
            });
        }
        for (std::thread& th : pool) th.join();
        std::printf("  %5.1f   %5ld  %5ld   %7.1f%%   %7.1f dB   %6.1f dB\n", snr, total.sent, total.received,
                    100.0 * static_cast<double>(total.decoded) / static_cast<double>(total.sent),
                    total.psnr_count > 0 ? total.psnr_sum / static_cast<double>(total.psnr_count) : 0.0,
                    total.psnr_count > 0 ? total.snr_sum / static_cast<double>(total.psnr_count) : 0.0);
        std::fflush(stdout);
    }
    return 0;
}
