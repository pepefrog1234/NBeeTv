// 一點點 TCP：對 rigctld 送一行指令、讀一行回覆，以及找一個沒有人用的本機連接埠。
// Windows 用 Winsock，其他用 BSD sockets。
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace nbtvgui::net {

struct Reply {
    enum class Failure {
        none,         // 成功，text 是回覆
        resolve,      // 找不到那個位址
        connect,      // 連不上；detail 是原因
        send,         // 連上了但指令送不出去
        no_reply,     // 送出去了，沒有等到回覆；timed_out 分得出是等到逾時還是對方直接掛斷
    };
    Failure failure = Failure::none;
    std::string text;
    std::string detail;
    bool timed_out = false;
    bool ok() const { return failure == Failure::none; }
};

/// 程式開始時呼叫一次（Windows 要先啟動 Winsock）。
void startup();

/// 依序收發 rigctld 的單行指令。保留連線到 close() 或解構，斷線不會自行重新送出指令。
class LineConnection {
public:
    LineConnection();
    ~LineConnection();
    Reply start(const std::string& host, const std::string& port, const std::string& text, int timeout_seconds);
    Reply next(const std::string& text);
    bool active() const { return socket_ != nullptr; }
    void close();

private:
    struct Socket;
    std::unique_ptr<Socket> socket_;
};

/// 連到 host:port，送出 text，讀到回覆裡出現換行為止。連線、等回覆各最多等 timeout_seconds 秒。
Reply request(const std::string& host, const std::string& port, const std::string& text, int timeout_seconds);

std::pair<std::string, std::string> normalized_endpoint(const std::string& host, const std::string& port);
inline constexpr std::int64_t kMaxRigFrequencyHz = 1'000'000'000'000;
struct RigReply {
    std::string text;         // extended 回覆已核對結尾的 RPRT 0；普通 f 的回覆只有一行。
    std::string numeric_host; // 實際連到的 IP，用來讓後續指令連回同一個端點。
};
/// 連線、名稱查詢及完整回覆一共最多三秒。取消時不再傳送命令。
std::optional<RigReply> rigctld_request(const std::string& host, const std::string& port, const std::string& command,
                                       const std::atomic<bool>& cancel, std::chrono::steady_clock::time_point deadline =
                                           std::chrono::steady_clock::now() + std::chrono::seconds(3));

/// 向系統要一個目前沒有人用的本機連接埠；要不到時回傳 0。
int free_local_port();

/// 本機的這個連接埠連得上嗎？
bool can_connect_local(int port);

/// 自我測試用的假 rigctld：聽本機的一個臨時連接埠。預設每條連線只收一行。
class LineServer {
public:
    /// reply：收到一行指令（不含換行）時要回什麼；回空字串表示什麼都不回、直接掛斷。在伺服器自己的執行緒上呼叫。
    /// 提供 disconnected 時持續接收下一行，直到斷線後呼叫它。
    explicit LineServer(std::function<std::string(const std::string&)> reply, std::function<void()> disconnected = {});
    ~LineServer();
    LineServer(const LineServer&) = delete;
    LineServer& operator=(const LineServer&) = delete;

    /// 聽的連接埠；沒有開成功是 0。
    int port() const;
    /// 到目前為止收到的每一行，照順序。
    std::vector<std::string> received() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace nbtvgui::net
