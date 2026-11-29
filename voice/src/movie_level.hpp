#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <span>

namespace nbtv {

// 在 16 kHz 編碼器輸入端量測每個 10 ms 幀，峰值包含重取樣濾波器的過衝。
class MovieVoiceLevel {
public:
    void apply(std::span<float> frame, std::span<const float> next) {
        const float limit = gain_limit(frame);
        const float start = std::min(gain_, limit);
        // 提前一幀滑降到下一幀需要的增益；音量回落後每 10 ms 最多恢復 0.1 dB。
        const float end = std::min({limit, gain_limit(next), start * 1.01158f});
        const float step = (end - start) / static_cast<float>(frame.size());
        constexpr float encoder_gain = 0.562341325f;  // 影片通過保護後，整段再衰減 5 dB。
        for (std::size_t i = 0; i < frame.size(); ++i) {
            frame[i] *= (start + step * static_cast<float>(i + 1)) * encoder_gain;
        }
        gain_ = end;
    }

private:
    static float gain_limit(std::span<const float> frame) {
        constexpr float peak_limit = 2602.0f / 32768.0f;  // 16 位元 PCM 中不超過 −22 dBFS 的最大振幅
        constexpr float rms_limit = 0.0316228f;           // −30 dBFS
        float peak = 0;
        double squares = 0;
        for (float sample : frame) {
            peak = std::max(peak, std::abs(sample));
            squares += static_cast<double>(sample) * sample;
        }
        float gain = peak > peak_limit ? peak_limit / peak : 1.0f;
        if (squares > frame.size() * static_cast<double>(rms_limit) * rms_limit) {
            gain = std::min(gain, static_cast<float>(rms_limit * std::sqrt(frame.size() / squares)));
        }
        return gain;
    }

    float gain_ = 1.0f;
};

}  // namespace nbtv
