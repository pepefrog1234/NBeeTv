#include "reporter_socket.hpp"
#import <Foundation/Foundation.h>
#include <atomic>
#include <string_view>

// One delegate per session. NSURLSession serializes its callbacks and retains
// the delegate through cancellation, independently of the viewer's lifetime.
@interface NBTVReporterSession : NSObject <NSURLSessionWebSocketDelegate, NSURLSessionDataDelegate> {
@public
    std::atomic<bool> opened;
    std::atomic<bool> finished;
    std::string body;
}
@end

@implementation NBTVReporterSession
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task
        willPerformHTTPRedirection:(NSHTTPURLResponse*)response newRequest:(NSURLRequest*)request
        completionHandler:(void (^)(NSURLRequest*))completionHandler {
    completionHandler(nil);
}

- (void)URLSession:(NSURLSession*)session webSocketTask:(NSURLSessionWebSocketTask*)task
        didOpenWithProtocol:(NSString*)protocol {
    opened = true;
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)task
        didReceiveResponse:(NSURLResponse*)response
        completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    const bool ok = [response isKindOfClass:NSHTTPURLResponse.class] &&
        ((NSHTTPURLResponse*)response).statusCode == 200 &&
        response.expectedContentLength <= static_cast<int64_t>(nbtv::reporter::max_snapshot);
    completionHandler(ok ? NSURLSessionResponseAllow : NSURLSessionResponseCancel);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)task didReceiveData:(NSData*)data {
    if (data.length > nbtv::reporter::max_snapshot - body.size()) {
        [task cancel];
        return;
    }
    if (data.length) body.append(static_cast<const char*>(data.bytes), data.length);
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    if (error) body.clear();
    opened = false;
    finished = true;
}
@end

namespace nbtv::reporter {
namespace {
NSURLSession* makeSession(NBTVReporterSession* delegate, bool snapshot) {
    auto config = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    config.HTTPCookieStorage = nil;
    config.HTTPShouldSetCookies = NO;
    config.URLCredentialStorage = nil;
    config.URLCache = nil;
    config.timeoutIntervalForRequest = snapshot ? 10 : 60;
    if (snapshot) config.timeoutIntervalForResource = 10;
    return [NSURLSession sessionWithConfiguration:config delegate:delegate delegateQueue:nil];
}

class AppleSnapshot final : public SnapshotRequest {
    NBTVReporterSession* delegate_ = [NBTVReporterSession new];
    NSURLSession* session_ = makeSession(delegate_, true);

public:
    AppleSnapshot() {
        auto url = [NSURL URLWithString:@(hamdv_state_endpoint)];
        [[session_ dataTaskWithURL:url] resume];
    }

    ~AppleSnapshot() override {
        @autoreleasepool { [session_ invalidateAndCancel]; }
    }

    bool poll(std::string& body) override {
        body.clear();
        if (!delegate_->finished) return true;
        body.swap(delegate_->body);
        return !body.empty();
    }
};

// Completions can run after cancellation. They own only their result, never the socket or the GUI.
struct Completion {
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    std::string text;
    bool ok = false;
};

class AppleSocket final : public Socket {
    NBTVReporterSession* delegate_ = [NBTVReporterSession new];
    NSURLSession* session_;
    NSURLSessionWebSocketTask* socket_;
    std::shared_ptr<Completion> pending_;

public:
    explicit AppleSocket(NSURL* url) {
        session_ = makeSession(delegate_, false);
        socket_ = [session_ webSocketTaskWithURL:url];
        socket_.maximumMessageSize = max_message;
        [socket_ resume];
    }

    bool ready() const override { return delegate_->opened; }

    ~AppleSocket() override {
        @autoreleasepool {
            [socket_ cancelWithCloseCode:NSURLSessionWebSocketCloseCodeNormalClosure reason:nil];
            [session_ invalidateAndCancel];
        }
    }

    bool poll(std::string& text) override {
        @autoreleasepool {
            text.clear();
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
        if (!url || !allowed_endpoint(url)) return {};
        return std::make_unique<AppleSocket>([NSURL URLWithString:@(url)]);
    }
}

std::unique_ptr<SnapshotRequest> fetch_hamdv_state() {
    @autoreleasepool { return std::make_unique<AppleSnapshot>(); }
}
} // namespace nbtv::reporter
