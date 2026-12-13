#include "setup_wizard.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cmath>
#include <future>
#include <utility>
#include <string_view>

#include "app.hpp"
#include "i18n.hpp"
#include "setup_radio.hpp"
#include "setup_discovery.hpp"

namespace nbtvgui {
namespace {

enum class Page { Welcome, Model, Connect, Audio, Mode };
enum class Wiring { Builtin, External, Unsure };
enum class IdentificationStep { Connected, Unplug, Replug, Review };

struct Identification {
    IdentificationStep step = IdentificationStep::Connected;
    setup::DeviceInventory connected, unplugged, returned;
    setup::DeviceMatches removed, matches;
    std::string port, input, output;
    bool needsRetry = false;
};

setup::DeviceInventory inventory(const App& app) {
    if (app.live) return setup::currentInventory();
    return {app.serial_ports, app.input_devices, app.output_devices, {}};
}

constexpr ImU32 ink = IM_COL32(236, 243, 244, 255);
constexpr ImU32 muted = IM_COL32(170, 186, 191, 255);
constexpr ImU32 accent = IM_COL32(104, 230, 207, 255);
constexpr ImU32 rail = IM_COL32(20, 39, 44, 255);
constexpr ImU32 panel = IM_COL32(24, 31, 38, 255);
constexpr ImU32 card = IM_COL32(33, 43, 51, 255);
constexpr ImU32 edge = IM_COL32(60, 76, 83, 255);
constexpr ImU32 picked = IM_COL32(32, 64, 64, 255);
constexpr ImU32 deep = IM_COL32(13, 32, 35, 255);

std::string lower(std::string text) {
    for (char& c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

bool uniqueName(const std::vector<AudioDevice>& devices, const std::string& name) {
    return !name.empty() &&
           std::count_if(devices.begin(), devices.end(), [&](const AudioDevice& d) { return d.name == name; }) == 1;
}

std::string uniqueMatch(const std::vector<std::string>& matches, const std::vector<AudioDevice>& live) {
    return matches.size() == 1 && uniqueName(live, matches.front()) ? matches.front() : std::string();
}

std::string suggestAudio(const std::vector<AudioDevice>& devices, const std::string& preferred,
                         const setup::RadioProfile& rig) {
    if (uniqueName(devices, preferred)) return preferred;
    std::string best;
    int score = 0;
    const std::string model = lower(rig.name.substr(rig.name.find_last_of(' ') + 1));
    for (const AudioDevice& device : devices) {
        const std::string n = lower(device.name);
        int weight = 0;
        if (rig.hamlibId > 0 && !model.empty() && n.find(model) != std::string::npos)
            weight = 3;
        else if (n.find("usb audio codec") != std::string::npos || n.find("usb audio #") != std::string::npos ||
                 n.find("signalink") != std::string::npos || n.find("digirig") != std::string::npos ||
                 n.find("rigblaster") != std::string::npos)
            weight = 2;
        else if (n.find("usb audio") != std::string::npos && !rig.usbAudio)
            weight = 1;
        if (weight == 0 || weight < score) continue;
        if (weight == score)
            best.clear();
        else {
            score = weight;
            best = device.name;
        }
    }
    return best;
}

// 接線示意用的是電台面板、USB 線與電腦的外形，不替連線狀態填入示範數值。
enum class Cabling { Usb, Interface, SeparateControl, Unplugged };
void cableDiagram(float height, Cabling cabling, float scale) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x, h = height * scale;
    ImGui::Dummy(ImVec2(w, h));
    auto* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, {pos.x + w, pos.y + h}, deep, 10 * scale);
    dl->AddRect(pos, {pos.x + w, pos.y + h}, IM_COL32(49, 78, 78, 255), 10 * scale);
    const float z = std::min((w - 26 * scale) / 420.f, (h - 14 * scale) / 105.f);
    const ImVec2 origin(pos.x + (w - 420 * z) / 2, pos.y + (h - 105 * z) / 2);
    auto p = [&](float x, float y) { return ImVec2(origin.x + x * z, origin.y + y * z); };
    auto line = [&](float x, float y, float a, float b, ImU32 c, float t = 1.3f) { dl->AddLine(p(x, y), p(a, b), c, t * z); };
    auto box = [&](float x, float y, float a, float b, ImU32 c, float r = 0.f) {
        dl->AddRectFilled(p(x, y), p(a, b), c, r * z);
    };
    const ImU32 grid = IM_COL32(25, 53, 55, 255), frame = IM_COL32(119, 160, 159, 255), face = IM_COL32(36, 57, 62, 255);
    for (int x = 18; x < 410; x += 14)
        for (int y = 10; y < 103; y += 14)
            dl->AddCircleFilled(p(x, y), .8f * z, grid, 4);
    // 電台。螢幕、調諧旋鈕及其下的按鍵是從正面認出機身的特徵。
    box(13, 21, 168, 88, frame, 6);
    box(15, 23, 166, 86, face, 5);
    box(21, 30, 109, 70, deep, 3);
    box(25, 34, 105, 66, IM_COL32(32, 77, 74, 255), 2);
    const float trace[]{1, 2, 1, 4, 5, 3, 7, 21, 9, 6, 10, 14, 7, 3, 6, 18, 8, 6, 3, 4, 5, 1};
    for (int i = 1; i < 22; ++i)
        line(27 + (i - 1) * 3.55f, 62 - trace[i - 1], 27 + i * 3.55f, 62 - trace[i], accent, 1.15f);
    for (int i = 0; i < 6; ++i)
        box(23 + i * 14, 74, 33 + i * 14, 78, frame, 1);
    for (int i = 0; i < 3; ++i)
        box(119 + i * 13, 31, 127 + i * 13, 35, frame, 1);
    dl->AddCircleFilled(p(138, 60), 16 * z, deep);
    dl->AddCircle(p(138, 60), 15 * z, frame, 32, 1.5f * z);
    dl->AddCircle(p(138, 60), 11 * z, IM_COL32(84, 118, 121, 255), 32, 1 * z);
    line(138, 51, 141, 47, accent, 2);
    // 線與介面盒。
    dl->AddBezierCubic(p(168, 62), p(196, 62), p(196, 75), p(224, 75), accent, 2 * z);
    if (cabling == Cabling::Unplugged) {
        box(223, 69, 237, 81, accent, 2);
        box(237, 71, 246, 79, frame, 1);
        box(239, 73, 241, 75, deep);
        box(243, 73, 245, 75, deep);
        for (int x = 254; x < 280; x += 8)
            line(x, 76, x + 3, 76, frame);
    } else {
        dl->AddBezierCubic(p(224, 75), p(257, 75), p(250, 59), p(286, 59), accent, 2 * z);
    }
    if (cabling == Cabling::Interface || cabling == Cabling::SeparateControl) {
        box(203, 60, 245, 85, frame, 4);
        box(205, 62, 243, 83, face, 3);
        box(209, 68, 221, 71, accent, 1);
        dl->AddCircle(p(234, 73), 4 * z, frame);
    }
    if (cabling == Cabling::SeparateControl) {
        // FT-891 的第二條線從電台 USB 直接到電腦；下方 DATA 音訊才經過介面盒。
        const ImU32 control = IM_COL32(243, 184, 120, 255);
        dl->AddBezierCubic(p(168, 45), p(193, 45), p(193, 37), p(224, 37), control, 2 * z);
        dl->AddBezierCubic(p(224, 37), p(254, 37), p(254, 45), p(286, 45), control, 2 * z);
        dl->AddText(ImGui::GetFont(), 10 * z, p(201, 20), control, "USB / CAT");
        dl->AddText(ImGui::GetFont(), 10 * z, p(212, 88), accent, "DATA");
    }
    // 筆電。
    box(284, 22, 388, 82, frame, 4);
    box(287, 25, 385, 79, face, 3);
    box(292, 30, 380, 74, deep, 2);
    for (int i = 0; i < 10; ++i) {
        float level = (i == 2 || i == 6) ? 14.f : (i % 3) * 3.f + 3;
        line(304 + i * 7, 52 - level / 2, 304 + i * 7, 52 + level / 2, accent, 2);
    }
    dl->AddQuadFilled(p(284, 82), p(388, 82), p(399, 87), p(273, 87), frame);
}

struct Layout {
    float scale;
    ImFont* bold;
    std::map<std::string, ImVec4>& hits;
    float s(float n) const { return scale * n; }
    void gap(float n) const { ImGui::Dummy({0, s(n)}); }
    void label(const std::string& value, float size, ImU32 color = ink, bool heavy = false) const {
        ImGui::PushFont(heavy ? bold : nullptr, s(size));
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(value.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
    void record(const char* id) const {
        const ImVec2 p = ImGui::GetItemRectMin(), q = ImGui::GetItemRectSize();
        hits[id] = {p.x, p.y, q.x, q.y};
    }
    bool button(const char* id, const std::string& caption, bool primary = false, bool enabled = true) const {
        ImGui::PushID(id);
        ImGui::PushFont(primary ? bold : nullptr, s(14));
        ImGui::PushStyleColor(ImGuiCol_Button, primary ? accent : card);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, primary ? IM_COL32(147, 244, 225, 255) : edge);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, primary ? IM_COL32(78, 201, 180, 255) : picked);
        ImGui::PushStyleColor(ImGuiCol_Text, primary ? deep : ink);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {s(16), s(8)});
        ImGui::BeginDisabled(!enabled);
        const bool pressed = ImGui::Button(caption.c_str(), {0, s(39)});
        if (enabled) record(id);
        ImGui::EndDisabled();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(4);
        ImGui::PopFont();
        ImGui::PopID();
        return pressed;
    }
    float buttonWidth(const std::string& caption) const {
        ImGui::PushFont(bold, s(14));
        const float w = ImGui::CalcTextSize(caption.c_str()).x + s(32);
        ImGui::PopFont();
        return w;
    }
};

void drawRail(const Layout& l, ImVec2 corner, float width, float height, Page page) {
    auto* dl = ImGui::GetWindowDrawList();
    auto p = [&](float x, float y) { return ImVec2(corner.x + l.s(x), corner.y + l.s(y)); };
    auto textAt = [&](float x, float y, float size, ImU32 color, const std::string& value, bool bold) {
        dl->AddText(bold ? l.bold : ImGui::GetFont(), l.s(size), p(x, y), color, value.c_str());
    };
    dl->AddRectFilled(corner, {corner.x + width, corner.y + height}, rail, l.s(15), ImDrawFlags_RoundLeft);
    dl->AddLine({corner.x + width, corner.y}, {corner.x + width, corner.y + height}, edge);
    // 和主畫面的頻譜呼應的程式標誌。
    constexpr float lengths[]{7, 14, 23, 12, 6};
    for (int i = 0; i < 5; ++i) {
        float x = 26.f + i * 4.1f;
        dl->AddLine(p(x, 35.f - lengths[i] / 2), p(x, 35.f + lengths[i] / 2), accent, l.s(2.3f));
    }
    textAt(54, 23, 20, ink, "NBeeTV", true);
    dl->AddLine(p(24, 63), {corner.x + width - l.s(24), p(0, 63).y}, edge);
    textAt(25, 87, 19, ink, L("設定精靈"), true);
    const std::string steps[]{L("選無線電"), L("接上設備"), L("選音效卡"), L("切換模式")};
    const int current = static_cast<int>(page);
    for (int i = 0; i < 4; ++i) {
        const float y = 150.f + 49.f * i;
        const bool selected = i + 1 == current, done = i + 1 < current;
        if (i < 3) dl->AddLine(p(36, y + 11), p(36, y + 38), done ? accent : edge, l.s(1.3f));
        dl->AddCircleFilled(p(36, y), l.s(10), done || selected ? accent : rail);
        dl->AddCircle(p(36, y), l.s(10), done || selected ? accent : edge, 24, l.s(1.5f));
        if (done) {
            dl->AddLine(p(31, y), p(35, y + 4), deep, l.s(1.7f));
            dl->AddLine(p(35, y + 4), p(41, y - 4), deep, l.s(1.7f));
        } else {
            std::string index = std::to_string(i + 1);
            const ImVec2 extent = l.bold->CalcTextSizeA(l.s(12), 1000, 0, index.c_str());
            textAt(36 - extent.x / (2 * l.scale), y - 7, 12, selected ? deep : muted, index, true);
        }
        textAt(57, y - 9, 15, selected ? accent : done ? ink : muted, steps[i], selected);
    }
    // 小型頻譜格只當作底紋；避免讓它看起來像本機已在接收。
    const float x0 = corner.x + l.s(24), x1 = corner.x + width - l.s(24), y0 = corner.y + height - l.s(34);
    for (int i = 0; i < 30; ++i) {
        float x = x0 + (x1 - x0) * i / 29.f;
        float pulse = std::max(0.f, 1.f - std::abs(i - 12.f) / 5.f) + .65f * std::max(0.f, 1.f - std::abs(i - 22.f) / 4.f);
        float a = 3.f + 16.f * pulse * (i % 3 == 0 ? 1.f : .60f);
        dl->AddLine({x, y0}, {x, y0 - l.s(a)}, IM_COL32(44, 76, 78, 255), l.s(2));
    }
}

bool modelRow(const Layout& l, int i, const std::string& name, const std::string& detail, bool selected) {
    const auto id = "model" + std::to_string(i);
    const float w = ImGui::GetContentRegionAvail().x, h = l.s(54);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(id.c_str());
    const bool pressed = ImGui::InvisibleButton("##option", {w, h});
    l.record(id.c_str());
    auto* dl = ImGui::GetWindowDrawList();
    const bool hover = ImGui::IsItemHovered();
    dl->AddRectFilled(p, {p.x + w, p.y + h}, selected ? picked : hover ? edge : card, l.s(7));
    dl->AddRect(p, {p.x + w, p.y + h}, selected ? accent : edge, l.s(7));
    dl->AddCircle({p.x + l.s(21), p.y + h / 2}, l.s(7), selected ? accent : muted, 24, l.s(1.5));
    if (selected) dl->AddCircleFilled({p.x + l.s(21), p.y + h / 2}, l.s(3.5), accent);
    dl->AddText(l.bold, l.s(16), {p.x + l.s(40), p.y + l.s(7)}, ink, name.c_str());
    dl->AddText(ImGui::GetFont(), l.s(12), {p.x + l.s(40), p.y + l.s(30)}, muted, detail.c_str());
    ImGui::PopID();
    return pressed;
}

// 登入資料只在精靈和正在執行的連線工作之間傳遞。
void wipePassword(char* data, size_t length) {
    volatile char* bytes = data;
    for (size_t i = 0; i < length; ++i)
        bytes[i] = 0;
}

struct TransientPassword {
    std::string value;
    ~TransientPassword() { wipePassword(value.data(), value.size()); }
};

bool validLoginField(std::string_view value) {
    return !value.empty() && value.size() <= 16 &&
           std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 32 && c <= 126; });
}

struct ProbeReply {
    std::vector<std::string> ports;
    setup::CatResult result;
};
struct RouteDraft {
    std::string input, output;
    bool saveInput = false, saveOutput = false, manualMode = false;
    std::optional<setup::CatResult> connection, modeResult;
};

struct Pending {
    std::shared_ptr<std::atomic<bool>> cancel;
    std::future<ProbeReply> result;
};

} // namespace

struct SetupWizard::State {
    bool visible = true;
    Page page = Page::Welcome;
    int modelIndex = 0;
    int savedModel = -1;
    setup::RadioProfile custom;
    bool otherEditor = false;
    Wiring wiring = Wiring::Unsure;
    std::optional<Identification> guide;
    bool identified = false;
    bool restrictPorts = false;
    std::string confirmedPort, savedName;
    std::array<char, 160> search{}, manualName{};
    bool manualNameActive = false;
    bool searchChanged = true;
    std::vector<hamlib::Model> matches;
    std::vector<hamlib::Model> models;
    std::future<std::vector<hamlib::Model>> modelsJob;
    bool requestedModels = false;
    RouteDraft draft, otherRoute, otherNetworkMethod;
    bool nativeNetwork = false, savedNetwork = false, savedNative = false;
    int savedIcomModel = 0;
    std::pair<std::string, std::string> savedIcomEndpoint;
    std::string savedIcomUser;
    std::array<char, 256> icomHost{};
    std::array<char, 12> icomPort{};
    std::array<char, 128> icomUser{}, icomPassword{};
    std::string savedInput, savedOutput;
    bool network = false, showWfview = false;
    std::array<char, 256> host{};
    std::array<char, 12> port{};
    std::optional<Identification> suspendedGuide;
    bool networkPtt = false, pttEdited = false;
    std::pair<std::string, std::string> previousPtt;

    std::string selectedPort;
    std::vector<std::string> ports;
    std::optional<Pending> pending;
    std::unique_ptr<Worker> worker;

    ~State() {
        cancel();
        forgetPassword();
    }
    void forgetPassword() { wipePassword(icomPassword.data(), icomPassword.size()); }
    void cancel() {
        if (pending) pending->cancel->store(true);
        pending.reset();
    }
    const setup::RadioProfile& profile() const {
        const auto& profiles = setup::radioProfiles();
        return modelIndex == static_cast<int>(profiles.size()) - 1 ? custom : profiles[modelIndex];
    }
    Worker& background() {
        if (!worker) worker = std::make_unique<Worker>();
        return *worker;
    }
    template <class Work> auto submit(Work work) {
        using Reply = std::invoke_result_t<Work>;
        auto task = std::make_shared<std::packaged_task<Reply()>>(std::move(work));
        auto result = task->get_future();
        background().post([task] { (*task)(); });
        return result;
    }
    void resetConnection() {
        cancel();
        otherRoute = {};
        otherNetworkMethod = {};
        forgetPassword();
        suspendedGuide.reset();
        networkPtt = pttEdited = false;
        ports.clear();
        selectedPort.clear();
        draft.connection.reset();
        draft.modeResult.reset();
        draft.manualMode = false;
        guide.reset();
        identified = false;
        restrictPorts = false;
        confirmedPort.clear();
    }
    bool sameSavedRig() const {
        if (savedModel != profile().hamlibId) return false;
        return savedModel > 0 || savedName == (manualNameActive ? custom.name : "");
    }
    void chooseModel(int index, const hamlib::Model* selected = nullptr) {
        const int id = selected ? selected->id : setup::radioProfiles()[index].hamlibId;
        const bool changed = index != modelIndex || id != profile().hamlibId;
        if (changed) {
            resetConnection();
            draft.input.clear();
            draft.output.clear();
            draft.saveInput = draft.saveOutput = false;
        }
        modelIndex = index;
        if (isOther()) {
            custom.hamlibId = id;
            custom.name = selected ? selected->title() : setup::radioProfiles().back().name;
        }
        if (changed) {
            defaultNetworkMethod();
            restoreIcomAddress();
        }
    }
    void defaultNetworkMethod() {
        nativeNetwork = setup::supportsIcomNetwork(profile()) && (!savedNetwork || !sameSavedRig() || savedNative);
    }
    void restoreIcomAddress() {
        const bool matches = savedIcomModel > 0 && savedIcomModel == profile().hamlibId && !savedIcomEndpoint.first.empty();
        std::snprintf(icomHost.data(), icomHost.size(), "%s", matches ? savedIcomEndpoint.first.c_str() : "");
        std::snprintf(icomPort.data(), icomPort.size(), "%s", matches ? savedIcomEndpoint.second.c_str() : "50001");
        std::snprintf(icomUser.data(), icomUser.size(), "%s", matches ? savedIcomUser.c_str() : "");
    }
    bool isOther() const { return modelIndex == static_cast<int>(setup::radioProfiles().size()) - 1; }
    void enterConnect(const App& app) {
        page = Page::Connect;
        if (network) return;
        if (isOther() && wiring == Wiring::Unsure && !identified) {
            guide.emplace();
        } else {
            scan(app);
        }
    }
    void scan(const App& app) {
        cancel();
        draft.connection.reset();
        draft.modeResult.reset();
        draft.manualMode = false;
        auto stop = std::make_shared<std::atomic<bool>>(false);
        auto job = submit([stop, live = app.live, rig = profile(), selected = selectedPort, limited = restrictPorts,
                           demoPorts = app.serial_ports] {
            ProbeReply reply;
            reply.ports = live ? setup::rankedPorts() : demoPorts;
            std::vector<std::string> targets;
            if (!selected.empty() && std::find(reply.ports.begin(), reply.ports.end(), selected) != reply.ports.end())
                targets.push_back(selected);
            else if (!limited)
                targets = reply.ports;
            if (rig.hamlibId <= 0)
                reply.result.code = setup::CatStatus::Unsupported;
            else if (!live)
                reply.result.code = targets.empty() ? setup::CatStatus::NoPorts : setup::CatStatus::NoReply;
            else
                reply.result = setup::findRadio(rig, targets, *stop);
            return reply;
        });
        pending = Pending{stop, std::move(job)};
    }
    void selectTransport(bool useNetwork, const App& app) {
        cancel();
        if (network != useNetwork) {
            if (network && nativeNetwork) forgetPassword();
            std::swap(draft, otherRoute);
            std::swap(guide, suspendedGuide);
        }
        network = useNetwork;
        page = Page::Connect;
        if (network) {
            invalidateNetwork();
        } else if (!guide) {
            enterConnect(app);
        }
    }
    void selectNetworkMethod(bool useIcom) {
        if (nativeNetwork == useIcom) return;
        if (nativeNetwork) forgetPassword();
        std::swap(draft, otherNetworkMethod);
        nativeNetwork = useIcom;
        invalidateNetwork();
    }
    void invalidateNetwork(bool addressChanged = false) {
        cancel();
        if (addressChanged) {
            draft.input.clear();
            draft.output.clear();
            draft.saveInput = draft.saveOutput = false;
        }
        draft.connection.reset();
        draft.modeResult.reset();
        draft.manualMode = false;
        pttEdited = networkPtt = false;
    }
    bool networkAllowed(const App& app, const std::string& testPort) const {
        return app.live || (!testPort.empty() && host.data() == std::string("127.0.0.1") && port.data() == testPort);
    }
    bool icomAllowed(const App& app, const std::string& testPort) const {
        return app.live || (!testPort.empty() && icomHost.data() == std::string("127.0.0.1") && icomPort.data() == testPort);
    }
    void runIcom(const App& app, const std::string& testPort, bool switchMode) {
        if (switchMode) {
            if (pending || !draft.connection || !draft.connection->success || !draft.connection->supportsDataMode) return;
            draft.modeResult.reset();
        } else
            invalidateNetwork();
        if (!icomAllowed(app, testPort)) {
            if (switchMode)
                draft.modeResult = setup::CatResult{};
            else
                draft.connection = setup::CatResult{};
            return;
        }
        auto stop = std::make_shared<std::atomic<bool>>(false);
        auto secret = std::make_shared<TransientPassword>();
        secret->value = icomPassword.data();
        const auto target = setup::normalizedNetworkEndpoint(icomHost.data(), icomPort.data());
        auto job = submit([stop, target, rig = profile(), user = std::string(icomUser.data()), secret, switchMode] {
            const auto result = switchMode
                                    ? setup::setIcomNetworkMode(rig, target.first, target.second, user, secret->value, *stop)
                                    : setup::testIcomNetwork(rig, target.first, target.second, user, secret->value, *stop);
            return ProbeReply{{}, result};
        });
        pending = Pending{stop, std::move(job)};
    }
    void testNetwork(const App& app, const std::string& testPort) {
        invalidateNetwork();
        if (!networkAllowed(app, testPort)) {
            draft.connection = setup::CatResult{};
            return;
        }
        auto stop = std::make_shared<std::atomic<bool>>(false);
        auto target = setup::normalizedNetworkEndpoint(host.data(), port.data());
        auto job = submit([stop, target, rig = profile()] {
            return ProbeReply{{}, setup::findNetworkRadio(target.first, target.second, rig, *stop)};
        });
        pending = Pending{stop, std::move(job)};
    }
    bool previousNetworkPtt() const {
        return !previousPtt.first.empty() && setup::normalizedNetworkEndpoint(host.data(), port.data()) == previousPtt;
    }
    void switchMode(const App& app, const std::string& testPort, const std::string& icomTestPort) {
        if (network && nativeNetwork) {
            runIcom(app, icomTestPort, true);
            return;
        }
        if (!(network ? networkAllowed(app, testPort) : app.live) || !draft.connection || !draft.connection->success || pending)
            return;
        auto stop = std::make_shared<std::atomic<bool>>(false);
        if (network && !draft.connection->supportsDataMode) return;
        auto target =
            network ? setup::normalizedNetworkEndpoint(host.data(), port.data()) : std::pair<std::string, std::string>{};
        auto job = submit([stop, rig = profile(), link = *draft.connection, target]() mutable {
            if (!target.first.empty()) {
                if (!rig.hamlibId) rig.hamlibId = link.remoteModelId;
                return ProbeReply{{}, setup::setNetworkDataMode(target.first, target.second, rig, *stop)};
            }
            return ProbeReply{{}, setup::setDataMode(rig, link.port, link.baud, *stop)};
        });
        pending = Pending{stop, std::move(job)};
        draft.modeResult.reset();
    }
    void poll() {
        constexpr std::chrono::seconds now{0};
        if (modelsJob.valid() && modelsJob.wait_for(now) == std::future_status::ready) {
            models = modelsJob.get();
            searchChanged = true;
        }
        if (!pending || pending->result.wait_for(now) != std::future_status::ready) return;
        auto reply = pending->result.get();
        pending.reset();
        if (page == Page::Connect) {
            if (!network) ports = std::move(reply.ports);
            draft.connection = reply.result;
            if (network && !nativeNetwork) networkPtt = reply.result.success && reply.result.canSetPtt && previousNetworkPtt();
        } else if (page == Page::Mode)
            draft.modeResult = reply.result;
    }
    void pickAudio(App& app) {
        if (app.live) {
            app.input_devices = audio_inputs();
            app.output_devices = audio_outputs();
        }
        if (network || identified) {
            if (!uniqueName(app.input_devices, draft.input)) draft.input.clear();
            if (!uniqueName(app.output_devices, draft.output)) draft.output.clear();
            return;
        }
        const bool sameRadio = sameSavedRig();
        draft.input = suggestAudio(app.input_devices, sameRadio && draft.input.empty() ? savedInput : draft.input, profile());
        draft.output =
            suggestAudio(app.output_devices, sameRadio && draft.output.empty() ? savedOutput : draft.output, profile());
    }

    void icomPage(const Layout&, const App&, const std::string& testPort);
    void networkMethodPicker(const Layout&);
    void networkPage(const Layout&, const App&, const std::string& testPort);
    bool modelReady() const {
        if (!otherEditor || !search[0] || manualNameActive) return true;
        return std::any_of(matches.begin(), matches.end(), [this](const auto& row) { return row.id == custom.hamlibId; });
    }
    void otherPage(const Layout&, const App&, const std::vector<hamlib::Model>&);
    void guidePage(const Layout&);
    void advanceGuide(App&);
};

void SetupWizard::State::networkMethodPicker(const Layout& l) {
    auto method = [&](const char* id, const std::string& label, bool direct) {
        ImGui::PushID(id);
        ImGui::PushStyleColor(ImGuiCol_Button, nativeNetwork == direct ? picked : card);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, edge);
        ImGui::PushStyleColor(ImGuiCol_Text, nativeNetwork == direct ? accent : muted);
        const bool choose = ImGui::Button(label.c_str(), {0, l.s(31)});
        l.record(id);
        ImGui::PopStyleColor(3);
        ImGui::PopID();
        if (choose) selectNetworkMethod(direct);
    };
    method("network-native", L("直接連無線電"), true);
    ImGui::SameLine();
    method("network-bridge", L("透過 rigctld"), false);
    l.gap(4);
}

void SetupWizard::State::icomPage(const Layout& l, const App& app, const std::string& testPort) {
    l.label(L("直接連上 Icom 無線電"), 26, ink, true);
    l.gap(2);
    l.label(
        profile().hamlibId == 3085
            ? L("先讓電腦和電台連到同一個網路。在電台選 SET → WLAN Set → Remote Settings，確認 Network Control 為 ON。若剛開啟，請重新啟動電台。")
            : L("先讓電腦和電台連到同一個網路。在電台選 SET → Network，確認 Network Control 為 ON。若剛開啟，請重新啟動電台。"),
        15, ink);
    l.label(L("請從無線電的網路設定查看 IP 位址。控制連接埠通常是 50001。"), 14, muted);
    l.gap(3);
    if (ImGui::BeginTable("##icom-login", 2, ImGuiTableFlags_SizingStretchSame)) {
        auto labels = [&](const std::string& left, const std::string& right) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            l.label(left, 14, ink, true);
            ImGui::TableNextColumn();
            l.label(right, 14, ink, true);
            ImGui::TableNextRow();
        };
        auto input = [&](const char* id, auto& buffer, ImGuiInputTextFlags flags = 0) {
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1);
            ImGui::PushID(id);
            if (ImGui::InputText("##value", buffer.data(), buffer.size(), flags | ImGuiInputTextFlags_AutoSelectAll))
                invalidateNetwork(true);
            l.record(id);
            ImGui::PopID();
        };
        labels(L("無線電的 IP 位址"), L("控制連接埠（UDP）"));
        input("icom-host", icomHost);
        input("icom-port", icomPort);
        labels(L("遠端帳號"), L("遠端密碼"));
        input("icom-user", icomUser);
        input("icom-password", icomPassword, ImGuiInputTextFlags_Password | ImGuiInputTextFlags_NoUndoRedo);
        ImGui::EndTable();
    }
    l.label(L("請填電台的網路帳號（例如 Network User1）與密碼。密碼只在這次設定使用。"), 13, muted);
    l.gap(3);
    const bool validTarget = setup::validIcomEndpoint(icomHost.data(), icomPort.data());
    const bool validUser = validLoginField(icomUser.data()), validPassword = validLoginField(icomPassword.data());
    const bool connected = draft.connection && draft.connection->success;
    if (l.button("icom-test", L("測試無線電連線"), !connected, !pending && validTarget && validUser && validPassword))
        runIcom(app, testPort, false);
    if (!validTarget && icomHost.front())
        l.label(L("請確認無線電的位址，並填入 1 到 65534 之間的控制連接埠。"), 14, muted);
    else if ((!validUser && icomUser.front()) || (!validPassword && icomPassword.front()))
        l.label(L("帳號與密碼各限 1 到 16 個英文字母、數字或半形符號。"), 14, muted);
    else if (pending)
        l.label(L("正在登入並讀取電台頻率…"), 14, muted);
    else if (draft.connection) {
        if (connected) {
            char frequency[48];
            std::snprintf(frequency, sizeof frequency, "%.6f MHz", draft.connection->frequencyHz / 1e6);
            l.label(L("無線電已回覆") + "  ·  " + frequency, 14, accent, true);
        } else {
            const auto code = draft.connection->code;
            const auto explanation = code == setup::CatStatus::AuthenticationFailed
                                         ? L("無線電拒絕登入。請檢查遠端帳號與密碼。")
                                     : code == setup::CatStatus::ModelMismatch
                                         ? L("無法確認是哪一台電台。請核對型號和 IP 位址，並確認電台使用原廠的 CI-V 位址。")
                                         : L("還沒讀到頻率。請確認 IP 位址、控制連接埠，以及無線電是否開啟遠端控制。");
            l.label(explanation, 14, muted);
        }
    }
}

void SetupWizard::State::networkPage(const Layout& l, const App& app, const std::string& testPort) {
    const auto& rig = profile();
    l.label(L("透過網路連接無線電"), 26, ink, true);
    l.gap(2);
    if (rig.hamlibId == 3085)
        l.label(L("IC-705 可用 Wi-Fi。先開啟電台的 WLAN，讓電台和電腦連到同一個區域網路。"), 15, ink);
    else if (rig.hamlibId == 3073 || rig.hamlibId == 1036)
        l.label(L("這台無線電需要電腦幫忙連上網路。請把無線電接到一台電腦，並讓兩台電腦連到同一個區域網路。"), 15, ink);
    else if (rig.name.find("IC-7610") != std::string::npos || rig.name.find("IC-9700") != std::string::npos ||
             rig.name.find("TS-890S") != std::string::npos)
        l.label(LF("%@ 可用網路線。把電台接到路由器，並讓電腦連到同一個區域網路。", {rig.name}), 15, ink);
    else
        l.label(L("讓這台電腦和無線電（或接著無線電的電腦）連到同一個區域網路。"), 15, ink);
    l.label(L("先用 wfview 或其他支援 rigctld 的軟體連上無線電，精靈就能透過它讀取頻率。"), 14, muted);
    l.gap(2);
    if (l.button("network-wfview", L("使用這台電腦的 wfview"))) {
        const bool changed = setup::normalizedNetworkEndpoint(host.data(), port.data()) !=
                             std::pair<std::string, std::string>{"127.0.0.1", "4533"};
        std::snprintf(host.data(), host.size(), "%s", "127.0.0.1");
        std::snprintf(port.data(), port.size(), "%s", "4533");
        invalidateNetwork(changed);
        showWfview = true;
    }
    ImGui::SameLine(0, l.s(14));
    if (ImGui::TextLink(L("wfview 設定說明").c_str()) && app.live)
        SDL_OpenURL("https://wfview.org/wfview-user-manual/hamlib-rigctld-emulation/");
    if (showWfview) l.label(L("在 wfview 連上無線電，再到 Settings → External Control 勾選 Enable RigCtld。"), 14, accent);
    l.gap(3);
    if (ImGui::BeginTable("##network-address", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("##host-column", ImGuiTableColumnFlags_WidthStretch, 2.4f);
        ImGui::TableSetupColumn("##port-column", ImGuiTableColumnFlags_WidthStretch, 1.f);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        l.label(L("控制服務的位址"), 14, ink, true);
        ImGui::TableNextColumn();
        l.label(L("連接埠"), 14, ink, true);
        ImGui::TableNextRow();
        auto field = [&](const char* id, auto& buffer) {
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1);
            ImGui::PushID(id);
            if (ImGui::InputText("##value", buffer.data(), buffer.size(), ImGuiInputTextFlags_AutoSelectAll))
                invalidateNetwork(true);
            l.record(id);
            ImGui::PopID();
        };
        field("network-host", host);
        field("network-port", port);
        ImGui::EndTable();
    }
    l.label(L("位址請填執行控制服務的設備。服務在這台電腦時填 127.0.0.1。Hamlib 預設用 4532，wfview 預設用 4533。"), 13, muted);
    l.gap(3);
    const bool valid = setup::validNetworkEndpoint(host.data(), port.data());
    if (l.button("network-test", L("測試網路連線"), !(draft.connection && draft.connection->success), !pending && valid))
        testNetwork(app, testPort);
    if (!valid)
        l.label(L("請填入有效的位址與連接埠（1–65535）。"), 14, muted);
    else if (pending)
        l.label(L("正在讀取電台頻率…"), 14, muted);
    else if (draft.connection) {
        if (draft.connection->success) {
            std::string reply = L("電台已透過網路回覆。") + "  " + draft.connection->port;
            if (draft.connection->frequencyHz > 0) {
                char frequency[48];
                std::snprintf(frequency, sizeof frequency, "   ·   %.6f MHz", draft.connection->frequencyHz / 1e6);
                reply += frequency;
            }
            l.label(reply, 14, accent, true);
            if (draft.connection->canSetPtt) {
                if (ImGui::Checkbox(L("發射時也用網路控制收發（PTT）").c_str(), &networkPtt)) pttEdited = true;
                l.record("network-ptt");
                if (previousNetworkPtt()) l.label(L("若要改用 VOX，請取消勾選，並在電台上開啟 VOX。"), 13, muted);
            } else
                l.label(L("這個連線無法控制發射。你可以繼續設定聲音。"), 14, muted);
        } else
            l.label(L("還沒讀到電台頻率。請確認位址、連接埠和控制服務，再試一次。"), 14, muted);
    }
}

void SetupWizard::State::otherPage(const Layout& l, const App& app, const std::vector<hamlib::Model>& fixtures) {
    if (!requestedModels) {
        requestedModels = true;
        if (app.live)
            modelsJob = submit([] { return hamlib::models(); });
        else {
            models = fixtures;
            searchChanged = true;
        }
    }
    l.label(L("搜尋型號"), 26, ink, true);
    l.gap(2);
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputTextWithHint("##query", L("輸入廠牌或型號，例如 FT-891").c_str(), search.data(), search.size())) {
        searchChanged = true;
        manualNameActive = false;
    }
    l.record("search");
    if (searchChanged) {
        matches = setup::searchModels(models, search.data());
        searchChanged = false;
    }
    // 限定清單高度，接線方式和找不到型號的入口不會被數百台無線電推到下面。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {l.s(9), l.s(5)});
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, l.s(6));
    ImGui::BeginChild("##matching-radios", {-1, l.s(85)}, ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoSavedSettings);
    if (matches.empty()) l.label(modelsJob.valid() ? L("正在讀取型號清單…") : L("沒有符合的型號"), 14, muted);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(matches.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const auto& model = matches[i];
            const auto id = "rig" + std::to_string(model.id);
            ImGui::PushID(id.c_str());
            const bool chosen = ImGui::Selectable(model.title().c_str(), model.id == profile().hamlibId);
            l.record(id.c_str());
            ImGui::PopID();
            if (chosen) {
                const auto& profiles = setup::radioProfiles();
                const auto preset = std::find_if(profiles.begin(), profiles.end() - 1,
                                                 [&](const auto& item) { return item.hamlibId == model.id; });
                if (preset != profiles.end() - 1) {
                    chooseModel(static_cast<int>(preset - profiles.begin()));
                    otherEditor = false;
                } else {
                    chooseModel(static_cast<int>(profiles.size()) - 1, &model);
                    manualNameActive = false;
                }
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    if (custom.hamlibId > 0) l.label(custom.name, 14, accent, true);
    if (ImGui::RadioButton(L("找不到我的型號").c_str(), manualNameActive)) {
        if (custom.hamlibId == 0 && custom.name != search.data()) {
            resetConnection();
            draft.input.clear();
            draft.output.clear();
            draft.saveInput = draft.saveOutput = false;
        }
        chooseModel(static_cast<int>(setup::radioProfiles().size()) - 1);
        manualNameActive = true;
        manualName = search;
        custom.name = manualName.data();
    }
    l.record("unknown");
    if (manualNameActive) {
        ImGui::SetNextItemWidth(-1);
        if (ImGui::InputTextWithHint("##manual-name", L("無線電型號（選填）").c_str(), manualName.data(), manualName.size())) {
            custom.name = manualName.data();
            resetConnection();
            draft.input.clear();
            draft.output.clear();
        }
        l.record("manual-name");
    }
    l.gap(2);
    l.label(L("選擇接線方式"), 15, ink, true);
    auto choice = [&](const char* id, const std::string& name, Wiring value) {
        const bool pressed = ImGui::RadioButton(name.c_str(), wiring == value);
        l.record(id);
        if (pressed && wiring != value) {
            wiring = value;
            custom.usbAudio = value == Wiring::Builtin;
            resetConnection();
            draft.input.clear();
            draft.output.clear();
            draft.saveInput = draft.saveOutput = false;
        }
    };
    choice("builtin", L("內建 USB 音效卡"), Wiring::Builtin);
    choice("external", L("另接音效卡或介面盒"), Wiring::External);
    choice("unsure", L("我不確定"), Wiring::Unsure);
}

namespace {
void matchChoice(const Layout& l, const char* id, const std::string& title, const std::vector<std::string>& choices,
                 const std::vector<AudioDevice>* audio, std::string& selection) {
    ImGui::PushID(id);
    l.label(title, 13, muted);
    const char* kind = id;
    if (choices.empty()) {
        l.label(L("未找到"), 14, muted);
        ImGui::PopID();
        return;
    }
    const std::string prompt = choices.size() > 1 ? L("有多個裝置，請選一個") : L("請選擇裝置");
    ImGui::SetNextItemWidth(-1);
    const bool opened = ImGui::BeginCombo("##candidate", selection.empty() ? prompt.c_str() : selection.c_str());
    // BeginCombo 的回傳值為 true 時，在內層視窗中，LastItemData 仍是外面的選單按鈕。
    l.record((std::string("identify-") + kind).c_str());
    if (opened) {
        if (ImGui::Selectable(L("稍後再說").c_str(), selection.empty())) selection.clear();
        l.record((std::string("pick-") + kind + "-skip").c_str());
        for (size_t i = 0; i < choices.size(); ++i) {
            const std::string& name = choices[i];
            ImGui::PushID(static_cast<int>(i));
            const bool allowed = audio == nullptr || uniqueName(*audio, name);
            ImGui::BeginDisabled(!allowed);
            if (ImGui::Selectable(name.c_str(), name == selection)) selection = name;
            if (allowed) l.record((std::string("pick-") + kind + "-" + std::to_string(i)).c_str());
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::PopID();
}
} // namespace

void SetupWizard::State::guidePage(const Layout& l) {
    auto& g = *guide;
    l.label(L("用插拔找出裝置"), 26, ink, true);
    l.gap(4);
    switch (g.step) {
    case IdentificationStep::Connected:
        l.label(L("先把無線電或介面盒接到電腦，並打開無線電。"), 16, ink);
        l.gap(6);
        cableDiagram(108, Cabling::Usb, l.scale);
        break;
    case IdentificationStep::Unplug:
        l.label(L("現在只拔掉無線電或介面盒連到電腦的 USB 線。"), 16, ink);
        l.gap(6);
        cableDiagram(108, Cabling::Unplugged, l.scale);
        if (g.needsRetry) l.label(L("裝置清單沒有變化。請檢查 USB 線，再試一次。"), 14, accent);
        break;
    case IdentificationStep::Replug:
        l.label(L("把剛才的 USB 線插回原來的插孔，等幾秒鐘。"), 16, ink);
        l.gap(4);
        l.label(L("拔線後消失的裝置"), 14, accent, true);
        {
            auto showRemoved = [&](const std::string& title, const std::vector<std::string>& names) {
                if (names.empty()) return;
                std::string text = title + "  ·  " + names.front();
                for (size_t i = 1; i < names.size(); ++i)
                    text += "  /  " + names[i];
                l.label(text, 14, muted);
            };
            showRemoved(L("控制線"), g.removed.ports);
            showRemoved(L("接收聲音"), g.removed.inputs);
            showRemoved(L("送出聲音"), g.removed.outputs);
        }
        if (g.needsRetry) l.label(L("有些裝置還沒回來。請確認已接好，再試一次。"), 14, accent);
        break;
    case IdentificationStep::Review:
        l.label(L("請確認下面列出的是剛才插回的裝置。"), 16, ink);
        if (g.needsRetry) l.label(L("有些裝置還沒回來。請確認已接好，再試一次。"), 14, muted);
        matchChoice(l, "port", L("控制線"), g.matches.ports, nullptr, g.port);
        matchChoice(l, "input", L("接收聲音"), g.matches.inputs, &g.returned.inputs, g.input);
        matchChoice(l, "output", L("送出聲音"), g.matches.outputs, &g.returned.outputs, g.output);
        if (std::any_of(g.matches.inputs.begin(), g.matches.inputs.end(),
                        [&](const auto& name) { return !uniqueName(g.returned.inputs, name); }) ||
            std::any_of(g.matches.outputs.begin(), g.matches.outputs.end(),
                        [&](const auto& name) { return !uniqueName(g.returned.outputs, name); }))
            l.label(L("有裝置同名。請拔掉其他同名裝置，再重新比對。"), 14, muted);
        break;
    }
}

void SetupWizard::State::advanceGuide(App& app) {
    auto& g = *guide;
    const auto now = inventory(app);
    switch (g.step) {
    case IdentificationStep::Connected:
        g.connected = now;
        g.needsRetry = false;
        g.step = IdentificationStep::Unplug;
        break;
    case IdentificationStep::Unplug:
        g.unplugged = now;
        g.removed = setup::removedDevices(g.connected, g.unplugged);
        g.needsRetry = g.removed.empty();
        if (!g.needsRetry) g.step = IdentificationStep::Replug;
        break;
    case IdentificationStep::Replug:
        g.returned = now;
        g.matches = setup::returnedDevices(g.connected, g.unplugged, g.returned);
        if (g.matches.empty()) {
            g.needsRetry = true;
            break;
        }
        g.port = g.matches.ports.size() == 1 ? g.matches.ports.front() : std::string();
        g.input = uniqueMatch(g.matches.inputs, g.returned.inputs);
        g.output = uniqueMatch(g.matches.outputs, g.returned.outputs);
        g.needsRetry = g.matches.ports.size() != g.removed.ports.size() || g.matches.inputs.size() != g.removed.inputs.size() ||
                       g.matches.outputs.size() != g.removed.outputs.size();
        g.step = IdentificationStep::Review;
        break;
    case IdentificationStep::Review: {
        // 只接受仍然在線、可用這個名稱選到的裝置，確認以前不改前一次的選擇。
        const auto stillMatches = setup::returnedDevices(g.connected, g.unplugged, now);
        const auto remains = [](const std::vector<std::string>& names, const std::string& selected) {
            return selected.empty() || std::find(names.begin(), names.end(), selected) != names.end();
        };
        if (!remains(stillMatches.ports, g.port) || !remains(stillMatches.inputs, g.input) ||
            !remains(stillMatches.outputs, g.output) || (!g.input.empty() && !uniqueName(now.inputs, g.input)) ||
            (!g.output.empty() && !uniqueName(now.outputs, g.output))) {
            g.step = IdentificationStep::Replug;
            g.needsRetry = true;
            break;
        }
        selectedPort = confirmedPort = g.port;
        draft.input = g.input;
        draft.output = g.output;
        identified = restrictPorts = true;
        guide.reset();
        scan(app);
        break;
    }
    }
}

SetupWizard::SetupWizard() = default;
SetupWizard::~SetupWizard() = default;

void SetupWizard::open(const Settings& settings) {
    state_ = std::make_unique<State>();
    const auto& profiles = setup::radioProfiles();
    state_->custom = profiles.back();
    state_->custom.usbAudio = settings.setup_other_builtin;
    if (settings.setup_prompt_handled) state_->page = Page::Model;
    const int model = settings.setup_model >= 0 ? settings.setup_model : settings.rig_model;
    state_->savedModel = settings.setup_model >= 0 ? settings.setup_model : (settings.rig_model > 0 ? settings.rig_model : -1);
    if (model > 0 || settings.setup_model == 0) {
        const auto found =
            std::find_if(profiles.begin(), profiles.end(), [&](const auto& rig) { return rig.hamlibId == model; });
        state_->modelIndex =
            found != profiles.end() ? static_cast<int>(found - profiles.begin()) : static_cast<int>(profiles.size()) - 1;
        if (model > 0 && found == profiles.end()) {
            state_->custom.hamlibId = model;
            state_->custom.name = !settings.setup_model_name.empty() ? settings.setup_model_name
                                  : settings.rig_model == model      ? settings.rig_model_name
                                                                     : std::to_string(model);
        }
    }
    state_->otherEditor = state_->isOther();
    if (state_->otherEditor && model == 0 && !settings.setup_model_name.empty()) {
        state_->manualNameActive = true;
        std::snprintf(state_->manualName.data(), state_->manualName.size(), "%s", settings.setup_model_name.c_str());
        state_->custom.name = state_->manualName.data();
    }
    if (state_->otherEditor && settings.setup_model >= 0)
        state_->wiring = settings.setup_other_unsure    ? Wiring::Unsure
                         : settings.setup_other_builtin ? Wiring::Builtin
                                                        : Wiring::External;
    if (model == settings.setup_model) state_->selectedPort = settings.setup_device_port;
    state_->savedNetwork = state_->network = settings.setup_network;
    state_->savedNative = settings.setup_icom_network;
    state_->defaultNetworkMethod();
    if (setup::validIcomEndpoint(settings.setup_icom_host, settings.setup_icom_port)) {
        state_->savedIcomModel = settings.setup_icom_model;
        state_->savedIcomEndpoint = {settings.setup_icom_host, settings.setup_icom_port};
        state_->savedIcomUser = settings.setup_icom_user;
    }
    state_->restoreIcomAddress();
    auto endpoint = setup::normalizedNetworkEndpoint(settings.setup_network_host, settings.setup_network_port);
    if (endpoint.first.empty()) endpoint = setup::normalizedNetworkEndpoint(settings.rig_host, settings.rig_port);
    if (endpoint.first.empty()) endpoint = {"127.0.0.1", "4532"};
    state_->showWfview = state_->network && endpoint.first == "127.0.0.1" && endpoint.second == "4533";
    std::snprintf(state_->host.data(), state_->host.size(), "%s", endpoint.first.c_str());
    std::snprintf(state_->port.data(), state_->port.size(), "%s", endpoint.second.c_str());
    if (settings.ptt_mode == PTTMode::rigctld)
        state_->previousPtt = setup::normalizedNetworkEndpoint(settings.rig_host, settings.rig_port);
    state_->savedName = settings.setup_model_name;
    state_->savedInput = settings.input_device;
    state_->savedOutput = settings.output_device;
    hits_.clear();
}

void SetupWizard::setTestModels(const std::vector<hamlib::Model>& models) {
    testModels_ = models;
    if (state_) state_->requestedModels = false;
}

bool SetupWizard::active() const { return state_ && state_->visible; }

std::optional<ImVec4> SetupWizard::hit(const char* id) const {
    const auto it = hits_.find(id);
    return it == hits_.end() ? std::nullopt : std::optional<ImVec4>(it->second);
}

void SetupWizard::apply(Settings& settings) const {
    const State& state = *state_;
    if (state.draft.saveInput) settings.input_device = state.draft.input;
    if (state.draft.saveOutput) settings.output_device = state.draft.output;
    settings.setup_model = state.profile().hamlibId;
    settings.setup_model_name = state.profile().hamlibId > 0 || state.manualNameActive ? state.profile().name : "";
    if (state.isOther()) {
        settings.setup_other_builtin = state.custom.usbAudio;
        settings.setup_other_unsure = state.wiring == Wiring::Unsure;
    }
    settings.setup_network = state.network;
    if (state.network) {
        settings.setup_icom_network = state.nativeNetwork;
        if (!state.sameSavedRig()) settings.setup_device_port.clear();
        if (!state.draft.connection || !state.draft.connection->success) return;
        if (state.nativeNetwork) {
            const auto target = setup::normalizedNetworkEndpoint(state.icomHost.data(), state.icomPort.data());
            settings.setup_icom_model = state.profile().hamlibId;
            settings.setup_icom_host = target.first;
            settings.setup_icom_port = target.second;
            settings.setup_icom_user = state.icomUser.data();
            return;
        }
        const auto endpoint = setup::normalizedNetworkEndpoint(state.host.data(), state.port.data());
        settings.setup_network_host = endpoint.first;
        settings.setup_network_port = endpoint.second;
        const bool optedIn = state.networkPtt && state.draft.connection->canSetPtt;
        const bool samePtt = settings.ptt_mode == PTTMode::rigctld &&
                             setup::normalizedNetworkEndpoint(settings.rig_host, settings.rig_port) == endpoint;
        if (optedIn || settings.ptt_mode != PTTMode::rigctld || samePtt) {
            settings.rig_host = endpoint.first;
            settings.rig_port = endpoint.second;
        }
        if (optedIn)
            settings.ptt_mode = PTTMode::rigctld;
        else if (samePtt && state.pttEdited)
            settings.ptt_mode = PTTMode::none;
        return;
    }
    if (state.draft.connection && state.draft.connection->success)
        settings.setup_device_port = state.draft.connection->port;
    else if (state.identified)
        settings.setup_device_port = state.confirmedPort;
    else if (!state.sameSavedRig())
        settings.setup_device_port.clear();
    if (state.draft.connection && state.draft.connection->success &&
        !(settings.ptt_mode == PTTMode::serial && !settings.serial_port.empty() &&
          settings.serial_port != state.draft.connection->port)) {
        settings.rig_model = state.profile().hamlibId;
        settings.rig_model_name = state.profile().name;
        settings.serial_port = state.draft.connection->port;
        settings.serial_baud = state.draft.connection->baud;
    }
}

namespace {

void audioChoice(const Layout& l, const char* id, const std::string& title, const std::string& direction,
                 const std::vector<AudioDevice>& devices, std::string& selection) {
    ImGui::PushID(id);
    l.label(title, 15, ink, true);
    ImGui::SameLine(0, l.s(12));
    l.label(direction, 13, muted);
    ImGui::SetNextItemWidth(-1);
    const std::string caption = uniqueName(devices, selection) ? selection : L("請選擇裝置");
    const bool open = ImGui::BeginCombo("##device", caption.c_str());
    l.record(id);
    if (open) {
        if (ImGui::Selectable(L("稍後再說").c_str(), selection.empty())) selection.clear();
        l.record((std::string("pick-") + id + "-skip").c_str());
        for (size_t i = 0; i < devices.size(); ++i) {
            const auto& device = devices[i];
            ImGui::PushID(static_cast<int>(device.id));
            ImGui::BeginDisabled(!uniqueName(devices, device.name));
            if (ImGui::Selectable(device.name.c_str(), device.name == selection)) selection = device.name;
            if (uniqueName(devices, device.name)) l.record((std::string("pick-") + id + "-" + std::to_string(i)).c_str());
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::PopID();
}

std::string connectionStatus(const setup::CatResult& link) {
    using setup::CatStatus;
    switch (link.code) {
    case CatStatus::Success:
        return L("無線電已回覆") + "  ·  " + link.port + "  ·  " + std::to_string(link.baud) + " bps";
    case CatStatus::NoPorts:
        return L("找不到控制線。接好 USB 線後，再找一次。");
    case CatStatus::MissingHamlib:
        return L("這台電腦需要安裝 Hamlib 才能控制無線電。也可以先用機身按鍵設定。");
    case CatStatus::Unsupported:
        return L("選好型號後，精靈才能試連線。你也可以直接用機身按鍵設定。");
    default:
        return L("無線電還沒回覆。請確認已開機，並關閉正在控制它的其他軟體。");
    }
}

} // namespace

SetupWizard::Result SetupWizard::draw(App& app, float scale, ImFont* bold) {
    hits_.clear();
    if (!active()) return Result::None;
    State& st = *state_;
    st.poll();
    Layout l{scale, bold, hits_};
    Result result = Result::None;
    const ImVec2 viewport = ImGui::GetIO().DisplaySize;
    const float width = std::min(l.s(856), viewport.x - l.s(18));
    const float height = std::min(l.s(st.network && st.page == Page::Connect ? 628 : 518), viewport.y - l.s(18));
    const float railWidth = std::min(l.s(200), width * .27f);
    const float inset = l.s(30);
    const ImVec2 origin((viewport.x - width) / 2, (viewport.y - height) / 2);
    const float mainX = origin.x + railWidth + inset;
    const float mainWidth = width - railWidth - 2 * inset;
    const char* dialog = "##station-setup";
    if (!ImGui::IsPopupOpen(dialog)) ImGui::OpenPopup(dialog);
    ImGui::SetNextWindowPos(origin);
    ImGui::SetNextWindowSize({width, height});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, l.s(15));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, l.s(1));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, l.s(6));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {l.s(12), l.s(7)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {l.s(8), l.s(6)});
    ImGui::PushStyleColor(ImGuiCol_PopupBg, panel);
    ImGui::PushStyleColor(ImGuiCol_Border, edge);
    ImGui::PushStyleColor(ImGuiCol_Text, ink);
    ImGui::PushStyleColor(ImGuiCol_CheckMark, accent);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, card);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, edge);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, picked);
    ImGui::PushStyleColor(ImGuiCol_Button, card);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, edge);
    ImGui::PushStyleColor(ImGuiCol_Header, picked);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, edge);
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(4, 9, 13, 195));
    const bool open = ImGui::BeginPopupModal(
        dialog, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    if (open) {
        ImGui::PushFont(nullptr, l.s(14));
        drawRail(l, origin, railWidth, height, st.page);
        // 關閉只會放棄尚未儲存的選擇。正在寫入模式時要等電台回報。
        const bool writing = st.page == Page::Mode && st.pending.has_value();
        ImGui::SetCursorScreenPos({origin.x + width - l.s(34), origin.y + l.s(8)});
        ImGui::BeginDisabled(writing);
        const bool close = ImGui::InvisibleButton("##dismiss", {l.s(26), l.s(26)});
        const ImU32 cross = ImGui::IsItemHovered() ? ink : muted;
        const ImVec2 center = ImGui::GetItemRectMin();
        auto* dl = ImGui::GetWindowDrawList();
        dl->AddLine({center.x + l.s(9), center.y + l.s(9)}, {center.x + l.s(17), center.y + l.s(17)}, cross, l.s(1.5));
        dl->AddLine({center.x + l.s(17), center.y + l.s(9)}, {center.x + l.s(9), center.y + l.s(17)}, cross, l.s(1.5));
        ImGui::EndDisabled();
        if (close || (!writing && ImGui::IsWindowFocused() && ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            result = Result::Later;
        const float top = origin.y + l.s(36), foot = origin.y + height - l.s(72);
        ImGui::SetCursorScreenPos({mainX, top});
        ImGui::PushID(static_cast<int>(st.page));
        ImGui::BeginChild("##details", {mainWidth, foot - top - l.s(12)}, 0, ImGuiWindowFlags_NoSavedSettings);
        const auto& profiles = setup::radioProfiles();
        const auto& rig = st.profile();
        const bool hasInput = uniqueName(app.input_devices, st.draft.input),
                   hasOutput = uniqueName(app.output_devices, st.draft.output);
        const bool hasAudio = hasInput && hasOutput;
        const bool lostAudio = (st.draft.saveInput && !hasInput) || (st.draft.saveOutput && !hasOutput);
        auto heading = [&](const std::string& title, const std::string& body) {
            l.label(title, 26, ink, true);
            l.gap(2);
            l.label(body, 15, muted);
            l.gap(10);
        };
        switch (st.page) {
        case Page::Welcome:
            heading(L("要一起設定無線電嗎？"), L("精靈會帶你接好線、找出音效卡，再把無線電切到傳圖片用的模式。"));
            cableDiagram(166, Cabling::Usb, scale);
            l.gap(9);
            l.label(L("隨時可以從「設定」再打開精靈。"), 14, muted);
            break;
        case Page::Model:
            if (st.otherEditor) {
                st.otherPage(l, app, testModels_);
                break;
            }
            heading(L("你的無線電是哪一台？"), L("看看機身正面的型號。精靈會依照你選的機種，告訴你要接哪些線。"));
            for (int i = 0; i < static_cast<int>(profiles.size()); ++i) {
                const bool other = i == static_cast<int>(profiles.size()) - 1;
                const auto detail = profiles[i].hamlibId == 3085 ? L("USB 音效卡或 Wi-Fi")
                                    : other                      ? L("搜尋型號")
                                    : profiles[i].usbAudio       ? L("內建 USB 音效卡")
                                                                 : L("另接音效卡或介面盒");
                if (modelRow(l, i, other ? L("其他型號") : profiles[i].name, detail, i == st.modelIndex)) {
                    if (other) {
                        if (!st.isOther()) st.chooseModel(i);
                        st.otherEditor = true;
                    } else
                        st.chooseModel(i);
                }
            }
            break;
        case Page::Connect: {
            if (st.network) {
                if (setup::supportsIcomNetwork(st.profile())) st.networkMethodPicker(l);
                if (st.nativeNetwork)
                    st.icomPage(l, app, testIcomPort_);
                else
                    st.networkPage(l, app, testNetworkPort_);
                break;
            }
            if (st.guide) {
                st.guidePage(l);
                l.gap(4);
                if (l.button("identify-manual", L("改用手動選擇"))) {
                    st.guide.reset();
                    st.scan(app);
                } else if (st.guide->step != IdentificationStep::Connected) {
                    ImGui::SameLine();
                    if (l.button("identify-retry", L("重新比對"))) st.guide.emplace();
                }
                break;
            }
            const bool unsure = st.isOther() && st.wiring == Wiring::Unsure;
            const auto instructions = unsure ? L("如果有控制線，精靈會嘗試讀取無線電的頻率。沒有控制線也可以繼續設定聲音。")
                                      : rig.usbAudio ? L("打開無線電，用一條能傳資料的 USB 線，把無線電的 USB 插孔接到電腦。")
                                      : rig.name.find("FT-891") != std::string::npos
                                          ? L("FT-891 的 USB 線負責控制。聲音要另外經過介面盒，接到機背的 DATA 插孔。")
                                          : L("把介面盒接到電腦，再把聲音線接到無線電。要讓電腦切換模式，還要接上控制線。");
            heading(unsure ? L("尋找控制連線") : rig.usbAudio ? L("接上無線電") : L("接上介面盒"), instructions);
            const auto cable = rig.usbAudio                                   ? Cabling::Usb
                               : rig.name.find("FT-891") != std::string::npos ? Cabling::SeparateControl
                                                                              : Cabling::Interface;
            if (!unsure) {
                cableDiagram(108, cable, scale);
                l.gap(3);
                l.label(L("尋找控制連線"), 15, ink, true);
            }
            if (st.pending)
                l.label(L("精靈正在嘗試不同的連線速率，等無線電回覆。"), 14, muted);
            else if (st.draft.connection)
                l.label(connectionStatus(*st.draft.connection), 14, st.draft.connection->success ? accent : muted);
            if (!st.pending && !st.ports.empty()) {
                ImGui::SetNextItemWidth(std::min(l.s(240), ImGui::GetContentRegionAvail().x * .55f));
                if (ImGui::BeginCombo("##port", st.selectedPort.empty() ? L("自動尋找").c_str() : st.selectedPort.c_str())) {
                    if (ImGui::Selectable(L("自動尋找").c_str(), st.selectedPort.empty())) {
                        st.selectedPort.clear();
                        st.restrictPorts = false;
                        st.scan(app);
                    }
                    for (const auto& port : st.ports)
                        if (ImGui::Selectable(port.c_str(), port == st.selectedPort)) {
                            st.selectedPort = port;
                            st.scan(app);
                        }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
            }
            if (l.button("scan", L("重新尋找"), false, !st.pending)) st.scan(app);
            if (st.isOther() && st.wiring == Wiring::Unsure) {
                ImGui::SameLine();
                if (l.button("identify-retry", L("重新比對"))) {
                    st.cancel();
                    st.guide.emplace();
                }
            }
            break;
        }
        case Page::Audio: {
            heading(st.network && !st.nativeNetwork ? L("選擇網路的聲音裝置") : L("讓電腦找到無線電的聲音"),
                    st.network && st.nativeNetwork
                        ? L("直接連線可以讀取頻率、切換模式。收送聲音要另外接 USB 或音效卡，也可以稍後設定。")
                    : st.network ? L("先在遠端控制軟體設定聲音，再選與它相連的虛擬音效卡。接收和送出可以分開設定。")
                    : st.isOther() && st.wiring == Wiring::Unsure ? L("請確認接收和送出聲音要用的裝置。你可以分開選擇。")
                    : rig.usbAudio ? L("精靈會找名稱像 USB Audio CODEC 的裝置。請確認下面兩個方向都接對了。")
                                   : L("請選介面盒的聲音裝置。接收和送出可以顯示不同名稱。"));
            audioChoice(l, "input", L("接收聲音"), st.network ? L("電台的聲音會從哪個裝置進入 NBeeTV？") : L("無線電 → 電腦"),
                        app.input_devices, st.draft.input);
            l.gap(2);
            audioChoice(l, "output", L("送出聲音"), st.network ? L("NBeeTV 的聲音要從哪個裝置送回電台？") : L("電腦 → 無線電"),
                        app.output_devices, st.draft.output);
            l.gap(3);
            if (!hasAudio && !st.network) {
                const auto repeated = [](const std::vector<AudioDevice>& devices) {
                    return std::any_of(devices.begin(), devices.end(),
                                       [&](const auto& d) { return !uniqueName(devices, d.name); });
                };
                const bool ambiguous = repeated(app.input_devices) || repeated(app.output_devices);
                l.label(ambiguous ? L("有裝置同名。請先拔掉其他同名裝置，再按「重新尋找」。")
                                  : L("尚未找到合適的裝置。你可以自己選，或接好後再找一次。"),
                        14, muted);
            }
            if (st.network && !hasAudio) l.label(L("沒選的方向會沿用原本的音效設定。"), 14, muted);
            if (l.button("scan", L("重新尋找"))) st.pickAudio(app);
            break;
        }
        case Page::Mode: {
            const bool verified = st.draft.connection && st.draft.connection->success;
            const bool canSwitch = verified && !st.draft.manualMode &&
                                   (st.network ? (st.nativeNetwork ? st.icomAllowed(app, testIcomPort_)
                                                                   : st.networkAllowed(app, testNetworkPort_)) &&
                                                     st.draft.connection->supportsDataMode
                                               : app.live && (!rig.modeLabel.empty() || st.draft.connection->supportsDataMode));
            auto showNetworkPtt = [&] {
                if (st.network && !st.nativeNetwork && verified && st.networkPtt)
                    l.label(L("儲存後，發射時會透過這個網路連線控制收發（PTT）。"), 14, muted);
            };
            const std::string modeLabel = st.network && st.nativeNetwork ? "USB-D"
                                          : rig.modeLabel.empty()        ? L("數據上邊帶（PKTUSB）")
                                                                         : rig.modeLabel;
            const bool confirmed = st.draft.modeResult && st.draft.modeResult->success;
            if (confirmed) {
                heading(LF("無線電已確認模式為 %@。", {modeLabel}), L("確認下面的裝置後，按「儲存設定」回到主畫面。"));
                auto summary = [&](const std::string& label, const std::string& value) {
                    l.label(label, 13, muted);
                    l.label(value, 16, ink, true);
                    l.gap(3);
                };
                summary(L("電台型號"), rig.name + "   ·   " + st.draft.connection->port +
                                           (st.network ? "" : "   ·   " + std::to_string(st.draft.connection->baud) + " bps"));
                if (st.draft.saveInput) summary(L("接收聲音"), st.draft.input);
                if (st.draft.saveOutput) summary(L("送出聲音"), st.draft.output);
                if (!st.draft.saveInput && !st.draft.saveOutput) l.label(L("稍後設定音效卡"), 14, muted);
                if (lostAudio) l.label(L("先前選的音效卡已移除。請回上一步重新選擇。"), 14, muted);
                showNetworkPtt();
                break;
            }
            std::string body;
            if (canSwitch && st.network)
                body = LF("%@ 適合傳送電腦的聲音。可以透過網路切換，也可以使用電台的模式選單。", {modeLabel});
            else if (canSwitch)
                body = LF("%@ 適合傳送電腦的聲音。你可以讓電腦透過控制線（CAT）切換，或在機身上操作。", {modeLabel});
            else if (modeLabel == "USB-D")
                body = L("點一下無線電螢幕上的模式，選 USB，再點 DATA，直到螢幕顯示 USB-D。");
            else if (rig.modeLabel == "D-U")
                body = L("長按 BAND（MODE）選 DATA，把選單 08-12「DATA BFO」設為 USB，再看螢幕有沒有顯示 D-U。");
            else
                body = L("請在無線電的模式選單選擇上邊帶數據模式，常見名稱是 USB-D 或 DATA-U。");
            heading(L("短波各頻段統一用 USB"), body);
            if (canSwitch || !rig.modeLabel.empty() || (st.network && st.nativeNetwork)) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float w = ImGui::GetContentRegionAvail().x;
                ImGui::Dummy({w, l.s(74)});
                dl = ImGui::GetWindowDrawList();
                dl->AddRectFilled(p, {p.x + w, p.y + l.s(74)}, deep, l.s(8));
                dl->AddRect(p, {p.x + w, p.y + l.s(74)}, edge, l.s(8));
                dl->AddText(bold, l.s(28), {p.x + l.s(19), p.y + l.s(18)}, accent, modeLabel.c_str());
            }
            l.gap(4);
            if (st.pending)
                l.label(L("正在切換，等無線電回覆…"), 14, muted);
            else if (st.draft.modeResult)
                l.label(L("還沒確認模式。請看機身螢幕，或再試一次。"), 14, muted);
            if (canSwitch) {
                if (l.button("switch", LF("用電腦切到 %@", {modeLabel}), true, !st.pending))
                    st.switchMode(app, testNetworkPort_, testIcomPort_);
                ImGui::SameLine();
                if (l.button("manual", L("用機身按鍵設定"), false, !st.pending)) st.draft.manualMode = true;
            }
            l.label(L("如果還沒接好，可以先儲存，稍後再切換模式。"), 14, muted);
            showNetworkPtt();
            if (lostAudio) l.label(L("先前選的音效卡已移除。請回上一步重新選擇。"), 14, muted);
            break;
        }
        }
        ImGui::EndChild();
        ImGui::PopID();
        dl = ImGui::GetWindowDrawList();
        dl->AddLine({origin.x + railWidth, foot}, {origin.x + width, foot}, edge);
        ImGui::SetCursorScreenPos({mainX, foot + l.s(16)});
        if (st.page != Page::Welcome) {
            if (l.button("back", L("上一步"), false, !writing)) {
                st.cancel();
                if (st.page == Page::Model && st.otherEditor)
                    st.otherEditor = false;
                else if (st.page == Page::Connect && st.guide && st.guide->step != IdentificationStep::Connected) {
                    st.guide->step = static_cast<IdentificationStep>(static_cast<int>(st.guide->step) - 1);
                    st.guide->needsRetry = false;
                } else {
                    st.guide.reset();
                    st.page = static_cast<Page>(static_cast<int>(st.page) - 1);
                    if (st.page == Page::Model) st.otherEditor = st.isOther();
                    if (st.page == Page::Connect && !st.network && !st.draft.connection) st.scan(app);
                }
            }
        } else if (l.button("later", L("稍後再說")))
            result = Result::Later;
        if (st.page == Page::Model || st.page == Page::Connect) {
            ImGui::SameLine(0, l.s(10));
            // 可直接從型號頁走網路路徑，無須先掃描 USB 裝置。
            if (st.network) {
                if (l.button("network-usb", L("USB／介面盒"), false, st.page != Page::Model || st.modelReady()))
                    st.selectTransport(false, app);
            } else {
                if (l.button("network", L("Wi-Fi／網路線"), false, st.page != Page::Model || st.modelReady()))
                    st.selectTransport(true, app);
            }
        }
        const auto next = st.page == Page::Welcome ? L("開始設定") : st.page == Page::Mode ? L("儲存設定") : L("下一步");
        const bool manualConnect = st.page == Page::Connect && !(st.draft.connection && st.draft.connection->success);
        const bool deferAudio = st.page == Page::Audio && !hasInput && !hasOutput;
        auto caption = manualConnect ? L("用機身按鍵設定") : deferAudio ? L("稍後設定音效卡") : next;
        const bool choosingTransport = st.page == Page::Model && (!st.isOther() || st.otherEditor);
        if (choosingTransport) caption = st.network ? L("Wi-Fi／網路線") : L("USB／介面盒");
        const bool skipNetwork = st.network && manualConnect;
        if (skipNetwork) caption = L("稍後設定控制連線");
        const char* id = manualConnect              ? "manual"
                         : deferAudio               ? "audio-later"
                         : st.page == Page::Welcome ? "start"
                         : st.page == Page::Mode    ? "finish"
                                                    : "next";
        bool nextEnabled = !writing && !(st.page == Page::Mode && lostAudio);
        if (st.page == Page::Model) nextEnabled = st.modelReady();
        if (st.guide) {
            switch (st.guide->step) {
            case IdentificationStep::Connected:
                id = "identify-start";
                caption = L("已接好，開始比對");
                break;
            case IdentificationStep::Unplug:
                id = "identify-unplug";
                caption = L("已拔掉，檢查變化");
                break;
            case IdentificationStep::Replug:
                id = "identify-replug";
                caption = L("已插回，找出裝置");
                break;
            case IdentificationStep::Review:
                id = "identify-confirm";
                caption = L("確認使用這些裝置");
                nextEnabled = !st.guide->port.empty() || !st.guide->input.empty() || !st.guide->output.empty();
                break;
            }
        }
        ImGui::SetCursorScreenPos({mainX + mainWidth - l.buttonWidth(caption), foot + l.s(16)});
        if (l.button(id, caption, !skipNetwork, nextEnabled)) {
            switch (st.page) {
            case Page::Welcome:
                st.page = Page::Model;
                break;
            case Page::Model:
                if (st.isOther() && !st.otherEditor)
                    st.otherEditor = true;
                else
                    st.enterConnect(app);
                break;
            case Page::Connect:
                if (st.guide) {
                    st.advanceGuide(app);
                    break;
                }
                st.cancel();
                st.draft.manualMode = manualConnect;
                st.page = Page::Audio;
                st.pickAudio(app);
                break;
            case Page::Audio:
                st.draft.saveInput = hasInput;
                st.draft.saveOutput = hasOutput;
                st.page = Page::Mode;
                break;
            case Page::Mode:
                if ((st.draft.saveInput || st.draft.saveOutput) && app.live) {
                    app.input_devices = audio_inputs();
                    app.output_devices = audio_outputs();
                    if ((st.draft.saveInput && !uniqueName(app.input_devices, st.draft.input)) ||
                        (st.draft.saveOutput && !uniqueName(app.output_devices, st.draft.output)))
                        break;
                }
                result = Result::Finished;
                break;
            }
        }
        if (choosingTransport && hits_.contains("next")) hits_[st.network ? "network" : "network-usb"] = hits_["next"];
        if (st.network && st.page == Page::Connect && manualConnect && hits_.contains("manual"))
            hits_["network-skip"] = hits_["manual"];
        ImGui::PopFont();
        if (result != Result::None) {
            st.cancel();
            st.forgetPassword();
            st.visible = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(12);
    ImGui::PopStyleVar(6);
    return result;
}

} // namespace nbtvgui
