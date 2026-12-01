#include "update.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "i18n.hpp"
#include "nbtv/nbtv.h"
#ifdef _WIN32
#include <windows.h>
#endif

namespace nbtvgui::updates {
namespace fs = std::filesystem;
namespace {
const std::string repository = "https://github.com/pepefrog1234/NBeeTv";
using Clock = std::chrono::steady_clock;
using Version = std::array<unsigned, 3>;

std::optional<Version> parse(const std::string& text) {
    Version result{};
    const char* p = text.data();
    const char* end = p + text.size();
    for (unsigned i = 0; i < result.size(); ++i) {
        if (i && (p == end || *p++ != '.'))
            return {};
        const auto [next, ec] = std::from_chars(p, end, result[i]);
        if (ec != std::errc{} || (next - p > 1 && *p == '0'))
            return {};
        p = next;
    }
    if (p != end)
        return {};
    return result;
}

fs::path native_path(std::string_view text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}

std::string utf8(const fs::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

bool is_hash(const std::string& value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

std::string lower_hash(std::string value) {
    for (char& ch : value)
        if (ch >= 'A' && ch <= 'F')
            ch += 'a' - 'A';
    return value;
}

std::string read_text(const fs::path& path, std::uintmax_t maximum) {
    if (!fs::is_regular_file(path) || fs::file_size(path) > maximum)
        throw std::runtime_error("Invalid file: " + utf8(path.filename()));
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_text(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
    out.close();
    if (!out)
        throw std::runtime_error("Cannot save " + utf8(path.filename()));
}

struct Temporary {
    fs::path path;
    explicit Temporary(const fs::path& root) {
        fs::create_directories(root);
        std::random_device random;
        do {
            path = root / (".tmp-" + std::to_string(random()) + "-" + std::to_string(random()));
        } while (!fs::create_directory(path));
    }
    ~Temporary() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct MissingTool : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string find_tool(const char* name) {
#ifdef _WIN32
    wchar_t directory[MAX_PATH];
    const auto length = GetSystemDirectoryW(directory, MAX_PATH);
    if (length && length < MAX_PATH) {
        const fs::path path = fs::path(directory) / (std::string(name) + ".exe");
        if (fs::is_regular_file(path))
            return utf8(path);
    }
#else
    for (const auto* dir : {"/usr/bin", "/bin"}) {
        const fs::path path = fs::path(dir) / name;
        if (fs::is_regular_file(path))
            return utf8(path);
    }
#endif
    return {};
}

std::string system_tool(const char* name) {
    const auto path = find_tool(name);
    if (path.empty())
        throw MissingTool(name);
    return path;
}

SDL_Process* spawn(const std::vector<std::string>& args, SDL_IOStream* output, bool detached) {
    std::vector<const char*> argv;
    for (const auto& arg : args)
        argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, argv.data());
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, detached);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER,
                          output ? SDL_PROCESS_STDIO_REDIRECT : SDL_PROCESS_STDIO_NULL);
    if (output)
        SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_POINTER, output);
    auto* child = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    return child;
}

// 工具一律用獨立參數；輸出直接寫檔，下載或解包期間可以取消，也能取得真正的結束碼。
std::string checked(std::vector<std::string> args, const fs::path& work, std::stop_token stop, int timeout) {
    const fs::path log = work / "tool-output";
    auto* output = SDL_IOFromFile(utf8(log).c_str(), "wb");
    if (!output)
        throw std::runtime_error("Cannot write updater cache");
#ifdef _WIN32
    // curl、tar、certutil 是主控台程式：從視窗程式照一般的方式啟動，每一個都會跳出一個黑色的主控台視窗
    // （每次啟動檢查更新時閃一下，下載安裝時閃好幾下）。用「背景」的方式啟動就不會跳。
    // 但 SDL 對背景行程一律回報結束碼 0，所以自己另外開一個把手問真正的結束碼（SDL 手上的把手還在，行程編號不會被別人拿去用）；
    // 問不到就當作失敗，不把沒做完的下載、解包當成做完了。
    auto* child = spawn(args, output, true);
    struct Handle {
        HANDLE value = nullptr;
        ~Handle() {
            if (value)
                CloseHandle(value);
        }
    } process;
    if (child) {
        const auto pid = SDL_GetNumberProperty(SDL_GetProcessProperties(child), SDL_PROP_PROCESS_PID_NUMBER, 0);
        if (pid > 0)
            process.value = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    }
#else
    auto* child = spawn(args, output, false);
#endif
    SDL_CloseIO(output);
    if (!child)
        throw std::runtime_error("Cannot start: " + args.front());
    const auto deadline = Clock::now() + std::chrono::seconds(timeout);
    int status = -1;
    while (!SDL_WaitProcess(child, false, &status)) {
        if (stop.stop_requested() || Clock::now() >= deadline) {
            SDL_KillProcess(child, true);
            SDL_WaitProcess(child, true, nullptr);
            SDL_DestroyProcess(child);
            throw std::runtime_error(stop.stop_requested() ? "Cancelled" : "Timed out: " + args.front());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
#ifdef _WIN32
    DWORD code = 0;
    status = process.value && GetExitCodeProcess(process.value, &code) ? static_cast<int>(code) : -1;
#endif
    SDL_DestroyProcess(child);
    if (status != 0)
        throw std::runtime_error(utf8(native_path(args.front()).filename()) + " (exit " + std::to_string(status) + ")");
    return read_text(log, 2 * 1024 * 1024);
}

std::string null_file() {
#ifdef _WIN32
    return "NUL";
#else
    return "/dev/null";
#endif
}

// Inspect one HTTPS response. Redirects are deliberately followed by the caller.
std::string response(const std::string& url, const fs::path& output, const fs::path& work, std::stop_token stop,
                     std::uintmax_t maximum, bool head) {
    const auto curl = find_tool("curl");
    if (!curl.empty()) {
        std::vector<std::string> args{curl,
                                      "-q",
                                      "-fsS",
                                      "--proto",
                                      "=https",
                                      "--connect-timeout",
                                      "10",
                                      "--max-time",
                                      head ? "15" : "900",
                                      "--max-filesize",
                                      std::to_string(maximum)};
        if (head)
            args.push_back("-I");
        args.insert(args.end(), {"-o", head ? null_file() : utf8(output), "-w", "%{response_code} %{redirect_url}", url});
        return checked(args, work, stop, head ? 20 : 910);
    }
#ifdef __linux__
    const auto python = find_tool("python3");
    if (python.empty())
        throw MissingTool("curl / python3");
    // Minimal Linux installs often include Python without curl. Its default TLS validation stays enabled.
    constexpr char fetch[] = R"PY(import sys
from urllib import error, parse, request
class NoRedirect(request.HTTPRedirectHandler):
    def redirect_request(self, *args):
        return None
url, dest, limit, method = sys.argv[1:]
opener = request.build_opener(NoRedirect())
try:
    reply = opener.open(request.Request(url, method=method), timeout=20)
except error.HTTPError as exc:
    reply = exc
with reply:
    location = reply.headers.get("Location", "")
    if reply.status == 200 and method == "GET":
        size = 0
        with open(dest, "wb") as output:
            while chunk := reply.read(65536):
                size += len(chunk)
                if size > int(limit):
                    raise ValueError("Response too large")
                output.write(chunk)
    print(f"{reply.status} {parse.urljoin(url, location) if location else ''}", end="")
)PY";
    return checked({python, "-I", "-c", fetch, url, utf8(output), std::to_string(maximum), head ? "HEAD" : "GET"}, work, stop,
                   head ? 25 : 910);
#else
    throw MissingTool("curl");
#endif
}

std::string latest(const fs::path& work, std::stop_token stop) {
    const auto result = response(repository + "/releases/latest", {}, work, stop, 1024 * 1024, true);
    if (!result.starts_with("302 ") && !result.starts_with("301 ") && !result.starts_with("307 ") && !result.starts_with("308 "))
        throw std::runtime_error("Unexpected stable release response");
    const auto location = result.substr(4);
    const auto prefix = repository + "/releases/tag/v";
    if (!location.starts_with(prefix) || !parse(location.substr(prefix.size())))
        throw std::runtime_error("Invalid stable release tag");
    return location.substr(prefix.size());
}

// 逐次檢查重新導向後的主機，下載來源限於固定版本的官方資產與 GitHub 的發行 CDN。
void download(std::string url, const fs::path& path, const fs::path& work, std::stop_token stop, std::uintmax_t maximum) {
    for (int i = 0; i < 4 && official_asset_url(url); ++i) {
        const auto result = response(url, path, work, stop, maximum, false);
        if (result == "200 " && fs::is_regular_file(path) && fs::file_size(path) > 0 && fs::file_size(path) <= maximum)
            return;
        if (result.size() < 5 || result[0] != '3' || result[3] != ' ')
            break;
        url = result.substr(4);
    }
    throw std::runtime_error("Unexpected release download response");
}

std::string digest(const fs::path& file, const fs::path& work, std::stop_token stop) {
#ifdef _WIN32
    const std::vector<std::string> args{system_tool("certutil"), "-hashfile", utf8(file), "SHA256"};
#elif defined(__APPLE__)
    const std::vector<std::string> args{system_tool("shasum"), "-a", "256", utf8(file)};
#else
    const std::vector<std::string> args{system_tool("sha256sum"), utf8(file)};
#endif
    std::istringstream text(checked(args, work, stop, 240));
    std::string token;
    while (text >> token)
        if (is_hash(token))
            return lower_hash(token);
    throw std::runtime_error("Cannot verify SHA-256");
}

std::string package_name(const std::string& version, const std::string& target) {
    if (!parse(version) ||
        (target != "windows-x86_64" && target != "windows-arm64" && target != "linux-x86_64" && target != "linux-arm64"))
        throw std::runtime_error("Unsupported release");
    return "NBeeTv-" + version + "-" + target;
}

fs::path executable(const fs::path& directory, const std::string& target) {
    return directory / (target.starts_with("windows-") ? "nbtv-gui.exe" : "nbtv-gui");
}

bool portable_name(const std::string& name) {
    if (name.empty() || name == "." || name == ".." || name.back() == '.' ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.+") != std::string::npos)
        return false;
    std::string stem = name.substr(0, name.find('.'));
    for (char& c : stem)
        if (c >= 'a' && c <= 'z')
            c -= 32;
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL")
        return false;
    return !(stem.size() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) && stem[3] >= '0' && stem[3] <= '9');
}

using Entries = std::map<std::string, bool>; // 相對於包根目錄，true 表示目錄。
Entries archive_entries(const std::string& names, const std::string& verbose, const std::string& prefix) {
    std::istringstream n(names), v(verbose);
    Entries result;
    std::set<std::string> unique;
    std::string line, details;
    while (std::getline(n, line)) {
        if (!std::getline(v, details) || details.empty() || (details[0] != '-' && details[0] != 'd'))
            throw std::runtime_error("Unsupported archive entry");
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty() && line.back() == '/')
            line.pop_back();
        if (line == prefix && details[0] == 'd')
            continue;
        if (!line.starts_with(prefix + "/"))
            throw std::runtime_error("Wrong archive root");
        const auto name = line.substr(prefix.size() + 1);
        const auto slash = name.find('/');
        if (!portable_name(name.substr(0, slash)) ||
            (slash != std::string::npos && (name.substr(0, slash) != "models" || !portable_name(name.substr(slash + 1)))))
            throw std::runtime_error("Invalid package path");
        std::string folded = name;
        for (char& c : folded)
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
        if (!unique.insert(folded).second || name.starts_with(".") || (details[0] == 'd' && name != "models"))
            throw std::runtime_error("Unexpected package entry");
        result.emplace(name, details[0] == 'd');
    }
    if (std::getline(v, details))
        throw std::runtime_error("Inconsistent archive listing");
    return result;
}

std::string first_line(std::string value) {
    return value.substr(0, value.find_first_of("\r\n"));
}

void check_contents(const fs::path& directory, const Entries& entries, const std::string& target) {
    const bool windows = target.starts_with("windows-");
    auto required = [&](const std::string& name) {
        if (!entries.contains(name) || entries.at(name))
            throw std::runtime_error("Missing package file: " + name);
    };
    for (const std::string tool :
         {"nbtv-gui", "nbtv-tx", "nbtv-rx", "nbtv-sim", "nbtv-chan", "nbtv-learned", "nbtv-voice", "nbtv-duplex"})
        required(tool + (windows ? ".exe" : ""));
    for (const char* name : {"LICENSE", "README.md", "THIRD-PARTY-LICENSES.txt"})
        required(name);
    const bool has_model = std::any_of(entries.begin(), entries.end(), [](const auto& entry) {
        return !entry.second && entry.first.starts_with("models/") && entry.first.ends_with(".bin");
    });
    if (!has_model)
        throw std::runtime_error("Missing model weights");
    if (windows) {
        required("ffmpeg.exe");
        required("FFMPEG-LICENSE.txt");
    }
    for (const auto& [name, dir] : entries) {
        const fs::path path = directory / native_path(name);
        const auto status = fs::symlink_status(path);
        if (dir ? !fs::is_directory(status) : (!fs::is_regular_file(status) || fs::file_size(path) == 0))
            throw std::runtime_error("Incomplete release: " + name);
    }
}

} // namespace

bool official_asset_url(const std::string& url) {
    return url.starts_with(repository + "/releases/download/") ||
           url.starts_with("https://release-assets.githubusercontent.com/") ||
           url.starts_with("https://objects.githubusercontent.com/");
}

std::string platform() {
#if defined(_WIN32)
    const std::string os = "windows";
#elif defined(__linux__)
    const std::string os = "linux";
#else
    return {};
#endif
#if defined(_WIN32) || defined(__linux__)
#if defined(__aarch64__) || defined(_M_ARM64)
    return os + "-arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return os + "-x86_64";
#else
    return {};
#endif
#endif
}

fs::path store() {
    char* dir = SDL_GetPrefPath("NBeeTv", "nbtv-gui");
    if (!dir)
        throw std::runtime_error("Cannot locate the user data directory");
    fs::path path = native_path(dir) / "updates" / platform();
    SDL_free(dir);
    return path;
}

bool newer(const std::string& candidate, const std::string& current) {
    const auto a = parse(candidate), b = parse(current);
    return a && b && *a > *b;
}

std::string asset(const std::string& version, const std::string& target) {
    return package_name(version, target) + (target.starts_with("windows-") ? ".zip" : ".tar.gz");
}

std::string checksum(const std::string& manifest, const std::string& filename) {
    std::istringstream lines(manifest);
    std::string line, matched;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() < 67 || line.substr(66) != filename)
            continue;
        if (line[64] != ' ' || (line[65] != ' ' && line[65] != '*') || !is_hash(line.substr(0, 64)) || !matched.empty())
            throw std::runtime_error("Invalid SHA256SUMS entry");
        matched = lower_hash(line.substr(0, 64));
    }
    if (matched.empty())
        throw std::runtime_error("Missing SHA256SUMS entry for " + filename);
    return matched;
}

void install(const fs::path& root, const std::string& target, const std::string& version, const fs::path& archive,
             const std::string& sha, std::stop_token stop) {
    const auto prefix = package_name(version, target);
    if (!is_hash(sha))
        throw std::runtime_error("Invalid release checksum");
    Temporary temp(root);
    if (digest(archive, temp.path, stop) != lower_hash(sha))
        throw std::runtime_error("SHA-256 mismatch");
    const std::string tar = system_tool("tar"), file = utf8(archive);
    const auto names = checked({tar, "-tf", file}, temp.path, stop, 180);
    const auto verbose = checked({tar, "-tvf", file}, temp.path, stop, 180);
    const Entries entries = archive_entries(names, verbose, prefix);
    const fs::path unpack = temp.path / "unpack";
    fs::create_directory(unpack);
    checked({tar, "-xf", file, "-C", utf8(unpack)}, temp.path, stop, 300);
    const fs::path dir = unpack / prefix;
    check_contents(dir, entries, target);
    const auto gui = executable(dir, target);
    const auto report = temp.path / "version.txt";
    checked({utf8(gui), "--version", "--report", utf8(report)}, temp.path, stop, 30);
    if (first_line(read_text(report, 65536)) != "nbtv-gui " + version)
        throw std::runtime_error("Wrong executable version");
    write_text(dir / ".archive-sha256", lower_hash(sha));
    if (stop.stop_requested())
        throw std::runtime_error("Cancelled");
    std::error_code ec;
    fs::rename(dir, root / version, ec);
    if (ec) {
        // 另一個行程可能剛安裝完同一份包。保留其成果，並核對既有檔案後才採用。
        if (!fs::is_directory(root / version) || read_text(root / version / ".archive-sha256", 64) != lower_hash(sha))
            throw std::runtime_error("Cannot install version " + version);
        check_contents(root / version, entries, target);
        for (const auto& [name, is_dir] : entries) {
            if (is_dir)
                continue;
            if (fs::file_size(root / version / name) != fs::file_size(dir / name) ||
                digest(root / version / name, temp.path, stop) != digest(dir / name, temp.path, stop))
                throw std::runtime_error("Existing installation differs: " + name);
        }
    }
}

bool handoff(const fs::path& root, const std::string& target, const std::string& version, const std::vector<std::string>& args) {
    if (!parse(version))
        return false;
    const fs::path dir = root / version;
    if (!fs::is_regular_file(executable(dir, target)) || !is_hash(read_text(dir / ".archive-sha256", 64)))
        return false;
    Temporary request(root);
    write_text(request.path / "waiting", version);
    std::vector<std::string> command{utf8(executable(dir, target))};
    command.insert(command.end(), args.begin(), args.end());
    command.insert(command.end(), {"--update-handoff", utf8(request.path.filename())});
    SDL_Process* child = spawn(command, nullptr, true);
    if (!child)
        return false;
    const auto deadline = Clock::now() + std::chrono::seconds(45);
    bool ok = false;
    while (Clock::now() < deadline) {
        if (fs::is_regular_file(request.path / "ready")) {
            ok = true;
            break;
        }
        if (SDL_WaitProcess(child, false, nullptr))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!ok) {
        // 與新版的 rename 競爭同一個 waiting 檔。逾時後才上線的子行程會自行關閉。
        std::error_code ec;
        fs::remove(request.path / "waiting", ec);
        ok = fs::is_regular_file(request.path / "ready");
    }
    SDL_DestroyProcess(child);
    return ok;
}

bool acknowledge(const std::string& token) {
    if (!token.starts_with(".tmp-") || token.size() > 48 || token.substr(5).find_first_not_of("0123456789-") != std::string::npos)
        return false;
    try {
        const auto root = store(), request = root / token;
        const std::string current = nbtv_version_string();
        if (!parse(current) || read_text(request / "waiting", 40) != current)
            return false;
        const char* base = SDL_GetBasePath();
        if (!base || !fs::equivalent(native_path(base), root / current))
            return false;
        fs::rename(request / "waiting", request / "ready");
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool redirect(const std::vector<std::string>& args) {
    if (platform().empty())
        return false;
    try {
        const auto root = store();
        if (!fs::is_directory(root))
            return false;
        std::vector<std::string> candidates;
        for (const auto& dir : fs::directory_iterator(root)) {
            const auto version = utf8(dir.path().filename());
            if (newer(version, nbtv_version_string()) && fs::is_regular_file(dir.path() / ".active"))
                candidates.push_back(version);
        }
        std::sort(candidates.begin(), candidates.end(), newer);
        for (const auto& candidate : candidates) {
            try {
                if (handoff(root, platform(), candidate, args))
                    return true;
            } catch (const std::exception&) { /* 保留原本的啟動路徑，也可採用上一份驗證過的版本。 */
            }
        }
    } catch (const std::exception&) {
    }
    return false;
}

bool activate(const std::string& version, const std::vector<std::string>& args) {
    try {
        const auto root = store();
        Temporary marker(root);
        write_text(marker.path / "active", version);
        if (!handoff(root, platform(), version, args))
            return false;
        // 新版已能開出視窗，原始路徑下次才接到這一版。安裝不同版本的行程各寫自己的標記。
        std::error_code ec;
        fs::rename(marker.path / "active", root / version / ".active", ec);
        // The new GUI is already running. A read-only store can prevent future redirects,
        // but must never cause a second copy to open alongside it.
        if (ec && !fs::is_regular_file(root / version / ".active", ec))
            SDL_Log("Cannot save updater activation marker");
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

Check::~Check() {
    stop_.request_stop();
    if (task_.valid())
        task_.wait();
}

void Check::start(const std::string& version, bool manual) {
    if (platform().empty())
        return;
    manual_ = manual_ || manual;
    if (phase_ != Phase::off)
        return;
    version_ = version;
    next_check_ = Clock::now() + std::chrono::hours(24);
    phase_ = Phase::checking;
    task_ = std::async(std::launch::async, [stop = stop_.get_token()] {
        Temporary work(store());
        return latest(work.path, stop);
    });
}

bool Check::tick(bool idle, std::optional<bool> choice, std::optional<std::string>& notice) {
    if (phase_ == Phase::off && !version_.empty() && Clock::now() >= next_check_)
        start(version_);
    if (task_.valid() && task_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try {
            ready_ = task_.get();
            if (phase_ == Phase::checking) {
                phase_ = newer(ready_, version_) ? Phase::offer : Phase::off;
                if (manual_ && phase_ == Phase::off)
                    notice = L("目前已是最新正式版本。");
                manual_ = false;
            } else {
                phase_ = Phase::ready;
                if (!idle)
                    notice = L("更新已就緒，收發工作結束後會自動重新開啟 App。");
            }
        } catch (const MissingTool& e) {
            if (manual_ || phase_ == Phase::downloading)
                notice = LF("需要系統工具 %@ 才能更新。安裝後請再檢查一次。", {e.what()});
            phase_ = Phase::off;
            manual_ = false;
        } catch (const std::exception& e) {
            if (manual_ || phase_ == Phase::downloading)
                notice = LF("更新未完成：%@", {e.what()});
            phase_ = Phase::off;
            manual_ = false;
        }
    }
    if (!idle)
        return false;
    if (phase_ == Phase::offer && choice.has_value()) {
        phase_ = Phase::off;
        // Defer the next automatic offer a full day from the user’s decision, even on long-running stations.
        next_check_ = Clock::now() + std::chrono::hours(24);
        if (*choice) {
            phase_ = Phase::downloading;
            notice = L("正在下載並驗證更新…");
            task_ = std::async(std::launch::async, [version = ready_, stop = stop_.get_token()] {
                const auto root = store();
                Temporary work(root);
                const auto file = asset(version, platform());
                const auto base = repository + "/releases/download/v" + version + "/";
                download(base + "SHA256SUMS.txt", work.path / "sums", work.path, stop, 1024 * 1024);
                const auto expected = checksum(read_text(work.path / "sums", 1024 * 1024), file);
                download(base + file, work.path / file, work.path, stop, 1024ULL * 1024 * 1024);
                install(root, platform(), version, work.path / file, expected, stop);
                return version;
            });
        }
    }
    return phase_ == Phase::ready;
}
} // namespace nbtvgui::updates
