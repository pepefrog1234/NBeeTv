// nbtv-gui：Windows 與 Linux 的桌面 app。
//   nbtv-gui                            開視窗
//   nbtv-gui --demo                     開視窗，裡面是示範資料，不碰任何裝置（看版面用）
//   nbtv-gui --selftest [--only 名稱]     不開視窗、不碰任何裝置，逐項檢查（有失敗的項目時結束碼是 1）
//   nbtv-gui --snapshot 目錄 [--lang 語言]  不開視窗、不碰任何裝置，把幾張版面各算成一張 PNG（--lang all：五種語言都算）
//   nbtv-gui --version
// 可以一起用的：
//   --settings 檔案      設定存在這個檔案（預設在系統給這個 app 的設定目錄裡）
//   --report 檔案        --selftest、--snapshot 印的內容也寫一份進這個檔案
//                        開視窗時沒有給的話，啟動的經過會寫進設定檔旁邊的 nbtv-gui.log（每次啟動從頭寫），
//                        有人回報「開不起來」的時候請他附上這個檔案
//   --quit-after 秒數    開視窗之後過這麼久自己結束（檢查「開得起來」用）
// 給自己用的：
//   nbtv-gui --ptt-watchdog 主機 連接埠 行程   見 ptt.hpp 的 start_ptt_watchdog
//   nbtv-gui --hold-ptt rigctld 主機 連接埠 ｜ --hold-ptt cat 型號   按下 PTT 之後停著不動（自我測試把它強制結束，
//                                        看看門的程序有沒有放開）；見 ptt.hpp 的 ptt_hold_main
//   nbtv-gui --sleep 秒數                什麼都不做，過幾秒結束（自我測試拿它當「別的行程」）
//   nbtv-gui --read-image 圖片檔 [輸出.png]  照「圖片序列」讀圖的方式把一張圖讀進來（照記載的方向轉正、縮小），印出大小；
//                                        有給輸出檔就把讀進來的樣子存成 PNG。用來看某一張真的相片這個程式讀成什麼樣子
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "app.hpp"
#include "core_bridge.hpp"
#include "i18n.hpp"
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "log.hpp"
#include "net.hpp"
#include "png.hpp"
#include "ptt.hpp"
#include "receive_mcp.h"
#include "selftest.hpp"
#include "snapshot.hpp"
#include "startup.hpp"
#include "stb_image.h"
#include "tasks.hpp"
#include "ui.hpp"
#include "update.hpp"

#if defined(_WIN32)
#include <windows.h>
#include <commctrl.h>
#include <wtsapi32.h>
#elif defined(__linux__)
#include <cerrno>
#include <dlfcn.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#endif

namespace nbtvgui::app_icon {
struct EmbeddedPng {
    const unsigned char* data;
    unsigned long size;
};
extern const EmbeddedPng kIcons[];
extern const int kIconCount;
}  // namespace nbtvgui::app_icon

namespace {

using namespace nbtvgui;

/// 把內嵌的多解析度 PNG（256、64、32）解成 RGBA 表面交給視窗（Linux 工作列／視窗標題與 Windows 執行期共用）。
void apply_window_icon(SDL_Window* window) {
    if (window == nullptr || app_icon::kIconCount <= 0) return;
    std::vector<unsigned char*> buffers;
    std::vector<SDL_Surface*> surfaces;
    for (int i = 0; i < app_icon::kIconCount; ++i) {
        int w = 0, h = 0, channels = 0;
        unsigned char* pixels = stbi_load_from_memory(app_icon::kIcons[i].data, static_cast<int>(app_icon::kIcons[i].size), &w, &h, &channels, 4);
        if (pixels == nullptr || w <= 0 || h <= 0) {
            if (pixels != nullptr) stbi_image_free(pixels);
            continue;
        }
        SDL_Surface* surface = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_RGBA32, pixels, w * 4);
        if (surface == nullptr) {
            stbi_image_free(pixels);
            continue;
        }
        buffers.push_back(pixels);
        surfaces.push_back(surface);
    }
    if (!surfaces.empty()) {
        for (std::size_t i = 1; i < surfaces.size(); ++i) SDL_AddSurfaceAlternateImage(surfaces[0], surfaces[i]);
        SDL_SetWindowIcon(window, surfaces[0]);
    }
    for (std::size_t i = surfaces.size(); i-- > 0;) SDL_DestroySurface(surfaces[i]);
    for (unsigned char* pixels : buffers) stbi_image_free(pixels);
}

struct Options {
    enum class Mode { window, selftest, snapshot, version, help };
    Mode mode = Mode::window;
    bool demo = false;
    std::string only;
    std::string snapshot_directory;
    std::string language;
    std::string settings_path;
    std::string work_directory;
    std::string update_handoff;
    std::optional<double> quit_after;
};

#if defined(_WIN32)
/// 視窗程式預設沒有主控台。從命令列啟動、輸出又沒有導到別的地方時，接到那個命令列視窗上，--help、--selftest 印的東西才看得到。
void attach_parent_console() {
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out != nullptr && out != INVALID_HANDLE_VALUE) return;   // 已經導到檔案或管線
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
    std::FILE* ignored = nullptr;
    freopen_s(&ignored, "CONOUT$", "w", stdout);
    freopen_s(&ignored, "CONOUT$", "w", stderr);
}
#endif

void print_help() {
    log::line("nbtv-gui：短波 NBTV 的桌面 app（Windows、Linux）");
    log::line("  nbtv-gui                             開視窗");
    log::line("  nbtv-gui --demo                      開視窗，裡面是示範資料，不碰任何裝置");
    log::line("  nbtv-gui --mcp                       透過標準輸入輸出連線到已開啟 MCP 的本機桌面程式");
    log::line("  nbtv-gui --selftest [--only 名稱]      不開視窗、不碰任何裝置，逐項檢查");
    log::line("  nbtv-gui --snapshot 目錄 [--lang 語言]   把幾張版面各算成一張 PNG（語言：zh-Hant、zh-Hans、ja、es、en、all）");
    log::line("  nbtv-gui --version");
    log::line("  共用的選項：--settings 檔案、--report 檔案、--quit-after 秒數");
}

/// 介面要放大幾倍（以視窗的座標為單位）：Windows、X11 上視窗的座標就是像素，高解析度的螢幕要自己放大；
/// macOS、Wayland 上視窗的座標是「點」，系統已經放大過了，這裡是 1。
float window_scale(SDL_Window* window) {
    const float display = SDL_GetWindowDisplayScale(window), density = SDL_GetWindowPixelDensity(window);
    if (display <= 0 || density <= 0) return 1.0f;
    return std::clamp(display / density, 0.75f, 4.0f);
}

/// 這個語言要中文、日文的字型才顯示得出來
bool needs_cjk(const std::string& language) { return language == "zh-Hant" || language == "zh-Hans" || language == "ja"; }

// 開啟設定或還原通知時開始監聽本機工作階段。原生回呼只立旗標，主執行緒處理取消。
struct MuseSession {
    std::atomic<bool> interrupted{false};
#if defined(_WIN32)
    HWND window = nullptr;
    static LRESULT CALLBACK handle(HWND hwnd, UINT message, WPARAM kind, LPARAM data, UINT_PTR, DWORD_PTR self) {
        if (message == WM_WTSSESSION_CHANGE && (kind == WTS_CONSOLE_DISCONNECT || kind == WTS_REMOTE_DISCONNECT ||
                                               kind == WTS_SESSION_LOCK || kind == WTS_SESSION_LOGOFF)) {
            reinterpret_cast<MuseSession*>(self)->interrupted = true;
        }
        return DefSubclassProc(hwnd, message, kind, data);
    }
    explicit MuseSession(SDL_Window* sdl) {
        HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(sdl), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
        if (!hwnd || !SetWindowSubclass(hwnd, handle, 1, reinterpret_cast<DWORD_PTR>(this))) return;
        if (WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION)) window = hwnd;
        else RemoveWindowSubclass(hwnd, handle, 1);
    }
    ~MuseSession() {
        if (window) {
            WTSUnRegisterSessionNotification(window);
            RemoveWindowSubclass(window, handle, 1);
        }
    }
#elif defined(__linux__)
    // logind 的監聽描述符由系統事件喚醒，沒有定時查詢。未安裝 systemd 時保留 SDL 的背景事件。
    struct Monitor;
    void* lib = nullptr;
    Monitor* monitor = nullptr;
    Monitor* (*release)(Monitor*) = nullptr;
    int stop = -1;
    std::thread watcher;
    explicit MuseSession(SDL_Window*) {
        lib = dlopen("libsystemd.so.0", RTLD_LOCAL | RTLD_NOW);
        if (!lib) return;
        const auto create = reinterpret_cast<int (*)(const char*, Monitor**)>(dlsym(lib, "sd_login_monitor_new"));
        release = reinterpret_cast<Monitor* (*)(Monitor*)>(dlsym(lib, "sd_login_monitor_unref"));
        const auto get_fd = reinterpret_cast<int (*)(Monitor*)>(dlsym(lib, "sd_login_monitor_get_fd"));
        const auto flush = reinterpret_cast<int (*)(Monitor*)>(dlsym(lib, "sd_login_monitor_flush"));
        const auto active = reinterpret_cast<int (*)(const char*)>(dlsym(lib, "sd_session_is_active"));
        if (!create || !release || !get_fd || !flush || !active || create("session", &monitor) < 0) return;
        const int fd = get_fd(monitor);
        const char* name = std::getenv("XDG_SESSION_ID");
        if (fd < 0 || active(name) < 0) return;
        stop = eventfd(0, EFD_CLOEXEC);
        if (stop < 0) return;
        watcher = std::thread([this, fd, active, flush, id = std::string(name ? name : "")] {
            pollfd fds[]{{fd, POLLIN, 0}, {stop, POLLIN, 0}};
            for (;;) {
                if (poll(fds, 2, -1) < 0) {
                    if (errno == EINTR) continue;
                    return;
                }
                if (fds[1].revents || !(fds[0].revents & POLLIN) || flush(monitor) < 0) return;
                if (active(id.empty() ? nullptr : id.c_str()) <= 0) interrupted = true;
            }
        });
    }
    ~MuseSession() {
        if (watcher.joinable()) {
            while (eventfd_write(stop, 1) < 0 && errno == EINTR) {}
            watcher.join();
        }
        if (stop >= 0) close(stop);
        if (monitor) release(monitor);
        if (lib) dlclose(lib);
    }
#else
    explicit MuseSession(SDL_Window*) {}
#endif
};

struct Loop {
    Options options;
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    std::unique_ptr<App> app;
    std::unique_ptr<UI> ui;
    std::optional<MuseSession> muse_session;
    float scale = 1.0f;
    std::string applied_language;   // 設定裡的語言上次看到的值（空字串：跟著系統）
    bool language_fallback = false; // 找不到中文、日文的字型，介面改用英文
    bool running = true;
    bool pumping = false;           // 正在等事件（視窗被拖著改大小時，系統會卡在這裡面）
    bool stepping = false;
    double started = 0;
    double last_input = 0;
    double last_save = 0;
    long frames = 0;
    std::vector<std::string> dropped;   // 拖進視窗、還沒處理的檔案（一次拖好幾個時要先收齊）
    double dropped_at = 0;              // 最近一個是什麼時候收到的

    /// 照設定（或系統）的語言設定介面的語言、載入字型。
    void apply_language() {
        applied_language = app->settings.language;
        std::string language = applied_language.empty() ? i18n::system_language() : applied_language;
        i18n::use(language);
        ui->load_fonts();
        language_fallback = false;
        if (needs_cjk(language) && !ui->has_cjk_fonts()) {
            // 這台電腦上找不到中文、日文的字型：照原來的語言畫會整片都是方框，改用英文
            i18n::use("en");
            ui->load_fonts();
            language_fallback = true;
            app->notice = L("找不到中文、日文的字型，介面改用英文顯示（可以安裝 Noto Sans CJK 這類字型）");
        }
    }

    /// 做一圈：把別的執行緒交回來的事做完、推進收發的流程、畫一格。
    void step() {
        if (stepping) return;
        stepping = true;
        if (!muse_session && app->muse.opened()) muse_session.emplace(window);
        if (muse_session && muse_session->interrupted.exchange(false)) ui->suspend_muse();
        const double now = uptime_seconds();
        MainQueue::shared().drain();
        app->tick();
        if (app->settings.language != applied_language) apply_language();
        if (now - last_save > 1.0) {
            last_save = now;
            app->settings.save();
        }
        const float current_scale = window_scale(window);
        if (std::fabs(current_scale - scale) > 0.01f) {
            scale = current_scale;
            ui->set_scale(scale);
        }
        if ((SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) == 0) {
            ImGui_ImplSDLRenderer3_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();
            const ImGuiIO& io = ImGui::GetIO();
            ui->draw(io.DisplaySize.x, io.DisplaySize.y);
            ImGui::Render();
            // 高解析度的螢幕（macOS、Wayland）：一點是好幾個像素，繪圖的後端不會自己放大
            SDL_SetRenderScale(renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
            SDL_SetRenderDrawColor(renderer, 0x12, 0x15, 0x1A, 255);
            SDL_RenderClear(renderer);
            ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
            SDL_RenderPresent(renderer);
            ++frames;
        }
        stepping = false;
    }
};

/// 視窗被拖著移動、改大小的時候，有些系統（Windows、macOS）會把主執行緒卡在它自己的迴圈裡，直到放開滑鼠才回來；
/// 這段時間 SDL 會用「視窗要重畫」的事件通知這裡。照樣做一圈：畫面跟著更新，更重要的是發射中的排程不能停。
bool SDLCALL expose_watch(void* userdata, SDL_Event* event) {
    Loop* loop = static_cast<Loop*>(userdata);
    if (event->type == SDL_EVENT_WINDOW_EXPOSED && loop->pumping && SDL_IsMainThread()) loop->step();
    return true;
}

/// 開視窗的時候啟動的經過寫進紀錄檔（見 default_log_path）：每一步開始之前先寫一行，前面是啟動到現在過了幾秒。
/// 卡在哪一步、哪一步特別久，看最後幾行就知道。
/// step 是這一步的代號（video、models、audio、camera、settings、window、ui、start）。開發與 CI 用：環境變數 NBTV_FAIL_AT
/// 設成某個代號，啟動到那一步時故意丟出例外；Windows 上寫成「crash:代號」是故意當掉。用來檢查「出了錯會留下紀錄、不會卡住」。
void stage(const std::string& text, const char* step = nullptr) {
    static const double started = uptime_seconds();
    char stamp[32];
    std::snprintf(stamp, sizeof stamp, "[%7.2f] ", uptime_seconds() - started);
    log::line(stamp + text);
    const char* fail = std::getenv("NBTV_FAIL_AT");
    if (step == nullptr || fail == nullptr) return;
    if (std::string(fail) == step) throw std::runtime_error(std::string("NBTV_FAIL_AT ") + step);
#if defined(_WIN32)
    if (std::string(fail) == std::string("crash:") + step) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);   // 故意的：不要跳系統的「已停止運作」
        RaiseException(EXCEPTION_ILLEGAL_INSTRUCTION, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    }
#endif
}

/// 已經開始碰音訊裝置與 PTT 了。之後出了錯只寫紀錄檔、不再跳訊息，而且要立刻結束行程：訊息開著的時候行程還活著，
/// 序列埠也還開著、看門程序手上的管線也還沒斷——萬一 PTT 正按著，電台會一直發射到有人按掉那個訊息為止。
/// PTT 靠的是「行程一結束」：序列埠的 RTS／DTR 由系統在關埠時放掉，CAT 與 rigctld 的由看門的程序送「T 0」（見 ptt.hpp）。
bool devices_started = false;
/// 自動檢查（--quit-after）：沒有人按訊息，出了錯只寫紀錄檔、照結束碼回報，不能停在訊息上。
bool unattended = false;
/// 關視窗之後，電台收好、設定存好了，剩下的收尾最多等這麼多秒（見 ExitDeadline）。平常不到一秒就做完。
constexpr double kExitSeconds = 6.0;

/// 程式出了它自己處理不了的錯（沒有人接的例外、當掉）：寫進紀錄檔；還沒碰裝置的話再跳一個訊息說一聲。
/// 不然視窗只是突然不見（或根本沒出現），回報的人說不出發生了什麼事。
void report_crash(const std::string& what) {
    log::line("nbtv-gui：出錯，無法繼續：" + what);
    if (devices_started || unattended) return;
    std::string text = LF("程式發生錯誤，無法繼續：%@", {what});
    if (!log::report_path().empty()) text += "\n\n" + LF("紀錄檔：%@", {log::report_path()});
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, window_title().c_str(), text.c_str(), nullptr);
}

#if defined(_WIN32)
/// Windows 的版本（紀錄檔用）：登錄檔裡的名稱與組建編號，例如「Windows 10 Pro，組建 19045.5247（22H2）」。
/// Windows 11 在這裡的名稱也寫 Windows 10，要看組建編號（22000 以上是 11）。查不到時是空字串。
std::string windows_build() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ, &key) != ERROR_SUCCESS) return {};
    const auto text = [&](const wchar_t* name) -> std::string {
        wchar_t value[128] = {};
        DWORD size = sizeof value - sizeof(wchar_t), type = 0;
        if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(value), &size) != ERROR_SUCCESS || type != REG_SZ) return {};
        char utf8[400] = {};
        WideCharToMultiByte(CP_UTF8, 0, value, -1, utf8, static_cast<int>(sizeof utf8) - 1, nullptr, nullptr);
        return utf8;
    };
    std::string result = text(L"ProductName");
    const std::string build = text(L"CurrentBuildNumber"), display = text(L"DisplayVersion");
    if (!build.empty()) result += "，組建 " + build;
    DWORD revision = 0, size = sizeof revision, type = 0;
    if (RegQueryValueExW(key, L"UBR", nullptr, &type, reinterpret_cast<LPBYTE>(&revision), &size) == ERROR_SUCCESS && type == REG_DWORD) result += "." + std::to_string(revision);
    if (!display.empty()) result += "（" + display + "）";
    RegCloseKey(key);
    return result;
}

/// 當掉了（存取到不該碰的記憶體、這顆處理器沒有的指令…）：把例外的代碼與發生在哪個模組的哪裡寫進紀錄檔。
/// 還沒碰裝置的話交回給原來的處理方式（系統的「已停止運作」）；已經在碰裝置了就立刻結束行程——交回去的話，
/// 那個視窗開著、系統在蒐集錯誤報告、或是等著附上來的偵錯工具的這段時間行程都還活著，PTT 放不開（見 devices_started）。
/// 沒有人接的 C++ 例外在 Windows 上也先到這裡（代碼 0xE06D7363）：只記一行，
/// 接下來 C 執行階段會呼叫 std::terminate，主執行緒上由 on_terminate 把例外的內容寫出來
/// （Windows 上 std::set_terminate 每條執行緒各管各的，別的執行緒丟出來的走 abort，見 on_abort）。
LPTOP_LEVEL_EXCEPTION_FILTER previous_crash_filter = nullptr;
LONG WINAPI crash_filter(EXCEPTION_POINTERS* info) {
    static LONG entered = 0;
    const DWORD code = info != nullptr && info->ExceptionRecord != nullptr ? info->ExceptionRecord->ExceptionCode : 0;
    if (InterlockedExchange(&entered, 1) == 0 && code != 0) {
        const void* address = info->ExceptionRecord->ExceptionAddress;
        HMODULE module = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(address), &module) && module != nullptr)
            GetModuleFileNameA(module, name, sizeof name);
        const char* file = std::strrchr(name, '\\');
        char text[MAX_PATH + 96];
        std::snprintf(text, sizeof text, "0x%08lX @ %s+0x%llX", static_cast<unsigned long>(code), file != nullptr ? file + 1 : name,
                      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(address) - reinterpret_cast<std::uintptr_t>(module)));
        if (code == 0xE06D7363) {
            log::line(std::string("nbtv-gui：沒有人接的 C++ 例外：") + text);
            InterlockedExchange(&entered, 0);
        } else {
            report_crash(text);
        }
    }
    if (devices_started && code != 0xE06D7363) TerminateProcess(GetCurrentProcess(), code != 0 ? code : 1);
    return previous_crash_filter != nullptr ? previous_crash_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}

/// C 執行階段自己要中止程式的幾條路（abort——別的執行緒上沒有人接的 C++ 例外走的就是它——、傳給 C 函式的參數不合法、
/// 呼叫到純虛擬函式）：預設會交給系統的錯誤報告，行程在那段時間還活著。改成寫一行紀錄就立刻結束。
[[noreturn]] void leave_after(const char* what) {
    report_crash(what);
    std::_Exit(3);
}
void on_abort(int) { leave_after("abort()"); }
void on_invalid_parameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) { leave_after("invalid parameter passed to a C runtime function"); }
void on_pure_call() { leave_after("pure virtual function call"); }
#endif

/// 沒有人接的例外：寫進紀錄檔（還沒碰裝置的話跳訊息），然後立刻結束。
/// 不用 try/catch 包住整個 run_window 來接：例外一路往外丟的時候會先把 App 解構、等各條執行緒收尾，
/// 萬一卡在那裡，行程還活著、序列埠還開著，PTT 就一直按著。這裡不解構任何東西：行程一結束，序列埠由系統關掉
/// （RTS／DTR 的 PTT 跟著放開），用指令按下的 PTT（CAT、rigctld）由看門的程序放開。
[[noreturn]] void on_terminate() {
    std::string what = "std::terminate";
    if (const std::exception_ptr error = std::current_exception()) {
        try {
            std::rethrow_exception(error);
        } catch (const std::exception& e) {
            what = e.what();
        } catch (...) {
            what = "unknown exception";
        }
    }
    report_crash(what);
    std::_Exit(1);
}

/// 紀錄檔的開頭：哪一版、什麼系統、這台電腦的處理器與記憶體、畫面的編解碼用哪一種寫法、執行檔在哪裡。
void log_environment() {
    stage(std::string("nbtv-gui ") + nbtv_version_string() + "，" + SDL_GetPlatform() + "，" + std::to_string(SDL_GetNumLogicalCPUCores()) + " 個處理器核心，記憶體 " +
          std::to_string(SDL_GetSystemRAM()) + " MB，畫面的編解碼：" + nbtv_inference_kernel() + "（最多 " + std::to_string(nbtv_inference_threads()) + " 條執行緒）");
#if defined(_WIN32)
    if (const std::string build = windows_build(); !build.empty()) stage(build);
#endif
    stage("執行檔在 " + nbtv::tools::program_dir());
}

/// 開視窗時、沒有用 --report 指定的話，啟動的經過寫到哪裡：設定檔旁邊的 nbtv-gui.log
/// （用 --settings 指定了別的設定檔時是「那個檔名.log」，兩個同時開著的不會寫到同一個檔案）。查不出設定目錄時是空字串。
std::string default_log_path(const Options& options) {
    if (!options.settings_path.empty()) return options.settings_path + ".log";
    std::string path;
    if (char* folder = SDL_GetPrefPath("NBeeTv", "nbtv-gui")) {
        path = std::string(folder) + "nbtv-gui.log";
        SDL_free(folder);
    }
    return path;
}

int fatal(const std::string& text) {
    log::line("nbtv-gui：" + text);
    if (unattended) return 1;
    std::string shown = text;
    if (!log::report_path().empty()) shown += "\n\n" + LF("紀錄檔：%@", {log::report_path()});
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, window_title().c_str(), shown.c_str(), nullptr);
    return 1;
}

int run_window(const Options& options, bool check_updates, std::string& restart_version) {
    SDL_SetAppMetadata("NBeeTV", nbtv_version_string(), "tw.yakumo.nbeetv");
    // 視窗還沒開之前就可能要跳訊息（開不起來、找不到模型）：先照系統的語言，等設定讀進來再照設定的
    i18n::use(options.language.empty() ? i18n::system_language() : options.language);
    stage("啟動視訊", "video");
    if (!SDL_Init(SDL_INIT_VIDEO)) return fatal(std::string("SDL_Init: ") + SDL_GetError());

    // 權重檔：全部載進來（第一次用到的時候才載，這裡先做，花多久看得出來）。一個都找不到的話收發都不能用，
    // 最常見的原因是下載的壓縮檔沒有整個解開——只把執行檔拿出來，或直接從壓縮檔裡面開啟
    stage("載入模型（" + modes::model_folder() + "）", "models");
    {
        std::string found, missing;
        for (const ModeInfo& mode : modes::all()) found += (found.empty() ? "" : "、") + std::to_string(mode.id);
        for (const int id : modes::without_model()) missing += (missing.empty() ? "" : "、") + std::to_string(id);
        stage(modes::all().empty() ? "找不到任何模型的權重檔：不能收發" : "有模型的模式：" + found + (missing.empty() ? "" : "；沒有模型的模式：" + missing));
    }

    Loop loop;
    loop.options = options;
    std::string audio_problem;
    if (options.demo) {
        i18n::use(options.language.empty() ? i18n::system_language() : options.language);
        // 開發用：設了 NBTV_SNAPSHOT_FM 時，示範資料換成給 FM 用的大畫面（192×144）那一份，在真的視窗裡看得到大畫面的樣子
        // （值是某個大畫面模式的編號時，示範裡選的發射模式用它）。app 裡沒有那幾個模式的模型時照平常的示範資料
        if (const char* fm = std::getenv("NBTV_SNAPSHOT_FM")) loop.app = snapshot::make_fm_app(std::atoi(fm), true);
        if (!loop.app) loop.app = snapshot::make_receiving_app(true);
        loop.app->settings.language = options.language;
    } else {
        // 音訊或鏡頭的子系統起不來，視窗還是要開：問題寫在底列
        stage("啟動音訊", "audio");
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) audio_problem = SDL_GetError();
        stage("啟動鏡頭", "camera");
        if (!SDL_InitSubSystem(SDL_INIT_CAMERA)) log::line(std::string("nbtv-gui：鏡頭的子系統起不來：") + SDL_GetError());
        std::string path = options.settings_path;
        if (path.empty()) {
            if (char* folder = SDL_GetPrefPath("NBeeTv", "nbtv-gui")) {
                path = std::string(folder) + "settings.txt";
                SDL_free(folder);
            }
        }
        stage("讀設定（" + path + "）", "settings");
        Settings settings = Settings::load(path);
        if (!options.language.empty()) settings.language = options.language;
        loop.app = std::make_unique<App>(std::move(settings), true);
    }
    App& app = *loop.app;
    stage("開視窗", "window");

    // 視窗：預設 1280×840（放大倍率照主要的螢幕），不超過螢幕可以用的範圍
    const SDL_DisplayID display = SDL_GetPrimaryDisplay();
    float initial_scale = SDL_GetDisplayContentScale(display);
    if (initial_scale <= 0) initial_scale = 1.0f;
    int width = static_cast<int>(std::lround((app.settings.window_width > 0 ? app.settings.window_width : 1280) * initial_scale));
    int height = static_cast<int>(std::lround((app.settings.window_height > 0 ? app.settings.window_height : 840) * initial_scale));
    SDL_Rect usable{};
    if (SDL_GetDisplayUsableBounds(display, &usable) && usable.w > 200 && usable.h > 200) {
        width = std::min(width, usable.w - 16);
        height = std::min(height, usable.h - 48);
    }
    loop.window = SDL_CreateWindow(window_title().c_str(), width, height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN);
    if (loop.window == nullptr) return fatal(std::string("SDL_CreateWindow: ") + SDL_GetError());
    apply_window_icon(loop.window);
    loop.renderer = SDL_CreateRenderer(loop.window, nullptr);
    if (loop.renderer == nullptr) loop.renderer = SDL_CreateRenderer(loop.window, SDL_SOFTWARE_RENDERER);
    if (loop.renderer == nullptr) return fatal(std::string("SDL_CreateRenderer: ") + SDL_GetError());
    SDL_SetRenderVSync(loop.renderer, 1);
    loop.scale = window_scale(loop.window);
    SDL_SetWindowMinimumSize(loop.window, std::min(width, static_cast<int>(1040 * loop.scale)), std::min(height, static_cast<int>(700 * loop.scale)));

    stage("準備介面與字型", "ui");
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui_ImplSDL3_InitForSDLRenderer(loop.window, loop.renderer);
    ImGui_ImplSDLRenderer3_Init(loop.renderer);
    loop.ui = std::make_unique<UI>(app, loop.renderer, loop.window);
    if (!options.demo && !app.settings.setup_prompt_handled) loop.ui->open_setup_wizard();
    loop.ui->set_scale(loop.scale);
    loop.apply_language();

    const Uint32 wake_event = SDL_RegisterEvents(1);
    MainQueue::shared().set_waker([wake_event] {
        SDL_Event event;
        SDL_zero(event);
        event.type = wake_event;
        SDL_PushEvent(&event);
    });
    SDL_AddEventWatch(expose_watch, &loop);

    // The original launcher has released the devices. Claim its request before opening any
    // devices, so a slow child whose launch timed out cannot interrupt the fallback GUI.
    const bool can_start = options.update_handoff.empty() || updates::acknowledge(options.update_handoff);
    bool start_after_setup = loop.ui->setup_wizard_active();
    if (can_start) {
        devices_started = !options.demo;
#if defined(_WIN32)
        // 從這裡開始，當掉時不要停在系統的「已停止運作」上（crash_filter 接不到的那幾種：堆疊用完、系統直接中止的）。
        // 之後啟動的別的程式（rigctld、ffmpeg）也跟著這個設定：它們當掉時同樣不會停在那個視窗上、握著序列埠不放
        if (devices_started) SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
        stage(start_after_setup ? "設定精靈：先列出裝置" : "開始接收（開音訊裝置）", "start");
        if (start_after_setup) app.refresh_devices();
        else app.start(!options.demo && !options.quit_after);
        if (!audio_problem.empty()) app.notice = LF("音訊的子系統起不來：%@", {audio_problem});
        SDL_ShowWindow(loop.window);
        // 找不到模型：視窗裡有一條說明（UI::draw_models_missing），另外跳一個訊息——模式鈕是灰的、按不開，
        // 不講清楚的話看起來像是程式壞了。自動檢查（--quit-after）時不跳，沒有人按
        if (modes::all().empty() && !options.demo && !options.quit_after) {
            loop.step();   // 先畫一格：訊息後面的視窗不是空白的
            const std::string text = L("找不到模型的權重檔") + "\n\n" +
                                     L("這個程式要和 models 資料夾放在一起才能收發。請把下載的壓縮檔整個解開（不要直接從壓縮檔裡面開啟），再從解開的資料夾開啟 nbtv-gui。") + "\n\n" +
                                     LF("找過的位置：%@", {modes::model_folder()});
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, window_title().c_str(), text.c_str(), loop.window);
        }
    } else {
        loop.running = false;
    }
    auto update = std::make_unique<updates::Check>();
    loop.ui->show_update_check = check_updates;
    if (loop.running && check_updates) update->start(nbtv_version_string());
    loop.started = uptime_seconds();
    loop.last_input = loop.started;
    stage("啟動完成");
    log::line(std::string("nbtv-gui：視窗 ") + std::to_string(width) + "×" + std::to_string(height) + "，放大 " + std::to_string(loop.scale) + "，繪圖 " +
              (SDL_GetRendererName(loop.renderer) != nullptr ? SDL_GetRendererName(loop.renderer) : "?") + "，音訊 " +
              (SDL_GetCurrentAudioDriver() != nullptr ? SDL_GetCurrentAudioDriver() : "（沒有）") + "，語言 " + i18n::language());

    while (loop.running) {
        const double now = uptime_seconds();
        const bool minimized = (SDL_GetWindowFlags(loop.window) & SDL_WINDOW_MINIMIZED) != 0;
        // 發射中每 20 毫秒看一次進度；平常有人在操作時畫得勤一點，沒有的話一秒十次就夠（收到新的資料會被叫醒）
        const bool busy = app.tx_phase != App::TxPhase::idle;
        const int timeout = busy ? 20 : minimized ? 200 : now - loop.last_input < 2.0 ? 16 : 100;
        SDL_Event event;
        loop.pumping = true;
        bool got = SDL_WaitEventTimeout(&event, timeout);
        bool drop_complete = false;
        while (got) {
            bool consumed = false;
            if (event.type == SDL_EVENT_KEY_DOWN) consumed = loop.ui->handle_key_event(event.key);
            if (!consumed) ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT) loop.running = false;
            if (event.type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
                app.reporter_suspended = true;
                loop.ui->suspend_muse();
            }
            if (event.type == SDL_EVENT_DID_ENTER_FOREGROUND) app.reporter_suspended = false;
            if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && event.window.windowID == SDL_GetWindowID(loop.window)) loop.running = false;
            // 把檔案拖進視窗：一次拖好幾個的話，系統是一個檔案一個事件接連送來的，最後再說「這一批到此為止」。先收齊
            if (event.type == SDL_EVENT_DROP_FILE && event.drop.data != nullptr) {
                loop.dropped.emplace_back(event.drop.data);
                loop.dropped_at = now;
            }
            if (event.type == SDL_EVENT_DROP_COMPLETE) drop_complete = true;
            if (event.type != wake_event) loop.last_input = now;
            got = SDL_PollEvent(&event);
        }
        loop.pumping = false;
        // 拖進來的檔案：影片檔（或一張圖片）當成在「影片檔」那裡選了它，好幾張圖片或資料夾當成圖片序列（見 App::open_dropped）。
        // 等到「這一批到此為止」才處理；萬一等不到那個事件，過了三分之一秒也照樣處理
        if (!loop.dropped.empty() && (drop_complete || now - loop.dropped_at > 0.33)) {
            if (app.live) app.open_dropped(loop.dropped);
            loop.dropped.clear();
        }
        if (options.quit_after && now - loop.started > *options.quit_after) loop.running = false;
        loop.step();
        if (start_after_setup && !loop.ui->setup_wizard_active() && loop.running) {
            start_after_setup = false;
            app.start(!options.demo && !options.quit_after);
        }
        const bool idle = !loop.ui->setup_wizard_active() && !app.synced && app.tx_phase == App::TxPhase::idle && !app.ptt_testing && !app.cat_busy && !app.ptt_warning &&
                          !app.schedule_armed && !app.scheduled_run && !app.exporting_video && !app.decoding_recording();
        if (loop.ui->want_update_check) {
            loop.ui->want_update_check = false;
            app.notice = L("正在檢查最新正式版本…");
            update->start(nbtv_version_string(), true);
        }
        const auto choice = loop.ui->update_choice;
        loop.ui->update_choice.reset();
        if (loop.running && update->tick(idle, choice, app.notice)) {
            restart_version = update->ready();
            loop.running = false;
        }
        loop.ui->update_offer = idle && update->offering() ? update->ready() : "";
    }

    // 結束：停止輸出、放開 PTT（同步做完）、存設定
    const double seconds = uptime_seconds() - loop.started;
    if ((SDL_GetWindowFlags(loop.window) & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED)) == 0) {
        int w = 0, h = 0;
        SDL_GetWindowSize(loop.window, &w, &h);
        if (w > 0 && h > 0 && loop.scale > 0) {
            app.settings.window_width = static_cast<int>(std::lround(w / loop.scale));
            app.settings.window_height = static_cast<int>(std::lround(h / loop.scale));
        }
    }
    SDL_RemoveEventWatch(expose_watch, &loop);
    // 電台最先收好（停止輸出、放開 PTT，同步做完）：後面的收尾再慢都不影響電台
    if (can_start) app.release_radio();
    update.reset();
    {
        // 剩下的收尾有期限（見 ExitDeadline）：讀檔的那一邊卡在系統裡回不來的時候，不讓視窗關不掉、行程留在背景握著裝置。
        // 更新裝好了要換新版的那一次如果走到期限，新版這一次不會自己開；下次啟動時會交給它（updates::redirect）
        const ExitDeadline deadline(kExitSeconds, app.saving_jobs(), [] {
            log::line("nbtv-gui：收尾的工作一直沒有回來（讀檔卡在系統裡？）。電台已經收好、設定已經存好，直接結束行程");
        });
        if (can_start) app.shutdown();
        MainQueue::shared().set_waker(nullptr);
        log::line("nbtv-gui：結束，開了 " + std::to_string(seconds) + " 秒，畫了 " + std::to_string(loop.frames) + " 格");
        loop.muse_session.reset();
        loop.ui.reset();
        loop.app.reset();
        MainQueue::shared().drain();
        ImGui_ImplSDLRenderer3_Shutdown();
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        SDL_DestroyRenderer(loop.renderer);
        SDL_DestroyWindow(loop.window);
        SDL_Quit();
    }
    return 0;
}

/// --exit-stuck-test（自我測試的 exit-stuck 項另外啟動的自己）：收尾回不來的時候，行程要在期限內自己結束。
///   read <圖片檔>  一個不碰裝置的 app 去讀這張圖，讀的那一邊卡住不回來；然後照關視窗的順序收尾（照規矩等的話永遠等不到）。
///   saving         有一件存檔的工作還要 1.5 秒才做完，同時別的工作回不來：存檔做完之後才開始算期限。
/// 期限（這裡是一秒）到了行程結束，結束碼 0；萬一收尾居然做完了，結束碼是 5。
int exit_stuck_test(const std::vector<std::string>& args) {
    const double limit = 1.0;
    const auto expired = [] { log::line("exit-stuck-test：期限到了，直接結束"); };
    if (args.size() >= 2 && args[0] == "read") {
        ImageSequence::debug_before_load = [](const std::string&) {
            log::line("exit-stuck-test：讀圖卡住了");
            for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
        };
        auto app = std::make_unique<App>(Settings::load(""), true);
        app->set_source_kind(SourceKind::images);
        app->open_images({args[1]}, false);
        // 預覽去讀那張圖，讀的那一邊就此卡住
        for (const double began = uptime_seconds(); uptime_seconds() - began < 1.0;) {
            MainQueue::shared().drain();
            app->tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        log::line("exit-stuck-test：開始收尾");
        app->release_radio();
        const ExitDeadline deadline(limit, app->saving_jobs(), expired);
        app->shutdown();
        app.reset();   // 等讀圖的那條執行緒：等不到
        return 5;
    }
    if (!args.empty() && args[0] == "saving") {
        const auto saving = std::make_shared<std::atomic<int>>(1);
        std::thread([saving] {
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            log::line("exit-stuck-test：存檔做完了");
            --*saving;
        }).detach();
        log::line("exit-stuck-test：開始收尾");
        const ExitDeadline deadline(limit, saving, expired);
        std::this_thread::sleep_for(std::chrono::hours(1));
        return 5;
    }
    return 2;
}

/// --read-image：照圖片序列讀圖的方式讀一張圖，印出結果；out 不是空的話另外存成 PNG。
int read_image(const std::string& path, const std::string& out) {
    const SourceFramePtr frame = ImageSequence::load(path);
    if (!frame) {
        log::line("nbtv-gui：讀不進來：" + path + (ImageSequence::is_image(path) ? "" : "（副檔名不是認得的圖片類型；放進資料夾一起選的話會被略過）"));
        return 1;
    }
    log::line("nbtv-gui：" + path + "：原圖轉正之後 " + std::to_string(frame->shown_width()) + "×" + std::to_string(frame->shown_height()) + "，讀進來留著 " +
              std::to_string(frame->width) + "×" + std::to_string(frame->height) + (ImageSequence::is_image(path) ? "" : "（副檔名不是認得的圖片類型；放進資料夾一起選的話會被略過）"));
    if (!out.empty() && !write_png(out, frame->rgb.data(), frame->width, frame->height, 3)) {
        log::line("nbtv-gui：寫不出 " + out);
        return 1;
    }
    return 0;
}

/// --selftest、--snapshot：不開視窗。SDL 的視訊用「假的」那一個（不需要螢幕），音訊只有在指定用假的音訊驅動時才啟動。
void init_headless() {
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) log::line(std::string("nbtv-gui：注意：SDL 的假視訊驅動起不來（") + SDL_GetError() + "），離屏繪圖照樣試");
}

}  // namespace

int main(int argc, char** argv) {
    // MCP 的標準輸出只允許傳輸 JSON-RPC。也不啟動第二個桌面程式或打開任何裝置。
    if (argc >= 2 && std::strcmp(argv[1], "--mcp") == 0) return argc == 2 ? nbtv_mcp_stdio("desktop") : 2;
#if defined(_WIN32)
    attach_parent_console();
#endif
    nbtv::tools::tool_startup();
    nbtvgui::net::startup();
    const std::vector<std::string> args(argv + 1, argv + argc);

    // 給自己用的兩個
    if (args.size() >= 4 && args[0] == "--ptt-watchdog") return nbtvgui::ptt_watchdog_main(args[1], args[2], args[3]);
    if (args.size() >= 3 && args[0] == "--hold-ptt") return nbtvgui::ptt_hold_main({args.begin() + 1, args.end()});
    if (args.size() >= 2 && args[0] == "--sleep") {
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long>(std::atof(args[1].c_str()) * 1000)));
        return 0;
    }
    if (args.size() >= 2 && args[0] == "--read-image") return read_image(args[1], args.size() >= 3 ? args[2] : std::string());
    if (args.size() >= 2 && args[0] == "--exit-stuck-test") return exit_stuck_test({args.begin() + 1, args.end()});

    Options options;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        const auto value = [&]() -> std::string { return i + 1 < args.size() ? args[++i] : std::string(); };
        if (arg == "--selftest") options.mode = Options::Mode::selftest;
        else if (arg == "--snapshot") {
            options.mode = Options::Mode::snapshot;
            options.snapshot_directory = value();
        } else if (arg == "--version") options.mode = Options::Mode::version;
        else if (arg == "--help" || arg == "-h") options.mode = Options::Mode::help;
        else if (arg == "--demo") options.demo = true;
        else if (arg == "--only") options.only = value();
        else if (arg == "--lang") options.language = value();
        else if (arg == "--settings") options.settings_path = value();
        else if (arg == "--update-handoff") options.update_handoff = value();
        else if (arg == "--work") options.work_directory = value();
        else if (arg == "--report") {
            log::report_path() = value();
            if (!log::report_path().empty()) SDL_RemovePath(log::report_path().c_str());   // 每次從頭寫
        } else if (arg == "--quit-after") options.quit_after = std::atof(value().c_str());
        else {
            log::line("nbtv-gui：不認得的參數 " + arg);
            print_help();
            return 2;
        }
    }

    switch (options.mode) {
    case Options::Mode::help:
        print_help();
        return 0;
    case Options::Mode::version:
        log::line(std::string("nbtv-gui ") + nbtv_version_string());
        // 這台電腦上畫面的編解碼用的是哪一種寫法、幾條執行緒（回報「會卡」的時候附上這一行，比較好判斷）
        log::line(std::string("畫面的編解碼：") + nbtv_inference_kernel() + "，最多 " + std::to_string(nbtv_inference_threads()) + " 條執行緒");
        // 影片檔來源與存影片用的是哪一個 ffmpeg（Windows 的下載包附了一個，放在 nbtv-gui.exe 旁邊；CI 用這一行確認用的是它）
        if (const std::string ffmpeg = FileSource::ffmpeg_path(); !ffmpeg.empty()) log::line("ffmpeg：" + ffmpeg);
        else log::line("ffmpeg：找不到（影片檔來源與存影片不能用）");
        return 0;
    case Options::Mode::selftest: {
        init_headless();
        nbtvgui::selftest::Options test;
        test.only = options.only;
        test.work_directory = options.work_directory;
        test.executable = nbtv::tools::executable_path();
        const int code = nbtvgui::selftest::run(test);
        SDL_Quit();
        return code;
    }
    case Options::Mode::snapshot: {
        if (options.snapshot_directory.empty()) {
            print_help();
            return 2;
        }
        init_headless();
        std::vector<std::string> languages = {options.language.empty() ? std::string("zh-Hant") : options.language};
        if (options.language == "all") languages = nbtvgui::i18n::languages();
        const int code = nbtvgui::snapshot::run(options.snapshot_directory, languages);
        SDL_Quit();
        return code;
    }
    case Options::Mode::window:
        break;
    }
    // 開視窗：沒有指定 --report 的話，啟動的經過寫進設定檔旁邊的紀錄檔，每次啟動從頭寫
    // （由舊版交接過來的那一份接著寫：前面是舊版把它叫起來的經過）
    if (log::report_path().empty()) {
        log::report_path() = default_log_path(options);
        if (!log::report_path().empty() && options.update_handoff.empty()) SDL_RemovePath(log::report_path().c_str());
    }
    unattended = options.quit_after.has_value();
    std::set_terminate(on_terminate);
#if defined(_WIN32)
    previous_crash_filter = SetUnhandledExceptionFilter(crash_filter);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    std::signal(SIGABRT, on_abort);
    _set_invalid_parameter_handler(on_invalid_parameter);
    _set_purecall_handler(on_pure_call);
#endif
    log_environment();
    const bool check_updates = !options.demo && !options.quit_after && !nbtvgui::updates::platform().empty();
    std::vector<std::string> forwarded = args;
    if (!options.update_handoff.empty()) {
        const auto flag = std::find(forwarded.begin(), forwarded.end(), "--update-handoff");
        if (flag != forwarded.end() && flag + 1 != forwarded.end()) forwarded.erase(flag, flag + 2);
    } else if (check_updates) {
        stage("看有沒有已經裝好的新版");
        if (nbtvgui::updates::redirect(forwarded)) {
            stage("交給已經裝好的新版，這一份結束");
            return 0;
        }
    }
    std::string restart;
    const int result = run_window(options, check_updates, restart);
    if (result || restart.empty() || nbtvgui::updates::activate(restart, forwarded)) return result;
    devices_started = false;   // 上面那一次已經收乾淨了
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, nbtvgui::L("軟體更新").c_str(), nbtvgui::L("新版未能啟動，將繼續使用原本的版本。").c_str(), nullptr);
    options.update_handoff.clear();
    return run_window(options, false, restart);
}
