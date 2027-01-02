#include "reporter_socket.hpp"

#include <curl/curl.h>

#include <chrono>
#include <string_view>
#include <thread>

namespace nbtv::reporter {
namespace {
using namespace std::chrono_literals;

struct CurlRuntime {
    const CURLcode status = curl_global_init(CURL_GLOBAL_DEFAULT);
    ~CurlRuntime() { if (status == CURLE_OK) curl_global_cleanup(); }
};

bool available() {
    static const CurlRuntime runtime;
    return runtime.status == CURLE_OK;
}

// Keep both transfers nonblocking so the viewer can consume live events
// during the initial GET and close without waiting for the network.
class CurlTransfer {
protected:
    CURLM* multi_ = curl_multi_init();
    CURL* easy_ = curl_easy_init();
    bool attached_ = false;

    ~CurlTransfer() {
        if (attached_) curl_multi_remove_handle(multi_, easy_);
        if (easy_) curl_easy_cleanup(easy_);
        if (multi_) curl_multi_cleanup(multi_);
    }

    bool configure(const char* url) {
        const bool local = std::string_view(url).starts_with("ws://127.0.0.1:");
        return multi_ && easy_ &&
            curl_easy_setopt(easy_, CURLOPT_URL, url) == CURLE_OK &&
            curl_easy_setopt(easy_, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L) == CURLE_OK &&
            (!local || curl_easy_setopt(easy_, CURLOPT_PROXY, "") == CURLE_OK) &&
            curl_easy_setopt(easy_, CURLOPT_FOLLOWLOCATION, 0L) == CURLE_OK &&
            curl_easy_setopt(easy_, CURLOPT_FAILONERROR, 1L) == CURLE_OK &&
            curl_easy_setopt(easy_, CURLOPT_NOSIGNAL, 1L) == CURLE_OK &&
            curl_easy_setopt(easy_, CURLOPT_TIMEOUT_MS, 10000L) == CURLE_OK;
    }

    bool attach() {
        attached_ = curl_multi_add_handle(multi_, easy_) == CURLM_OK;
        return attached_;
    }

    bool perform(long expected, bool& complete) {
        int running = 0;
        if (curl_multi_perform(multi_, &running) != CURLM_OK) return false;
        if (running) return true;
        int queued = 0;
        const auto* done = curl_multi_info_read(multi_, &queued);
        long status = 0;
        complete = done && done->msg == CURLMSG_DONE && done->data.result == CURLE_OK &&
                   curl_easy_getinfo(easy_, CURLINFO_RESPONSE_CODE, &status) == CURLE_OK && status == expected;
        return complete;
    }
};

class CurlSnapshot final : public SnapshotRequest, private CurlTransfer {
    std::string bytes_;

    static size_t append(char* block, size_t size, size_t count, void* userdata) {
        auto& bytes = *static_cast<std::string*>(userdata);
        if (!size || count > (max_snapshot - bytes.size()) / size) return 0;
        bytes.append(block, size * count);
        return size * count;
    }

public:
    bool start() {
        return configure(hamdv_state_endpoint) &&
            curl_easy_setopt(easy_, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(max_snapshot)) == CURLE_OK &&
            curl_easy_setopt(easy_, CURLOPT_WRITEFUNCTION, append) == CURLE_OK &&
            curl_easy_setopt(easy_, CURLOPT_WRITEDATA, &bytes_) == CURLE_OK && attach();
    }

    bool poll(std::string& body) override {
        body.clear();
        bool complete = false;
        if (!perform(200, complete)) return false;
        if (!complete) return true;
        body.swap(bytes_);
        return !body.empty();
    }
};

class CurlSocket final : public Socket, private CurlTransfer {
    bool connected_ = false;
    std::string packet_;

public:
    bool start(const char* url) {
        return allowed_endpoint(url) && configure(url) &&
               curl_easy_setopt(easy_, CURLOPT_CONNECT_ONLY, 2L) == CURLE_OK && attach();
    }

    bool ready() const override { return connected_; }

    bool poll(std::string& message) override {
        message.clear();
        if (!connected_) {
            // CONNECT_ONLY sockets must stay in the multi handle for their whole lifetime.
            if (!perform(101, connected_)) return false;
            if (!connected_) return true;
        }

        // Bound work even if a peer sends a stream of tiny fragments. libcurl
        // handles WebSocket pings, the reporter worker handles Engine.IO pings.
        char block[8192];
        for (int i = 0; i < 32; ++i) {
            size_t count = 0;
            const curl_ws_frame* frame = nullptr;
            const auto code = curl_ws_recv(easy_, block, sizeof block, &count, &frame);
            if (code == CURLE_AGAIN) return true;
            if (code != CURLE_OK || !frame || (frame->flags & CURLWS_CLOSE)) return false;
            if (frame->flags & (CURLWS_PING | CURLWS_PONG)) continue;
            if (!(frame->flags & CURLWS_TEXT) || packet_.size() + count > max_message ||
                frame->bytesleft > static_cast<curl_off_t>(max_message - packet_.size() - count))
                return false;
            packet_.append(block, count);
            if (!frame->bytesleft && !(frame->flags & CURLWS_CONT)) {
                message.swap(packet_);
                return !message.empty();
            }
        }
        return true;
    }

    bool send(const std::string& message) override {
        if (!connected_ || message.empty() || message.size() > max_message) return false;
        // Called only on the reporter worker. Give a final TX-off packet a
        // chance to drain without letting a stalled server hold up shutdown.
        const auto until = std::chrono::steady_clock::now() + 120ms;
        size_t offset = 0;
        do {
            size_t sent = 0;
            const auto code = curl_ws_send(easy_, message.data() + offset, message.size() - offset,
                                           &sent, 0, CURLWS_TEXT);
            if (code != CURLE_OK && code != CURLE_AGAIN) return false;
            offset += sent;
            if (offset == message.size()) return true;
            if (!sent) std::this_thread::sleep_for(5ms);
        } while (std::chrono::steady_clock::now() < until);
        return false;
    }
};
} // namespace

std::unique_ptr<Socket> connect(const char* url) {
    if (!available() || !url) return {};
    auto socket = std::make_unique<CurlSocket>();
    if (!socket->start(url)) return {};
    return socket;
}

std::unique_ptr<SnapshotRequest> fetch_hamdv_state() {
    if (!available()) return {};
    auto request = std::make_unique<CurlSnapshot>();
    if (!request->start()) return {};
    return request;
}
} // namespace nbtv::reporter
