// 發射端：把畫面做成一幀 12 kHz 的音訊取樣，並管理幀序號。
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "learned_frame.hpp"
#include "modes.hpp"

namespace nbtv {

class Transmitter {
public:
    void set_callsign(std::string callsign) { callsign_ = std::move(callsign); }
    const std::string& callsign() const { return callsign_; }

    // 包絡峰均比目標（dB）；0 表示用預設值（kDefaultPaprDb），負值表示不削波。
    void set_papr_db(float papr_db) { papr_db_ = papr_db; }

    // 下一張畫面的邏輯序號（0..255）。HQ 標頭使用低四位作圖號，另外四位帶組號。
    int sequence() const { return sequence_; }
    void set_sequence(int sequence) { sequence_ = sequence & 0xFF; }
    bool set_picture_groups(int mode_id, int groups) {
        const Mode* mode = find_mode(mode_id);
        if (!mode || !mode->accepts_hq_groups(groups)) return false;
        groups_by_mode_[mode_id] = groups;
        return true;
    }
    bool set_hq_groups(int groups) {
        return groups >= kMinHqGroups && set_picture_groups(kHqMode.id, groups);
    }
    bool set_mode8_groups(int groups) {
        return set_picture_groups(kHq5sMode.id, groups);
    }
    bool set_finetuned_model(int mode_id, bool enabled) {
        const Mode* mode = find_mode(mode_id);
        if (!mode || !mode->finetuned_model_id) return false;
        finetuned_by_mode_[mode_id] = enabled;
        return true;
    }
    int picture_groups(const Mode& mode) const {
        const int requested = groups_by_mode_[mode.id];
        return requested ? requested : mode.groups;
    }

    // 各模式原版與分頻權重可獨立登錄，可以與接收機共用。空指標清除全部。
    void set_model(std::shared_ptr<const LearnedCodec> model) { models_.set(std::move(model)); }
    // 這個模式會用的模型；沒有的話是空指標。
    const LearnedCodec* model_for(const Mode& mode) const { return models_.find(mode, picture_groups(mode), finetuned_by_mode_[mode.id]); }

    // rgb 是這個模式的一張畫面（mode.image_rgb_bytes() 個位元組），HQ 回傳該圖所選各組接在一起的音訊。
    // preview 不是空指標時，填入沒有雜訊時對方看到的畫面（同樣大小；要多跑一次解碼器）。
    // values 不是空指標時，填入這張畫面的通道值（mode.learned_values 個）：之後交給那個模型的 decode
    // 或 decode_prefix（HQ，傳入選定組數）算預覽，外殼可以把這一步放到另一條執行緒上。
    // 沒有這個模式用的模型時回傳空的，幀序號不變。
    std::vector<float> learned_frame(const Mode& mode, std::span<const std::uint8_t> rgb, std::vector<std::uint8_t>* preview = nullptr,
                                     std::vector<float>* values = nullptr);

private:
    std::string callsign_;
    float papr_db_ = 0.0f;
    int sequence_ = 0;
    std::array<int, kModeIdCount> groups_by_mode_{};
    std::array<bool, kModeIdCount> finetuned_by_mode_{};
    LearnedModels models_;
};

}  // namespace nbtv
