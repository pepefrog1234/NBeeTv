// OAuth for Claude's hosted custom connector. There is exactly one resource,
// one permitted browser callback and at most one live grant per receiver.
// No redirects to a caller's URL, client metadata fetches or outgoing requests.
#include "mcp_claude.hpp"
#include "mcp_http.hpp"
#include "mcp_clock.hpp"
#include "yyjson.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <memory>
#include <set>
#include <utility>

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#include <cstring>
#include <sys/sysctl.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/sha.h>
#endif

namespace nbtv::mcp {
namespace {
using namespace std::chrono_literals;
using View = std::string_view;
constexpr View callback = "https://claude.ai/api/mcp/auth_callback";
constexpr View unreserved = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~";
constexpr View cookieName = "__Host-nbtv-approval=";

bool equal_secret(View a, View b) {
    if (a.empty() || a.size() != b.size()) return false;
    volatile unsigned difference = 0;
    for (size_t i = 0; i < a.size(); ++i)
        difference = difference | static_cast<unsigned char>(a[i] ^ b[i]);
    return difference == 0;
}

WebReply error(std::string code = "invalid_request", std::string status = "400 Bad Request") {
    return {std::move(status), "{\"error\":\"" + code + "\"}", {}};
}

// Strict application/x-www-form-urlencoded. Reject duplicate parameters and
// control bytes, including those in percent escapes. Never log these fields.
bool form(View body, std::map<std::string, std::string>& out) {
    const auto decode = [](View encoded, std::string& value) {
        for (size_t i = 0; i < encoded.size(); ++i) {
            unsigned char c = encoded[i];
            if (c == '+') c = ' ';
            else if (c == '%') {
                if (encoded.size() - i < 3) return false;
                const auto* start = encoded.data() + i + 1;
                const auto parsed = std::from_chars(start, start + 2, c, 16);
                if (parsed.ec != std::errc{} || parsed.ptr != start + 2) return false;
                i += 2;
            }
            if (c < 32 || c >= 127) return false;
            value.push_back(static_cast<char>(c));
        }
        return true;
    };
    if (body.size() > 8192) return false;
    while (!body.empty()) {
        const auto end = body.find('&');
        auto pair = body.substr(0, end);
        auto equals = pair.find('=');
        std::string key, value;
        if (equals == View::npos || !equals || out.size() >= 32 ||
            !decode(pair.substr(0, equals), key) || !decode(pair.substr(equals + 1), value) ||
            !out.emplace(std::move(key), std::move(value)).second) return false;
        if (end == View::npos) break;
        body.remove_prefix(end + 1);
    }
    return !out.empty();
}

std::string encode(View input) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string result;
    for (unsigned char c : input) {
        if (unreserved.find(c) != View::npos) result.push_back(c);
        else {
            result.push_back('%');
            result.push_back(digits[c >> 4]);
            result.push_back(digits[c & 15]);
        }
    }
    return result;
}

// RFC 7636, S256 only. Hash with the platform library. Base64url has no padding.
std::string pkce(View verifier) {
    if (verifier.size() < 43 || verifier.size() > 128 || verifier.find_first_not_of(unreserved) != View::npos) return {};
    std::array<unsigned char, 32> bytes{};
#ifdef __APPLE__
    if (!CC_SHA256(verifier.data(), static_cast<CC_LONG>(verifier.size()), bytes.data())) return {};
#elif defined(_WIN32)
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return {};
    const auto result = BCryptHash(algorithm, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(verifier.data())),
                                   static_cast<ULONG>(verifier.size()), bytes.data(), static_cast<ULONG>(bytes.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (result != 0) return {};
#else
    if (!SHA256(reinterpret_cast<const unsigned char*>(verifier.data()), verifier.size(), bytes.data())) return {};
#endif
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    unsigned acc = 0, bits = 0;
    std::string resultText;
    for (auto byte : bytes) {
        acc = (acc << 8) | byte;
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            resultText.push_back(alphabet[(acc >> bits) & 63]);
        }
    }
    if (bits) resultText.push_back(alphabet[(acc << (6 - bits)) & 63]);
    return resultText;
}

bool allowed_host(View host) {
    if (host.size() > 253 || host.find('.') == View::npos || host.ends_with('.') ||
        host.ends_with(".localhost") || host.ends_with(".local") || host.ends_with(".internal")) return false;
    for (;;) {
        const auto dot = host.find('.');
        const auto label = host.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
            label.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != View::npos) return false;
        if (dot == View::npos) return label.size() >= 2 && label.find_first_not_of("0123456789") != View::npos;
        host.remove_prefix(dot + 1);
    }
}

bool has_cookie(View cookies, View expected) {
    bool found = false;
    while (!cookies.empty()) {
        const auto end = cookies.find(';');
        auto value = cookies.substr(0, end);
        while (value.starts_with(' ')) value.remove_prefix(1);
        if (value.starts_with(cookieName)) {
            if (found || !equal_secret(value.substr(cookieName.size()), expected)) return false;
            found = true;
        }
        if (end == View::npos) break;
        cookies.remove_prefix(end + 1);
    }
    return found;
}

WebReply page(const std::string& request, const std::string& cookie, const std::string& status,
              int days = 0, int minutes = 0) {
    // Only server-generated random hex, validated durations and static text are inserted into HTML.
    std::string html = R"(<!doctype html><html lang="zh-Hant"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>NBeeTV · Claude</title><style>
body{font:17px/1.55 system-ui;background:#10181e;color:#f2f6f8;margin:7vh auto;padding:0 22px;max-width:460px}
strong{color:#63e1e0}small{color:#bfccd5}input,button{font:inherit;border-radius:10px;padding:12px;width:100%;box-sizing:border-box;margin:.4em auto;border:1px solid #506370}
input{color:inherit;background:#1c2b35;letter-spacing:.24em}button{background:#63e1e0;color:#102127;font-weight:650}
</style><main><strong>NBeeTV &nbsp;·&nbsp; Claude</strong><h2>授權 Claude 唯讀查詢</h2>
<p>Claude 可查詢接收狀態與收圖。圖片與呼號依 NBeeTV 的 MCP 分享設定提供。無法發射或控制電台。</p>
<p><small>只在自己從 Claude 開始連線時輸入代碼。核對網址與 NBeeTV 顯示的網域，請勿將代碼貼到聊天。授權後會返回 claude.ai。</small></p>)";
    html += status;
    if (!request.empty()) {
        const auto duration = minutes < 60 ? std::to_string(minutes) + " 分鐘" : std::to_string(minutes / 60) + " 小時";
        html += "<p>目前收圖範圍為最近 <strong>" + duration +
                "</strong>，最多 1,024 張。可在 NBeeTV 隨時調整，最長 24 小時。</p>";
        html += "<p>本次授權最長 <strong>" + std::to_string(days) +
                " 天</strong>。可隨時在 NBeeTV 撤銷。<br><small>Read-only access for up to " +
                std::to_string(days) + " days. Revoke at any time in NBeeTV.</small></p>";
        html += R"(<form method="post" action="/authorize" autocomplete="off">
<input type="hidden" name="request" value=")" + request + R"(">
<label>NBeeTV 一次性代碼<input type="password" name="pin" inputmode="numeric" autocomplete="one-time-code" required maxlength="10" pattern="[0-9]{10}"></label>
<button type="submit">允許唯讀存取 · Allow</button></form><small>若要取消，請關閉此頁。</small>)";
    }
    html += "</main></html>";
    std::string headers = "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; frame-ancestors 'none'; base-uri 'none'; form-action 'self' https://claude.ai\r\nX-Frame-Options: DENY\r\nReferrer-Policy: same-origin\r\n";
    if (!cookie.empty()) headers += "Set-Cookie: " + std::string(cookieName) + cookie +
        "; Secure; HttpOnly; Path=/; SameSite=Lax; Max-Age=600\r\n";
    return {"200 OK", std::move(html), std::move(headers), true};
}
} // namespace

std::string ClaudeAuthorization::publish(std::string origin) {
    if (!base_.empty() || origin.size() > 280) return {};
    if (origin.ends_with('/')) origin.pop_back();
    if (origin.ends_with("/mcp")) origin.resize(origin.size() - 4);
    if (origin.ends_with(":443")) origin.resize(origin.size() - 4);
    for (char& c : origin) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (!origin.starts_with("https://") || !allowed_host(View(origin).substr(8))) return {};
    base_ = std::move(origin);
    if (!renew()) { base_.clear(); return {}; }
    return base_ + "/mcp";
}

bool ClaudeAuthorization::renew() {
    if (base_.empty()) return false;
    pending_.clear();
    grant_ = {};
    grant_code_.clear();
    access_.clear();
    refresh_.clear();
    owner_.clear();
    pin_.clear();
    // Decimal digits by rejection sampling, not a truncation of a timestamp.
    std::string digits;
    while (digits.size() < 10) {
        auto random = new_http_token();
        if (random.empty()) return false;
        for (char c : random) if (c >= '0' && c <= '9') digits.push_back(c);
    }
    pin_ = digits.substr(0, 10);
    pin_until_ = elapsed() + 10min;
    remaining_ = 8;
    return true;
}

std::string ClaudeAuthorization::pin() const {
    return remaining_ > 0 && elapsed() < pin_until_ ? pin_ : std::string{};
}

bool ClaudeAuthorization::connected() const {
    return !refresh_.empty() && elapsed() < refresh_until_;
}

int64_t ClaudeAuthorization::remaining_seconds() const {
    const auto now = elapsed();
    if (refresh_.empty() || now >= refresh_until_) return 0;
    return std::chrono::duration_cast<std::chrono::seconds>(refresh_until_ - now).count();
}

#ifdef __APPLE__
namespace {
// Keychain-only snapshot. Three 64-byte strings follow the header. Never
// transfer pending browser approvals, PINs, cache entries or other clients.
using BootID = std::array<char, 40>;
struct GrantHeader {
    uint64_t version;
    int64_t saved_wall, saved_uptime, access_until, refresh_until;
    BootID boot;
    uint16_t port;
    char origin[262]; // https:// + 253 bytes + NUL
};
constexpr size_t grantSize = sizeof(GrantHeader) + 3 * 64;
static_assert(grantSize == 536);

bool boot_id(BootID& id) {
    size_t len = id.size();
    return !sysctlbyname("kern.bootsessionuuid", id.data(), &len, nullptr, 0) && len == 37;
}

bool fixed_origin(View origin) {
    if (!origin.starts_with("https://")) return false;
    auto host = origin.substr(8);
    return allowed_host(host) && host != "trycloudflare.com" && !host.ends_with(".trycloudflare.com");
}
} // namespace

bool ClaudeAuthorization::save_grant(uint16_t port, void* buffer, size_t capacity, size_t& used) const {
    if (!buffer || capacity < grantSize || !fixed_origin(base_) ||
        owner_.size() != 64 || access_.size() != 64 || refresh_.size() != 64) return false;
    const Deadline wall(clock_gettime_nsec_np(CLOCK_REALTIME)), now = elapsed();
    if (wall <= 0s || refresh_until_ <= now) return false;
    GrantHeader header{3, wall.count(), now.count(),
                       (wall + (std::max(access_until_, now) - now)).count(),
                       (wall + (refresh_until_ - now)).count(), {}, port, {}};
    if (!boot_id(header.boot)) return false;
    std::memcpy(header.origin, base_.data(), base_.size());
    std::memcpy(buffer, &header, sizeof header);
    auto* fields = static_cast<char*>(buffer) + sizeof header;
    std::memcpy(fields, owner_.data(), 64);
    std::memcpy(fields + 64, access_.data(), 64);
    std::memcpy(fields + 128, refresh_.data(), 64);
    used = grantSize;
    return true;
}

std::string ClaudeAuthorization::restore_grant(View origin, uint16_t port, const void* buffer, size_t size) {
    if (!base_.empty() || !buffer || size != grantSize || !fixed_origin(origin)) return {};
    GrantHeader header;
    std::memcpy(&header, buffer, sizeof header);
    const View saved(header.origin, sizeof header.origin);
    const View fields(static_cast<const char*>(buffer) + sizeof header, size - sizeof header);
    if ((header.version != 2 && header.version != 3) || header.port != port || !saved.starts_with(origin) ||
        saved.find_first_not_of('\0', origin.size()) != View::npos ||
        fields.find_first_not_of("0123456789abcdef") != View::npos) return {};

    // After a reboot only absolute expiration is meaningful. On the same
    // boot also count monotonic time, including sleep, even if the clock moved.
    BootID boot{};
    const Deadline now = elapsed(), wall(clock_gettime_nsec_np(CLOCK_REALTIME));
    const Deadline savedWall(header.saved_wall), uptime(header.saved_uptime);
    const Deadline access(header.access_until), refresh(header.refresh_until);
    // Version 2 had a fixed 24-hour limit. Neither migration nor the current
    // preference may extend a previously granted absolute expiration.
    const auto maximum = header.version == 2 ? 24h : 365 * 24h;
    if (!boot_id(boot) || savedWall <= 0s || uptime <= 0s || wall < savedWall ||
        access < savedWall || access > refresh || access - savedWall > 1h ||
        refresh <= wall || refresh - savedWall > maximum) return {};
    auto age = wall - savedWall;
    if (boot == header.boot) {
        if (now < uptime) return {};
        age = std::max(age, now - uptime);
    }
    if (age >= refresh - savedWall) return {};
    base_ = origin;
    owner_ = fields.substr(0, 64);
    clients_.push_back(owner_);
    access_ = fields.substr(64, 64);
    refresh_ = fields.substr(128, 64);
    access_until_ = now + std::max(Deadline::zero(), access - savedWall - age);
    refresh_until_ = now + (refresh - savedWall - age);
    return base_ + "/mcp";
}
#endif

bool ClaudeAuthorization::valid_origin(View host, View origin) const {
    if (host.ends_with(":443")) host.remove_suffix(4);
    return !base_.empty() && host == View(base_).substr(8) && (origin.empty() || origin == base_);
}

bool ClaudeAuthorization::accepts(View bearer) const {
    return elapsed() < access_until_ && equal_secret(bearer, access_);
}

std::string ClaudeAuthorization::challenge() const {
    return "WWW-Authenticate: Bearer resource_metadata=\"" + base_ +
           "/.well-known/oauth-protected-resource/mcp\", scope=\"rx.read\"\r\n";
}

WebReply ClaudeAuthorization::registration(View body) {
    using Document = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;
    Document doc(yyjson_read(body.data(), body.size(), 0), yyjson_doc_free);
    auto* root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
    const auto string = [](yyjson_val* item) -> View {
        return yyjson_is_str(item) ? View(yyjson_get_str(item), yyjson_get_len(item)) : View{};
    };
    if (!yyjson_is_obj(root)) return error("invalid_client_metadata");
    std::set<View> keys;
    size_t i, count;
    yyjson_val *key, *value;
    yyjson_obj_foreach(root, i, count, key, value) {
        if (!keys.insert(string(key)).second) return error("invalid_client_metadata");
    }
    auto* urls = yyjson_obj_get(root, "redirect_uris");
    if (yyjson_arr_size(urls) != 1 || string(yyjson_arr_get_first(urls)) != callback)
        return error("invalid_redirect_uri");
    auto* method = yyjson_obj_get(root, "token_endpoint_auth_method");
    if (method && string(method) != "none") return error("invalid_client_metadata");
    // Only Claude's hosted public client. No user-supplied URL is ever fetched.
    auto id = new_http_token();
    if (id.empty()) return error("server_error", "503 Service Unavailable");
    if (clients_.size() >= 32) clients_.pop_front();
    clients_.push_back(id);
    return {"201 Created", "{\"client_id\":\"" + id + "\",\"redirect_uris\":[\"" + std::string(callback) +
            R"("],"grant_types":["authorization_code","refresh_token"],"response_types":["code"],"token_endpoint_auth_method":"none","scope":"rx.read"})", {}};
}

WebReply ClaudeAuthorization::authorize(Fields& params) {
    if (std::find(clients_.begin(), clients_.end(), params["client_id"]) == clients_.end() ||
        params["redirect_uri"] != callback || params["response_type"] != "code" || params["state"].empty() ||
        params["state"].size() > 2048 || params["code_challenge_method"] != "S256" ||
        params["code_challenge"].size() != 43 || params["code_challenge"].find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
        return error();
    if (pin().empty()) return page({}, {}, "<p>代碼已使用或過期。請在 NBeeTV 重新產生代碼，再從 Claude 連線。</p>");
    auto request = new_http_token(), cookie = new_http_token();
    if (request.empty() || cookie.empty()) return error("server_error", "503 Service Unavailable");
    const auto now = elapsed();
    std::erase_if(pending_, [now](const auto& p) { return now >= p.second.expires; });
    if (pending_.size() >= 32) pending_.erase(pending_.begin());
    pending_.emplace(request, Grant{params["client_id"], params["code_challenge"], params["state"], cookie, pin_until_, next_days_});
    return page(request, cookie, {}, next_days_, cache_minutes_);
}

WebReply ClaudeAuthorization::confirm(Fields& params, const WebRequest& request) {
    const auto it = pending_.find(params["request"]);
    if (request.origin != base_ || it == pending_.end() || !has_cookie(request.cookie, it->second.cookie))
        return error("access_denied", "403 Forbidden");
    if (pin().empty() || elapsed() >= it->second.expires)
        return page({}, {}, "<p>代碼已過期。請在 NBeeTV 重新產生代碼。</p>");
    if (!equal_secret(params["pin"], pin_)) {
        if (--remaining_ == 0) {
            pin_.clear();
            pending_.clear();
            return page({}, {}, "<p>請在 NBeeTV 重新產生代碼，再從 Claude 連線。</p>");
        }
        return page(it->first, it->second.cookie, "<p role=\"alert\">代碼不符，請核對 NBeeTV 顯示的代碼。</p>", it->second.days, cache_minutes_);
    }
    grant_code_ = new_http_token();
    if (grant_code_.empty()) return error("server_error", "503 Service Unavailable");
    grant_ = std::move(it->second);
    grant_.expires = elapsed() + 60s;
    pin_.clear();
    pending_.clear();
    return {"303 See Other", {}, "Location: " + std::string(callback) + "?code=" + grant_code_ +
            "&state=" + encode(grant_.state) + "&iss=" + encode(base_) +
            "\r\nSet-Cookie: " + std::string(cookieName) + "; Secure; HttpOnly; Path=/; SameSite=Lax; Max-Age=0\r\n"
            "Referrer-Policy: no-referrer\r\n"};
}

WebReply ClaudeAuthorization::token(Fields& params) {
    const auto now = elapsed();
    const bool refresh = params["grant_type"] == "refresh_token";
    if (refresh) {
        // Claude may refresh five minutes early. Do not issue another
        // already-due token at the end of the absolute authorization window.
        if (!connected() || now + 5min >= refresh_until_ ||
            !equal_secret(params["refresh_token"], refresh_) || params["client_id"] != owner_)
            return error("invalid_grant");
    } else {
        if (params["grant_type"] != "authorization_code") return error("unsupported_grant_type");
        if (!equal_secret(params["code"], grant_code_)) return error("invalid_grant");
        grant_code_.clear();
        if (now >= grant_.expires || params["redirect_uri"] != callback || params["client_id"] != grant_.client ||
            !equal_secret(pkce(params["code_verifier"]), grant_.challenge)) return error("invalid_grant");
    }
    auto access = new_http_token(), next = new_http_token();
    if (access.empty() || next.empty()) return error("server_error", "503 Service Unavailable");
    if (!refresh) {
        owner_ = grant_.client;
        refresh_until_ = now + grant_.days * 24h;
        grant_ = {};
    }
    access_ = std::move(access);
    refresh_ = std::move(next);
    access_until_ = std::min(refresh_until_, now + 1h);
    const auto lifetime = std::chrono::duration_cast<std::chrono::seconds>(access_until_ - now).count();
    return {"200 OK", "{\"access_token\":\"" + access_ + "\",\"refresh_token\":\"" + refresh_ +
            "\",\"token_type\":\"Bearer\",\"scope\":\"rx.read\",\"expires_in\":" + std::to_string(lifetime) + "}", {}};
}

WebReply ClaudeAuthorization::handle(const WebRequest& request, View body) {
    if (base_.empty()) return error("access_denied", "403 Forbidden");
    const View target = request.target;
    Fields params;
    if (request.method == "GET") {
        if (target == "/.well-known/oauth-protected-resource/mcp" || target == "/.well-known/oauth-protected-resource") {
            return {"200 OK", "{\"resource\":\"" + base_ + "/mcp\",\"authorization_servers\":[\"" + base_ +
                    R"("],"bearer_methods_supported":["header"],"scopes_supported":["rx.read"]})", {}};
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return {"200 OK", "{\"issuer\":\"" + base_ + "\",\"authorization_endpoint\":\"" + base_ +
                    "/authorize\",\"registration_endpoint\":\"" + base_ + "/register\",\"token_endpoint\":\"" + base_ +
                    R"(/token","response_types_supported":["code"],"grant_types_supported":["authorization_code","refresh_token"],)"
                    R"("token_endpoint_auth_methods_supported":["none"],"code_challenge_methods_supported":["S256"],)"
                    R"("scopes_supported":["rx.read"],"authorization_response_iss_parameter_supported":true})", {}};
        }
        if (!target.starts_with("/authorize?")) return error("not_found", "404 Not Found");
        if (!form(target.substr(sizeof("/authorize?") - 1), params)) return error();
    } else if (request.method == "POST") {
        if (target == "/register") return registration(body);
        if (target != "/authorize" && target != "/token") return error("not_found", "404 Not Found");
        if (!form(body, params)) return error();
        if (target == "/authorize") return confirm(params, request);
    } else return error("invalid_request", "405 Method Not Allowed");
    // A single dedicated issuer with only one resource. Older clients omit
    // resource. An explicit resource must identify this exact MCP endpoint.
    if (params.contains("resource") && params["resource"] != base_ + "/mcp") return error("invalid_target");
    if (params.contains("scope") && params["scope"] != "rx.read" && !params["scope"].empty()) return error("invalid_scope");
    if (params.contains("client_secret") || params.contains("request_uri") || params.contains("request")) return error();
    return request.method == "GET" ? authorize(params) : token(params);
}

} // namespace nbtv::mcp
