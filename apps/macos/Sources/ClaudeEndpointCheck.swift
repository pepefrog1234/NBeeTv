// cloudflared 先印出網址，DNS 和轉送可能尚未就緒。此檢查只讀公開的 OAuth
// 探索文件，並以未帶權杖的 initialize 確認授權入口，不註冊用戶端或呼叫工具。
import Foundation

enum ClaudeEndpointCheck: Equatable {
    case untested, checking, ready, failed(String)

    private final class NoRedirect: NSObject, URLSessionTaskDelegate {
        func urlSession(_ session: URLSession, task: URLSessionTask,
                        willPerformHTTPRedirection response: HTTPURLResponse, newRequest request: URLRequest,
                        completionHandler: @escaping (URLRequest?) -> Void) {
            completionHandler(nil)
        }
    }

    enum Step: String, CaseIterable {
        case mcp = "/mcp"
        case resource = "/.well-known/oauth-protected-resource/mcp"
        case issuer = "/.well-known/oauth-authorization-server"

        func accepts(origin: String, response: HTTPURLResponse, data: Data) -> Bool {
            guard response.url?.absoluteString == origin + rawValue else { return false }
            if self == .mcp {
                let challenge = response.value(forHTTPHeaderField: "WWW-Authenticate") ?? ""
                return response.statusCode == 401 && challenge.hasPrefix("Bearer ") &&
                    challenge.contains("resource_metadata=\"" + origin + Step.resource.rawValue + "\"")
            }
            guard response.statusCode == 200,
                  let json = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return false }
            if self == .resource {
                return json["resource"] as? String == origin + Step.mcp.rawValue &&
                    json["authorization_servers"] as? [String] == [origin]
            }
            return json["issuer"] as? String == origin &&
                json["authorization_endpoint"] as? String == origin + "/authorize" &&
                json["registration_endpoint"] as? String == origin + "/register" &&
                json["token_endpoint"] as? String == origin + "/token" &&
                (json["code_challenge_methods_supported"] as? [String])?.contains("S256") == true
        }
    }

    // 僅在啟動臨時通道及使用者手動檢查時執行。每次最多一次完整檢查，
    // 啟動時若 DNS 尚未就緒或代理尚未連上，最多再試兩次。
    static func run(_ endpoint: String, starting: Bool) async -> Self {
        guard let url = URL(string: endpoint), url.scheme == "https", let host = url.host,
              endpoint == "https://" + host + Step.mcp.rawValue else { return .failed("HTTPS") }
        let origin = "https://" + host
        let config = URLSessionConfiguration.ephemeral
        config.httpShouldSetCookies = false
        config.httpCookieStorage = nil
        config.urlCredentialStorage = nil
        config.urlCache = nil
        config.timeoutIntervalForRequest = 5
        config.timeoutIntervalForResource = 7
        let client = URLSession(configuration: config, delegate: NoRedirect(), delegateQueue: nil)
        defer { client.invalidateAndCancel() }
        var failure = Self.failed("HTTPS")
        for delay in starting ? [0, 1, 3] : [0] {
            if delay > 0 { try? await Task.sleep(nanoseconds: UInt64(delay) * 1_000_000_000) }
            guard !Task.isCancelled else { return .untested }
            for step in Step.allCases {
                guard !Task.isCancelled, let target = URL(string: origin + step.rawValue) else { return .untested }
                var request = URLRequest(url: target)
                request.setValue("1", forHTTPHeaderField: "X-NBeeTV-Check")
                request.setValue("no-store", forHTTPHeaderField: "Cache-Control")
                if step == .mcp {
                    request.httpMethod = "POST"
                    request.setValue("application/json", forHTTPHeaderField: "Content-Type")
                    request.setValue("application/json, text/event-stream", forHTTPHeaderField: "Accept")
                    request.httpBody = Data(#"{"jsonrpc":"2.0","method":"initialize","id":1,"params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"NBeeTV-check","version":"1"}}}"#.utf8)
                }
                do {
                    let (bytes, response) = try await client.bytes(for: request)
                    guard let http = response as? HTTPURLResponse else { return .failed("HTTPS") }
                    var data = Data()
                    for try await byte in bytes {
                        guard data.count < 16384 else { return .failed(step.rawValue) }
                        data.append(byte)
                    }
                    guard step.accepts(origin: origin, response: http, data: data) else {
                        failure = .failed("\(step.rawValue) · HTTP \(http.statusCode)")
                        break
                    }
                    if step == .issuer { return .ready }
                } catch {
                    failure = .failed("HTTPS \((error as NSError).code)")
                    break
                }
            }
        }
        return failure
    }
}
