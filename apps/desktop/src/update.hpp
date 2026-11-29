// 官方 Windows／Linux 發行包的更新。下載包裝在使用者目錄，舊安裝和個人資料可以繼續使用。
#pragma once

#include <chrono>
#include <filesystem>
#include <future>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace nbtvgui::updates {

std::string platform();
bool official_asset_url(const std::string& url);
std::filesystem::path store();
bool newer(const std::string& candidate, const std::string& current);
std::string asset(const std::string& version, const std::string& target);
std::string checksum(const std::string& manifest, const std::string& filename);

// 這一層不連網，供下載流程及隔離的包測試共用。
void install(const std::filesystem::path& root, const std::string& target, const std::string& version,
             const std::filesystem::path& archive, const std::string& sha256, std::stop_token stop = {});
bool handoff(const std::filesystem::path& root, const std::string& target, const std::string& version,
             const std::vector<std::string>& args);
bool redirect(const std::vector<std::string>& args);
bool activate(const std::string& version, const std::vector<std::string>& args);
bool acknowledge(const std::string& token);

class Check {
public:
    Check() = default;
    ~Check();
    void start(const std::string& version, bool manual = false);
    // 只在收發、PTT、匯出及排程均空閒時詢問與交接。回傳 true 時主迴圈安全結束並重開。
    bool tick(bool idle, std::optional<bool> choice, std::optional<std::string>& notice);
    bool offering() const {
        return phase_ == Phase::offer;
    }
    const std::string& ready() const {
        return ready_;
    }

private:
    enum class Phase { off, checking, offer, downloading, ready };
    Phase phase_ = Phase::off;
    std::future<std::string> task_;
    std::stop_source stop_;
    std::string version_, ready_;
    std::chrono::steady_clock::time_point next_check_;
    bool manual_ = false;
};
} // namespace nbtvgui::updates
