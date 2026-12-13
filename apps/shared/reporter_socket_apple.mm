#include "reporter_socket.hpp"
#import <Foundation/Foundation.h>
#include <string_view>

namespace nbtv::reporter {
namespace {
// Completions can run after cancellation. They own only their result, never the socket or the GUI.
struct Completion {
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    std::string text;
    bool ok = false;
};

class AppleSocket final : public Socket {
    NSURLSession* session_;
    NSURLSessionWebSocketTask* socket_;
    std::shared_ptr<Completion> pending_;

public:
    explicit AppleSocket(NSURL* url) {
        auto config = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        config.HTTPCookieStorage = nil;
        config.URLCredentialStorage = nil;
        config.timeoutIntervalForRequest = 60;
        session_ = [NSURLSession sessionWithConfiguration:config];
        socket_ = [session_ webSocketTaskWithURL:url];
        socket_.maximumMessageSize = max_message;
        [socket_ resume];
    }

    ~AppleSocket() override {
        @autoreleasepool {
            [socket_ cancelWithCloseCode:NSURLSessionWebSocketCloseCodeNormalClosure reason:nil];
            [session_ invalidateAndCancel];
        }
    }

    bool poll(std::string& text) override {
        @autoreleasepool {
            if (!pending_) {
                auto result = pending_ = std::make_shared<Completion>();
                [socket_ receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* message, NSError* error) {
                    if (!error && message.type == NSURLSessionWebSocketMessageTypeString && message.string.length) {
                        result->text = message.string.UTF8String;
                        result->ok = true;
                    }
                    dispatch_semaphore_signal(result->ready);
                }];
            }
            if (dispatch_semaphore_wait(pending_->ready, DISPATCH_TIME_NOW)) return true;
            auto result = std::move(pending_);
            text.swap(result->text);
            return result->ok;
        }
    }

    bool send(const std::string& text) override {
        @autoreleasepool {
            auto result = std::make_shared<Completion>();
            auto message = [[NSURLSessionWebSocketMessage alloc] initWithString:@(text.c_str())];
            [socket_ sendMessage:message completionHandler:^(NSError* error) {
                result->ok = (error == nil);
                dispatch_semaphore_signal(result->ready);
            }];
            return !dispatch_semaphore_wait(result->ready, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC))
                && result->ok;
        }
    }
};
} // namespace

std::unique_ptr<Socket> connect(const char* url) {
    @autoreleasepool {
        if (!url || (std::string_view(url) != endpoint && !std::string_view(url).starts_with("ws://127.0.0.1:"))) return {};
        return std::make_unique<AppleSocket>([NSURL URLWithString:@(url)]);
    }
}
} // namespace nbtv::reporter
