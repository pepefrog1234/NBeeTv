// nbtv-chan：把 WAV 檔送過模擬的短波通道（Watterson 衰落、雜訊、頻偏、取樣時脈誤差）。
#include <cmath>
#include <cstdio>
#include <vector>

#include "args.hpp"
#include "channel.hpp"
#include "dsp.hpp"
#include "startup.hpp"
#include "wav.hpp"

using namespace nbtv;
using namespace nbtv::tools;

int main(int argc, char** argv) {
    tool_startup();
    const Args args(argc, argv, {"help", "ssb-filter"});
    if (args.positional.size() < 2 || args.has("help")) {
        std::printf(
            "用法：nbtv-chan [選項] 輸入.wav 輸出.wav\n"
            "  --channel 名稱     awgn（預設）、mpg／slow（0.5 ms／0.1 Hz）、moderate（1 ms／0.5 Hz）、\n"
            "                     mpp／poor（2 ms／1 Hz）、mppa（3 ms／1 Hz）、mpd／disturbed（4 ms／2 Hz）\n"
            "  --delay-ms 毫秒    覆寫多路徑的第二條延遲\n"
            "  --doppler-hz Hz    覆寫多路徑的都卜勒擴散\n"
            "  --snr dB           訊雜比，3 kHz 雜訊頻寬（預設 10）；訊號功率取檔案裡有聲音的那一段\n"
            "  --offset Hz        初始頻率偏移\n"
            "  --drift Hz/s       頻率線性漂移率（df/dt）\n"
            "  --ppm N            接收端取樣時脈誤差\n"
            "  --clip-db dB       發射端 Hilbert 複數包絡削波門檻（相對平均包絡振幅的 dB）\n"
            "  --ssb-filter       套用收發機 SSB 通帶濾波器（預設 300–2600 Hz）\n"
            "  --ssb-low Hz       SSB 通帶下緣（預設 300）\n"
            "  --ssb-high Hz      SSB 通帶上緣（預設 2600）\n"
            "  --impulse-rate N   脈衝雜訊每秒平均次數\n"
            "  --impulse-db dB    脈衝雜訊功率（預設 20 dB）\n"
            "  --impulse-ms 毫秒  每次脈衝持續時間（預設 20 ms）\n"
            "  --tone-hz Hz       單頻干擾載波頻率\n"
            "  --tone-db dB       單頻干擾相對功率（預設 0 dB）\n"
            "  --seed N           亂數種子\n"
            "輸出一律是 12 kHz。\n");
        return args.has("help") ? 0 : 2;
    }
    std::vector<float> audio;
    int rate = 0;
    if (!read_wav(args.positional[0], audio, rate) || (rate != 12000 && rate != 48000)) {
        std::fprintf(stderr, "讀不了 %s（需要 12000 或 48000 Hz 的 WAV）\n", args.positional[0].c_str());
        return 1;
    }
    if (rate == 48000) {
        std::vector<float> down;
        Decimator4().process(audio, down);
        audio.swap(down);
    }
    sim::ChannelParams p;
    if (!sim::channel_preset(args.str("channel", "awgn"), p)) {
        std::fprintf(stderr, "沒有這個通道\n");
        return 2;
    }
    p.snr_db = args.num("snr", 10.0);
    if (args.has("delay-ms")) {
        p.delay_ms = args.num("delay-ms", p.delay_ms);
        p.fading = p.delay_ms > 0.0 || p.doppler_hz > 0.0;
    }
    if (args.has("doppler-hz")) {
        p.doppler_hz = args.num("doppler-hz", p.doppler_hz);
        p.fading = p.delay_ms > 0.0 || p.doppler_hz > 0.0;
    }
    p.freq_offset_hz = args.num("offset", 0.0);
    p.freq_drift_hz_s = args.num("drift", 0.0);
    p.clock_ppm = args.num("ppm", 0.0);
    p.clip_db = args.num("clip-db", 0.0);
    p.ssb_filter = args.has("ssb-filter") || args.has("ssb-low") || args.has("ssb-high");
    p.ssb_low_hz = args.num("ssb-low", 300.0);
    p.ssb_high_hz = args.num("ssb-high", 2600.0);
    p.impulse_rate = args.num("impulse-rate", 0.0);
    p.impulse_db = args.num("impulse-db", 20.0);
    p.impulse_ms = args.num("impulse-ms", 20.0);
    p.tone_hz = args.num("tone-hz", 0.0);
    p.tone_db = args.num("tone-db", 0.0);
    p.seed = static_cast<std::uint64_t>(args.integer("seed", 1));
    // 訊號功率：第一個到最後一個有聲音的取樣之間
    std::size_t first = audio.size(), last = 0;
    for (std::size_t i = 0; i < audio.size(); ++i) {
        if (std::fabs(audio[i]) > 1e-4f) {
            first = std::min(first, i);
            last = i;
        }
    }
    double power = 0.0;
    for (std::size_t i = first; i <= last && i < audio.size(); ++i) power += static_cast<double>(audio[i]) * audio[i];
    power = last > first ? power / static_cast<double>(last - first + 1) : 1e-6;
    sim::Channel channel(p, power);
    std::vector<float> out;
    channel.process(audio, out);
    // 雜訊加上去之後可能超過滿刻度，整體縮小到不削波
    float peak = 0.0f;
    for (float v : out) peak = std::max(peak, std::fabs(v));
    if (peak > 0.99f) {
        for (float& v : out) v *= 0.99f / peak;
    }
    if (!write_wav(args.positional[1], out, 12000)) {
        std::fprintf(stderr, "寫不了 %s\n", args.positional[1].c_str());
        return 1;
    }
    std::printf("%s：通道 %s、訊雜比 %.1f dB、頻偏 %+.1f Hz、時脈 %+.0f ppm\n", args.positional[1].c_str(), args.str("channel", "awgn").c_str(),
                p.snr_db, p.freq_offset_hz, p.clock_ppm);
    return 0;
}
