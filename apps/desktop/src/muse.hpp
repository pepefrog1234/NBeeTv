// Muse 收圖通知。只有上次啟用通知或開啟設定才查詢本機配對。
#pragma once

#include <cstdint>
#include <deque>
#include <future>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "core_bridge.hpp"

namespace nbtvgui {

struct Settings;

class MuseNotifier {
public:
    // 測試時以記憶體中的事件取代系統憑證庫、藍牙與網路，仍走相同的收圖和排程流程。
    struct Client {
        virtual ~Client() = default;
        virtual void inspect() = 0;
        virtual void accept() = 0;
        virtual void pair(const char* token) = 0;
        virtual void approve() = 0;
        virtual void cancel() = 0;
        virtual void unpair() = 0;
        virtual void send(const std::string& message, const std::vector<std::uint8_t>& png) = 0;
        virtual int poll(std::string& device, std::string& pairing_tag) = 0;
    };
    void start(Settings& settings, std::unique_ptr<Client> simulated = {});
    void stop();
    void suspend();
    void inspect();
    void accept();
    void pair(const char* token);
    void approve();
    void cancel_pairing();
    void unpair();
    void enable(bool on);
    void share(bool images, bool callsigns, bool signal);
    void set_wait_for_hq(bool on);
    void set_interval(int seconds);
    void send_test();
    void tick(double now);

    void receive(std::uint64_t id, int mode, double snr, const std::string& callsign, int groups, int received, const PicturePtr& picture);
    void forget(std::uint64_t id);

    bool available() const { return started_; }
    bool opened() const { return client_ != nullptr; }
    bool inspected() const { return inspected_; }
    bool accepted() const { return accepted_; }
    bool paired() const { return paired_; }
    bool pairing() const { return task_ == Task::pair; }
    bool confirming() const { return approval_; }
    bool busy() const { return task_ != Task::idle; }
    bool enabled() const { return enabled_; }
    bool images() const { return images_; }
    bool callsigns() const { return callsigns_; }
    bool signal() const { return signal_; }
    int interval() const { return interval_; }
    bool wait_for_hq() const { return wait_for_hq_; }
    const std::string& device() const { return device_; }
    const std::string& notice() const { return notice_; }
    bool failed() const { return failed_; }

private:
    enum class Task { idle, inspect, accept, pair, recheck, unpair, encode, send };
    struct Item {
        std::uint64_t id = 0; // 0 僅供 TEST
        int mode = 0;
        std::optional<double> snr;
        std::string callsign;
        PicturePtr picture;
        std::string message(int count) const;
    };

    void show(std::string text = {}, bool failed = false);
    void on_event(int code, const std::string& device, const std::string& tag = {});
    void remember();
    void merge();
    void transmit(Item item, int count);
    void cancel_send();
    void discard_pending();
    std::unique_ptr<Client> client_;
    Settings* settings_ = nullptr;
    std::string pairing_tag_;
    bool restoring_ = false, wait_for_hq_ = true;
    Task task_ = Task::idle;
    bool started_ = false, inspected_ = false, accepted_ = false, paired_ = false, approval_ = false;
    bool enabled_ = false, images_ = false, callsigns_ = false, signal_ = true;
    std::string device_, notice_;
    bool failed_ = false;
    int interval_ = 30;
    std::optional<double> last_sent_;
    std::set<std::uint64_t> seen_, grouped_;
    std::deque<Item> pending_;
    std::future<std::vector<std::uint8_t>> png_;
    std::string message_;
    std::uint64_t active_ = 0;
    int count_ = 0;
};

}  // namespace nbtvgui
