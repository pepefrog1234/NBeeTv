// 測試用：在記憶體裡組出一個格式正確的權重檔（張量的值全是 0），用來測「格式合法、但這個版本不該收」的檔案。
// 格式見 tools/learned/export.py 開頭，以及 core/src/learned_nn.hpp 的 parse_file。
#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <vector>

#include "bits.hpp"

namespace weight_file {

class Writer {
public:
    // 加一個張量：名稱與各維的大小。值全是 0（半精度，一個值 2 個位元組）
    void add(const std::string& name, std::initializer_list<std::uint32_t> dims) {
        put(static_cast<std::uint32_t>(name.size()), 2);
        body_.insert(body_.end(), name.begin(), name.end());
        body_.push_back(static_cast<std::uint8_t>(dims.size()));
        std::size_t values = 1;
        for (const std::uint32_t size : dims) {
            put(size, 4);
            values *= size;
        }
        body_.resize(body_.size() + values * 2, 0);
        ++count_;
    }
    // 卷積（核心 k×k）與線性層：各有 .weight 與 .bias
    void conv(const std::string& name, std::uint32_t cout, std::uint32_t cin, std::uint32_t k) {
        add(name + ".weight", {cout, cin, k, k});
        add(name + ".bias", {cout});
    }
    void linear(const std::string& name, std::uint32_t out, std::uint32_t in) {
        add(name + ".weight", {out, in});
        add(name + ".bias", {out});
    }

    // 整個檔案：魔術字、六個數（格式版本、結構編號、潛在通道數、張量個數、型別 1＝半精度、最後一個數）、各個張量、CRC-32
    std::vector<std::uint8_t> file(const char (&magic)[8], std::uint32_t version, std::uint32_t structure, std::uint32_t latent,
                                   std::uint32_t extra) const {
        std::vector<std::uint8_t> out(magic, magic + 8);
        for (const std::uint32_t v : {version, structure, latent, count_, std::uint32_t{1}, extra}) {
            for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        }
        out.insert(out.end(), body_.begin(), body_.end());
        const std::uint32_t crc = nbtv::crc32(std::span<const std::uint8_t>(out));
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(crc >> (8 * i)));
        return out;
    }

private:
    void put(std::uint32_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) body_.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    std::vector<std::uint8_t> body_;
    std::uint32_t count_ = 0;
};

}  // namespace weight_file
