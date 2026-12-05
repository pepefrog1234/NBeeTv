#pragma once

#include <atomic>
#include <string>
#include <utility>
#include <vector>

namespace nbtvgui::setup {

struct RadioProfile {
    std::string name;
    int hamlibId = 0;
    bool usbAudio = false;
    std::string modeLabel;  // 機身顯示的名稱；沒有資料的型號留空。
    int preferredBaud = 0;
};

const std::vector<RadioProfile>& radioProfiles();
std::vector<std::string> rankedPorts();

enum class CatStatus { Success, NoPorts, MissingHamlib, NoReply, Unsupported, ModeUnconfirmed, Cancelled, InvalidEndpoint,
                       AuthenticationFailed, ModelMismatch, ProtocolError };
struct CatResult {
    bool success = false;
    std::string port;
    int baud = 0;
    CatStatus code = CatStatus::NoReply;
    bool supportsDataMode = false;  // 後端明列 PKTUSB 且支援設定與讀回模式。
    bool canSetPtt = true;  // 若網路端明確表示無法控制 PTT，精靈不提供該選項。
    double frequencyHz = 0;
    int remoteModelId = 0;
};

// 在背景執行。在指定的埠上讀回頻率後，才將埠和速率回傳給呼叫者。
CatResult findRadio(const RadioProfile& profile, const std::vector<std::string>& ports, const std::atomic<bool>& cancel);
// 在已確認的埠上切換到數據模式，從另一個 rigctl 行程讀回目前模式來確認。
CatResult setDataMode(const RadioProfile& profile, const std::string& port, int baud, const std::atomic<bool>& cancel);

bool supportsIcomNetwork(const RadioProfile& profile);
bool validIcomEndpoint(const std::string& host, const std::string& port);
CatResult testIcomNetwork(const RadioProfile& profile, const std::string& host, const std::string& port,
                          const std::string& user, const std::string& password, const std::atomic<bool>& cancel);
CatResult setIcomNetworkMode(const RadioProfile& profile, const std::string& host, const std::string& port,
                             const std::string& user, const std::string& password, const std::atomic<bool>& cancel);

// 使用者指定的 rigctld。只對該端點送查詢，切換模式另由使用者按鈕觸發。
std::pair<std::string, std::string> normalizedNetworkEndpoint(const std::string& host, const std::string& port);
bool validNetworkEndpoint(const std::string& host, const std::string& port);
CatResult findNetworkRadio(const std::string& host, const std::string& port, const RadioProfile& profile, const std::atomic<bool>& cancel);
// 寫入前必須指定精靈讀回／選取的型號。伺服器換到別台電台時，重新查詢規格會阻止寫入。
CatResult setNetworkDataMode(const std::string& host, const std::string& port, const RadioProfile& profile, const std::atomic<bool>& cancel);

}  // namespace nbtvgui::setup
