#include "transmitter.hpp"

#include "frame_header.hpp"
#include "learned_frame.hpp"
#include "ofdm_tx.hpp"

namespace nbtv {

std::vector<float> Transmitter::learned_frame(const Mode& mode, std::span<const std::uint8_t> rgb, std::vector<std::uint8_t>* preview,
                                              std::vector<float>* values) {
    const LearnedCodec* model = model_for(mode);
    if (model == nullptr) return {};
    FrameHeader header;
    header.sequence = sequence_;
    header.callsign = callsign_;
    std::vector<float> latent(static_cast<std::size_t>(mode.learned_values));
    if (!model->encode(rgb, latent, sequence_ & 3)) {
        if (values != nullptr) values->clear();
        return {};
    }
    const int groups = picture_groups(mode);
    header.format = mode.groups == 1 ? kLearnedFrameFormat : kHqFrameFormat;
    header.model_tag = static_cast<int>(model->model_id() & 0xFFu);
    const float papr_db = papr_db_ == 0.0f ? kDefaultPaprDb : papr_db_ < 0.0f ? 0.0f : papr_db_;
    std::vector<float> audio;
    const auto total_samples = static_cast<std::size_t>(mode.picture_samples(groups));
    if (groups > 1) audio.reserve(total_samples);
    const auto per = static_cast<std::size_t>(mode.group_values());
    for (int group = 0; group < groups; ++group) {
        if (mode.groups > 1) {
            header.sequence = ((sequence_ & 15) << 4) | group;
            if (groups == 1) header.version = mode.single_group_version;
            else if (mode.id == kHqMode.id) header.version = groups - kMinHqGroups;
        }
        auto cells = learned_pack_group(mode, header, std::span<const float>(latent).subspan(group * per, per), tag_);
        auto sound = ofdm_modulate(mode, cells, papr_db);
        if (groups == 1) audio = std::move(sound);
        else audio.insert(audio.end(), sound.begin(), sound.end());
    }
    audio.insert(audio.end(), mode.picture_guard_samples, 0.0f);
    if (preview != nullptr) {
        preview->resize(static_cast<std::size_t>(model->rgb_bytes()));
        model->decode_prefix(latent, groups, *preview);
    }
    if (values != nullptr) *values = std::move(latent);
    sequence_ = (sequence_ + 1) & 0xFF;
    return audio;
}

}  // namespace nbtv
