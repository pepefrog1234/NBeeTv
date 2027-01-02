#include "ui.hpp"

#include <algorithm>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include "ai_setup.h"
#include "i18n.hpp"
#include "recording.hpp"
#include "voice.hpp"
#include "imgui.h"
#include "misc/cpp/imgui_stdlib.h"
#include "startup.hpp"
#include "yyjson.h"

namespace nbtvgui {

namespace {

bool copy_mcp_config() {
    const auto path = nbtv::tools::executable_path();
    if (path.empty()) return false;
    auto* doc = yyjson_mut_doc_new(nullptr);
    if (!doc) return false;
    // Windows 的反斜線與 Linux 檔名裡可能出現的引號等都要依照 JSON 規則編碼。
    char* escaped = yyjson_mut_val_write(yyjson_mut_str(doc, path.c_str()), YYJSON_WRITE_NOFLAG, nullptr);
    yyjson_mut_doc_free(doc);
    if (!escaped) return false;
    const std::string config = std::string(R"({"mcpServers":{"nbeetv":{"command":)") + escaped + R"(,"args":["--mcp"]}}})";
    std::free(escaped);
    return SDL_SetClipboardText(config.c_str());
}

int mcp_port_number(const std::string& value) {
    if (value.empty() || value.size() > 5) return 0;
    int port = 0;
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, port);
    return parsed.ec == std::errc{} && parsed.ptr == end && port >= 1024 && port <= 65535 ? port : 0;
}

constexpr ImU32 rgb(unsigned hex, unsigned alpha = 255) { return IM_COL32((hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF, alpha); }

// 顏色照 macOS 版的 Theme.swift（版面稿的數值）
constexpr ImU32 kBackground = rgb(0x12151A);    // 視窗底色
constexpr ImU32 kText = rgb(0xE8ECF0);          // 主要文字
constexpr ImU32 kSecondary = rgb(0xADB6BF);     // 次要文字、標籤
constexpr ImU32 kTertiary = rgb(0x909AA5);      // 說明、停用
constexpr ImU32 kBar = rgb(0x1A1E24);           // 頂列與底列
constexpr ImU32 kBarBorder = rgb(0x0A0C0F);
constexpr ImU32 kPanel = rgb(0x1B2026);         // 面板
constexpr ImU32 kWell = rgb(0x0C0E11);          // 畫面區底色、分段選擇的軌道、輸入框
constexpr ImU32 kSeparator = rgb(0x2A3038);
constexpr ImU32 kButton = rgb(0x252B33);
constexpr ImU32 kButtonHover = rgb(0x2D343D);
constexpr ImU32 kButtonRing = rgb(0x3A424C);
constexpr ImU32 kDisabledFill = rgb(0x1E2329);
constexpr ImU32 kTrack = rgb(0x2B323B);         // 進度條與音量條的軌道
constexpr ImU32 kAside = rgb(0x161A1F);         // 右側欄
constexpr ImU32 kRx = rgb(0x44D6D6);            // 接收：青色
constexpr ImU32 kRxPill = rgb(0x14282B);
constexpr ImU32 kRxPillRing = rgb(0x1F6B6E);
constexpr ImU32 kTx = rgb(0xF9A870);            // 發射：橘色
constexpr ImU32 kSpotMatch = rgb(0x44D675);     // 同頻電台於本台發射期間回報收訊
constexpr ImU32 kTxInk = rgb(0x1D1206);         // 橘色底上的深色字
constexpr ImU32 kWaterfall = rgb(0x05070A);
constexpr ImU32 kPlaceholder = rgb(0x07090C);
constexpr ImU32 kMenu = rgb(0x20262D);
constexpr ImU32 kMenuSelected = rgb(0x2B323B);

ImTextureRef tex(SDL_Texture* texture) { return ImTextureRef(static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(texture))); }

/// 把使用者按到的事（開檔、存檔的對話框選好了）轉回主執行緒：SDL 的對話框可能在別的執行緒上回報。
/// done_many 有給的話是可以選很多個的對話框：選到的全部交給它；不然只把第一個交給 done。
struct DialogRequest {
    std::function<void(const std::string&)> done;
    std::function<void(const std::vector<std::string>&)> done_many;
};

void SDLCALL dialog_callback(void* userdata, const char* const* files, int) {
    std::unique_ptr<DialogRequest> request(static_cast<DialogRequest*>(userdata));
    if (files == nullptr || files[0] == nullptr) return;   // 出錯或按了取消
    if (request->done_many) {
        std::vector<std::string> paths;
        for (const char* const* file = files; *file != nullptr; ++file) paths.emplace_back(*file);
        on_main([done = request->done_many, paths] { done(paths); });
        return;
    }
    const std::string path = files[0];
    on_main([done = request->done, path] { done(path); });
}

std::string file_name(const std::string& path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

}  // namespace

UI::UI(App& app, SDL_Renderer* renderer, SDL_Window* window) : app_(app), renderer_(renderer), window_(window) {
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;   // 不留 imgui.ini
    io.LogFilename = nullptr;
    apply_style();
    canvas_buffer_ = app_.settings.canvas_text;
    reporter_draft_ = app_.reporter_message();
}

/// Dear ImGui 自己的元件（選單的項目、輸入框、捲軸）用的間距與顏色。每次都從預設值算起：放大倍率改了也不會愈乘愈大。
void UI::apply_style() {
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    style.ScaleAllSizes(scale_);
    style.WindowBorderSize = 0;
    style.WindowPadding = ImVec2(0, 0);
    style.AntiAliasedLines = true;
    style.AntiAliasedFill = true;
    style.FontSizeBase = 13.0f * scale_;
    ImGui::GetStyle() = style;
}

UI::~UI() {
    forget_muse_token();
    if (show_spots_) app_.set_spots_open(false);
    if (show_hamdv_spots_) app_.set_spots_open(false, App::SpotSource::hamdv);
    for (auto& [picture, cached] : textures_) SDL_DestroyTexture(cached.texture);
    if (waterfall_texture_ != nullptr) SDL_DestroyTexture(waterfall_texture_);
}

void UI::set_scale(float scale) {
    scale_ = std::max(0.5f, scale);
    apply_style();
}

/// 在一個跳出來的選單裡呼叫：按了 Esc 就把它關掉。Dear ImGui 要開鍵盤導覽才會自己處理 Esc，這個 app 沒有開。
void UI::close_popup_on_escape() {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
}

void UI::note_hit(const std::string& id, const Rect& rect) {
    if (record_hits) hits_[id] = rect;
}

std::optional<UI::HitRect> UI::rect_of(const std::string& id) const {
    if (id.starts_with("##wizard/")) {
        if (const auto hit = setup_wizard_.hit(id.c_str() + 9))
            return HitRect{hit->x, hit->y, hit->z, hit->w};
        return std::nullopt;
    }
    const auto found = hits_.find(id);
    if (found == hits_.end()) return std::nullopt;
    return HitRect{found->second.x, found->second.y, found->second.w, found->second.h};
}

std::vector<std::string> UI::hit_ids() const {
    std::vector<std::string> ids;
    for (const auto& hit : hits_) ids.push_back(hit.first);
    return ids;
}

void UI::load_fonts() {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    fonts_found_ = find_fonts(i18n::language());
    const auto load = [&io](const std::vector<FontFile>& chain) -> ImFont* {
        ImFont* font = nullptr;
        for (const FontFile& file : chain) {
            const FontData* data = font_data(file.path);
            if (data == nullptr || data->size > 0x7FFFFFFF) continue;
            ImFontConfig config;
            config.FontNo = static_cast<ImU32>(file.index);
            config.MergeMode = font != nullptr;    // 後面的字型補前面沒有的字（中文、日文）
            config.FontDataOwnedByAtlas = false;   // 字型檔是對應到記憶體的，一直都在，不必複製一份
            // Dear ImGui 的字級指的是「行高」（上緣到下緣），而各個字型的行高差很多：Noto Sans CJK 的行高是字身的 1.45 倍，
            // Arial 是 1.12 倍，同一個字級畫出來中文會比英文小一截。每個字型各放大「行高÷字身」倍，
            // 字級就變成字身的大小（和 macOS 版的字級同一個意思），接在一起的幾個字型畫出來一樣大。
            config.ExtraSizeScale = font_line_height_per_em(*data, file.index);
            ImFont* added = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(data->bytes), static_cast<int>(data->size), 14.0f, &config);
            if (font == nullptr) font = added;
        }
        return font;
    };
    regular_ = load(fonts_found_.regular);
    if (regular_ == nullptr) regular_ = io.Fonts->AddFontDefault();   // 一個字型檔都找不到：用 Dear ImGui 內附的（只有英文字母）
    bold_ = load(fonts_found_.bold);
    if (bold_ == nullptr) bold_ = regular_;
    mono_ = load(fonts_found_.mono);
    if (mono_ == nullptr) mono_ = regular_;
    mono_bold_ = load(fonts_found_.mono_bold);
    if (mono_bold_ == nullptr) mono_bold_ = mono_;
    io.FontDefault = regular_;
    CanvasLayer::set_fonts(fonts_found_.bold);
    VideoStamp::set_fonts(fonts_found_.mono_bold);
}

// ---------------------------------------------------------------- 元件

void UI::text(ImDrawList* dl, ImFont* font, float size, float x, float y, std::uint32_t color, const std::string& value) const {
    dl->AddText(font, S(size), ImVec2(std::round(x), std::round(y)), color, value.c_str());
}

float UI::text_width(ImFont* font, float size, const std::string& value) const {
    return font->CalcTextSizeA(S(size), FLT_MAX, 0.0f, value.c_str()).x;
}

std::string UI::fitted(ImFont* font, float size, const std::string& value, float max_width) const {
    if (text_width(font, size, value) <= max_width) return value;
    // 一次去掉一個字（UTF-8 的一個字可能是好幾個位元組）
    std::string cut = value;
    while (!cut.empty()) {
        cut.pop_back();
        while (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80) cut.pop_back();
        if (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0x80) != 0 && (static_cast<unsigned char>(cut.back()) & 0xC0) != 0xC0) continue;
        std::string candidate = cut;
        // 去掉了一個多位元組字的尾巴之後，開頭的那個位元組也要拿掉
        while (!candidate.empty() && (static_cast<unsigned char>(candidate.back()) & 0xC0) == 0xC0) candidate.pop_back();
        cut = candidate;
        if (text_width(font, size, cut + "…") <= max_width) return cut + "…";
    }
    return "…";
}

// 一段字照寬度折成幾行。中文、日文可以在任何兩個字之間換行（標點不放在行首，開頭的括號不放在行尾）；
// 英文、西班牙文只在空白的地方換行。Dear ImGui 自己的折行只認空白，中文一長串會整段擠到下一行。
std::vector<std::string> UI::wrap(ImFont* font, float size, const std::string& value, float max_width) const {
    // 先切成一個一個「不能從中間斷開」的小段
    struct Unit {
        std::string text;
        bool space = false;    // 是空白（行首行尾的空白不畫）
        bool newline = false;  // 原文裡的換行
    };
    const auto is_cjk = [](char32_t c) { return c >= 0x2E80 && !(c >= 0xFF61 && c <= 0xFF9F); };
    const auto closes = [](char32_t c) {
        for (const char32_t p : U"，。、；：！？）」』》〉】…,.;:!?)") {
            if (p != 0 && p == c) return true;
        }
        return false;
    };
    const auto opens = [](char32_t c) {
        for (const char32_t p : U"（「『《〈【(") {
            if (p != 0 && p == c) return true;
        }
        return false;
    };
    std::vector<Unit> units;
    char32_t previous = 0;   // 上一個字；0 表示這是開頭，或上一個是空白、換行
    for (std::size_t i = 0; i < value.size();) {
        const unsigned char lead = static_cast<unsigned char>(value[i]);
        const std::size_t length = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        char32_t code = lead < 0x80 ? lead : lead < 0xE0 ? (lead & 0x1F) : lead < 0xF0 ? (lead & 0x0F) : (lead & 0x07);
        for (std::size_t k = 1; k < length && i + k < value.size(); ++k) code = (code << 6) | (static_cast<unsigned char>(value[i + k]) & 0x3F);
        const std::string piece = value.substr(i, length);
        i += length;
        if (code == '\n') {
            units.push_back({"", false, true});
            previous = 0;
            continue;
        }
        if (code == ' ') {
            units.push_back({" ", true, false});
            previous = 0;
            continue;
        }
        // 和上一個字黏在一起（中間不能換行）：上一個字是開頭的括號、這個字是收尾的標點，或兩個都不是中日文（同一個單字）
        const bool attach = previous != 0 && (opens(previous) || closes(code) || (!is_cjk(previous) && !is_cjk(code)));
        if (attach) units.back().text += piece;
        else units.push_back({piece, false, false});
        previous = code;
    }
    std::vector<std::string> lines;
    std::string line;
    const auto flush = [&] {
        while (!line.empty() && line.back() == ' ') line.pop_back();
        lines.push_back(line);
        line.clear();
    };
    for (const Unit& unit : units) {
        if (unit.newline) {
            flush();
            continue;
        }
        if (unit.space) {
            if (!line.empty()) line += " ";
            continue;
        }
        if (!line.empty() && text_width(font, size, line + unit.text) > max_width) flush();
        line += unit.text;
    }
    if (!line.empty() || lines.empty()) flush();
    return lines;
}

float UI::paragraph_height(ImFont* font, float size, const std::string& value, float max_width) const {
    return static_cast<float>(wrap(font, size, value, max_width).size()) * S(size) * kLineSpacing;
}

/// 畫一段會折行的字，回傳畫了多高。centered：每一行各自置中。
float UI::paragraph(ImDrawList* dl, ImFont* font, float size, float x, float y, float max_width, std::uint32_t color, const std::string& value, bool centered) const {
    const std::vector<std::string> lines = wrap(font, size, value, max_width);
    const float line_height = S(size) * kLineSpacing;
    float line_y = y + (line_height - S(size)) / 2;
    for (const std::string& line : lines) {
        text(dl, font, size, centered ? x + (max_width - text_width(font, size, line)) / 2 : x, line_y, color, line);
        line_y += line_height;
    }
    return static_cast<float>(lines.size()) * line_height;
}

// 版面稿裡的線條圖示，照 macOS 版 Theme.swift 的路徑重畫。(x, y, w, h) 是顯示的範圍。
void UI::icon(ImDrawList* dl, Icon kind, float x, float y, float w, float h, std::uint32_t color, float line_width) const {
    const bool small = kind == Icon::pause || kind == Icon::play || kind == Icon::previous || kind == Icon::next;
    const float box_w = kind == Icon::chevrons ? 12.0f : small ? 12.0f : 16.0f;
    const float box_h = kind == Icon::chevrons ? 14.0f : small ? 12.0f : 16.0f;
    const float scale = std::min(w / box_w, h / box_h);
    const float ox = x + (w - box_w * scale) / 2, oy = y + (h - box_h * scale) / 2;
    const auto p = [&](float px, float py) { return ImVec2(ox + px * scale, oy + py * scale); };
    const float t = std::max(1.0f, line_width * scale);
    const auto line = [&](float x1, float y1, float x2, float y2) { dl->AddLine(p(x1, y1), p(x2, y2), color, t); };
    const auto poly = [&](std::initializer_list<ImVec2> points, bool closed) {
        dl->AddPolyline(points.begin(), static_cast<int>(points.size()), color, t, closed ? ImDrawFlags_Closed : ImDrawFlags_None);
    };
    switch (kind) {
    case Icon::settings:
        line(2, 4.5f, 8, 4.5f);
        line(12, 4.5f, 14, 4.5f);
        line(2, 11.5f, 4, 11.5f);
        line(8, 11.5f, 14, 11.5f);
        dl->AddCircle(p(10, 4.5f), 2 * scale, color, 0, t);
        dl->AddCircle(p(6, 11.5f), 2 * scale, color, 0, t);
        break;
    case Icon::download:
        line(8, 2, 8, 10);
        poly({p(4.5f, 7), p(8, 10.5f), p(11.5f, 7)}, false);
        line(2.5f, 13.5f, 13.5f, 13.5f);
        break;
    case Icon::camera:
        dl->AddRect(p(1.5f, 4), p(10.5f, 12), color, 1.5f * scale, t);
        poly({p(10.5f, 7), p(14.5f, 5), p(14.5f, 11), p(10.5f, 9)}, true);
        break;
    case Icon::microphone:
        dl->AddRect(p(5.5f, 1), p(10.5f, 9.5f), color, 2.5f * scale, t);
        dl->PathArcTo(p(8, 7), 5 * scale, 0, 3.14159265f);
        dl->PathStroke(color, t);
        line(8, 12, 8, 15);
        line(5, 15, 11, 15);
        break;
    case Icon::chevrons:
        poly({p(3, 5.5f), p(6, 2.5f), p(9, 5.5f)}, false);
        poly({p(3, 8.5f), p(6, 11.5f), p(9, 8.5f)}, false);
        break;
    case Icon::lock:
        dl->AddRect(p(3.5f, 7), p(12.5f, 13.5f), color, 1.5f * scale, t);
        dl->PathLineTo(p(5.5f, 7));
        dl->PathLineTo(p(5.5f, 5));
        dl->PathArcTo(p(8, 5), 2.5f * scale, 3.14159265f, 2 * 3.14159265f);
        dl->PathLineTo(p(10.5f, 7));
        dl->PathStroke(color, t);
        break;
    case Icon::video_file:
        dl->AddRect(p(2, 2.5f), p(14, 13.5f), color, 1.5f * scale, t);
        poly({p(6.6f, 5.8f), p(6.6f, 10.2f), p(10.4f, 8)}, true);
        break;
    case Icon::pause:
        dl->AddRectFilled(p(2, 1.5f), p(5, 10.5f), color, 0.8f * scale);
        dl->AddRectFilled(p(7, 1.5f), p(10, 10.5f), color, 0.8f * scale);
        break;
    case Icon::play:
        dl->AddTriangleFilled(p(3, 1.5f), p(10.5f, 6), p(3, 10.5f), color);
        break;
    case Icon::check:
        poly({p(3, 8.5f), p(6.5f, 12), p(13, 4.5f)}, false);
        break;
    case Icon::clock:
        dl->AddCircle(p(8, 8), 6 * scale, color, 0, t);
        poly({p(8, 4.8f), p(8, 8), p(10.3f, 9.5f)}, false);
        break;
    case Icon::image_file:   // 照影片檔那一個的外框畫的：框裡是太陽和山的輪廓
        dl->AddRect(p(2, 2.5f), p(14, 13.5f), color, 1.5f * scale, t);
        dl->AddCircle(p(5.8f, 6.1f), 1.1f * scale, color, 0, t);
        poly({p(2.6f, 11.4f), p(6.3f, 8.6f), p(8.6f, 10.4f), p(10.6f, 8.8f), p(13.4f, 11.2f)}, false);
        break;
    case Icon::previous:
        poly({p(7.5f, 2.5f), p(4, 6), p(7.5f, 9.5f)}, false);
        break;
    case Icon::next:
        poly({p(4.5f, 2.5f), p(8, 6), p(4.5f, 9.5f)}, false);
        break;
    }
}

void UI::tooltip(const std::string& value) {
    if (value.empty() || !ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled)) return;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10), S(7)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(6));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kMenu);
    ImGui::PushStyleColor(ImGuiCol_Border, kButtonRing);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    if (ImGui::BeginTooltip()) {
        ImGui::PushFont(regular_, 12.0f * scale_);
        ImGui::PushStyleColor(ImGuiCol_Text, kText);
        ImGui::PushTextWrapPos(S(340));
        ImGui::TextUnformatted(value.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::EndTooltip();
    }
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

/// 一般的按鈕：圓角的深色底加一圈邊。leading 是字前面的圖示，trailing 是字後面比較淡的一小段（「3 張」）。
bool UI::button(const char* id, const Rect& rect, const std::string& label, bool enabled, Icon* leading, const std::string& trailing, bool selected) {
    note_hit(id, rect);
    ImGui::SetCursorScreenPos(ImVec2(rect.x, rect.y));
    ImGui::BeginDisabled(!enabled);
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(rect.w, rect.h));
    const bool hovered = ImGui::IsItemHovered();
    ImGui::EndDisabled();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), enabled ? (selected ? kTx : hovered ? kButtonHover : kButton) : kDisabledFill, S(7));
    dl->AddRect(ImVec2(rect.x + 0.5f, rect.y + 0.5f), ImVec2(rect.right() - 0.5f, rect.bottom() - 0.5f), enabled ? kButtonRing : kSeparator, S(7));
    const ImU32 ink = !enabled ? kTertiary : selected ? kTxInk : kText;
    const float icon_w = leading != nullptr ? S(14) + S(6) : 0;
    const float trailing_w = trailing.empty() ? 0 : text_width(mono_, 11.5f, trailing) + S(7);
    const float label_w = text_width(regular_, 12.5f, label);
    float x = rect.x + (rect.w - icon_w - label_w - trailing_w) / 2;
    if (leading != nullptr) {
        icon(dl, *leading, x, rect.y + (rect.h - S(14)) / 2, S(14), S(14), ink);
        x += icon_w;
    }
    text(dl, regular_, 12.5f, x, rect.y + (rect.h - S(12.5f)) / 2 - S(1.5f), ink, label);
    if (!trailing.empty()) text(dl, mono_, 11.5f, x + label_w + S(7), rect.y + (rect.h - S(11.5f)) / 2 - S(1), kSecondary, trailing);
    return clicked && enabled;
}

/// 分段選擇（鏡頭／影片檔／圖片序列、填滿／完整、上／下）。回傳選到第幾段。
int UI::segmented(const char* id, const Rect& rect, const std::vector<std::string>& labels, int selected, bool enabled) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), kWell, S(7));
    const float pad = S(2), width = (rect.w - 2 * pad) / static_cast<float>(labels.size());
    int result = selected;
    ImGui::PushID(id);
    for (int i = 0; i < static_cast<int>(labels.size()); ++i) {
        const Rect cell{rect.x + pad + width * static_cast<float>(i), rect.y + pad, width, rect.h - 2 * pad};
        note_hit(std::string(id) + "/" + std::to_string(i), cell);
        ImGui::SetCursorScreenPos(ImVec2(cell.x, cell.y));
        ImGui::BeginDisabled(!enabled);
        if (ImGui::InvisibleButton(labels[static_cast<std::size_t>(i)].c_str(), ImVec2(cell.w, cell.h))) result = i;
        ImGui::EndDisabled();
        const bool active = i == selected;
        if (active) dl->AddRectFilled(ImVec2(cell.x, cell.y), ImVec2(cell.right(), cell.bottom()), rgb(0x3A424C), S(5.5f));
        ImFont* font = active ? bold_ : regular_;
        // 選項多、名稱又長的時候（別的語言）字略縮，不要蓋到隔壁那一格；最多縮到八成
        float size = 12.5f;
        const float room = cell.w - S(8), natural = text_width(bold_, size, labels[static_cast<std::size_t>(i)]);
        if (natural > room && natural > 0) size = std::max(10.0f, size * room / natural);
        const float w = text_width(font, size, labels[static_cast<std::size_t>(i)]);
        text(dl, font, size, cell.x + (cell.w - w) / 2, cell.y + (cell.h - S(size)) / 2 - S(1.5f), active ? kText : kSecondary, labels[static_cast<std::size_t>(i)]);
    }
    ImGui::PopID();
    return result;
}

/// 打勾的方格加文字。回傳有沒有被按（值由呼叫的人自己改）。
bool UI::checkbox(const char* id, float x, float y, const std::string& label, bool value) {
    const float box = S(15), gap = S(8);
    const float width = box + (label.empty() ? 0 : gap + text_width(regular_, 12.5f, label));
    note_hit(id, Rect{x, y, width, std::max(box, S(18))});
    ImGui::SetCursorScreenPos(ImVec2(x, y));
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(width, std::max(box, S(18))));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float by = y + (std::max(box, S(18)) - box) / 2;
    if (value) {
        dl->AddRectFilled(ImVec2(x, by), ImVec2(x + box, by + box), kRx, S(3.5f));
        icon(dl, Icon::check, x + S(1.5f), by + S(1.5f), box - S(3), box - S(3), rgb(0x0C1A1C), 2.2f);
    } else {
        dl->AddRectFilled(ImVec2(x, by), ImVec2(x + box, by + box), kWell, S(3.5f));
        dl->AddRect(ImVec2(x + 0.5f, by + 0.5f), ImVec2(x + box - 0.5f, by + box - 0.5f), kButtonRing, S(3.5f));
    }
    if (!label.empty()) text(dl, regular_, 12.5f, x + box + gap, by + (box - S(12.5f)) / 2 - S(1.5f), kText, label);
    return clicked;
}

/// 按了會跳出選單的鈕（右邊有上下兩個箭頭；locked 時換成鎖頭、不能按）。
bool UI::popup_button(const char* id, const Rect& rect, const std::string& label, bool enabled, Icon* leading, bool locked) {
    note_hit(id, rect);
    ImGui::SetCursorScreenPos(ImVec2(rect.x, rect.y));
    ImGui::BeginDisabled(!enabled || locked);
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(rect.w, rect.h));
    const bool hovered = ImGui::IsItemHovered();
    ImGui::EndDisabled();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool usable = enabled && !locked;
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), usable ? (hovered ? kButtonHover : kButton) : kDisabledFill, S(7));
    dl->AddRect(ImVec2(rect.x + 0.5f, rect.y + 0.5f), ImVec2(rect.right() - 0.5f, rect.bottom() - 0.5f), usable ? kButtonRing : kSeparator, S(7));
    float x = rect.x + S(10);
    if (leading != nullptr) {
        icon(dl, *leading, x, rect.y + (rect.h - S(14)) / 2, S(14), S(14), usable ? kText : kTertiary);
        x += S(14) + S(7);
    }
    const float right = rect.right() - S(10) - S(12);
    text(dl, regular_, 12.5f, x, rect.y + (rect.h - S(12.5f)) / 2 - S(1.5f), usable ? kText : kTertiary, fitted(regular_, 12.5f, label, right - x - S(6)));
    icon(dl, locked ? Icon::lock : Icon::chevrons, right, rect.y + (rect.h - S(13)) / 2, S(12), S(13), kTertiary);
    return clicked && usable;
}

/// 橫的滑桿。拖動時改 value，回傳這一圈有沒有改。
bool UI::slider(const char* id, const Rect& rect, double& value, double min, double max, std::uint32_t color) {
    note_hit(id, rect);
    ImGui::SetCursorScreenPos(ImVec2(rect.x, rect.y));
    ImGui::InvisibleButton(id, ImVec2(rect.w, rect.h));
    bool changed = false;
    if (ImGui::IsItemActive() && rect.w > 0) {
        const double fraction = std::clamp(static_cast<double>((ImGui::GetIO().MousePos.x - rect.x) / rect.w), 0.0, 1.0);
        const double next = min + (max - min) * fraction;
        changed = next != value;
        value = next;
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cy = rect.y + rect.h / 2, track = S(4);
    const float fraction = static_cast<float>(std::clamp((value - min) / (max - min), 0.0, 1.0));
    const float knob_x = rect.x + rect.w * fraction;
    dl->AddRectFilled(ImVec2(rect.x, cy - track / 2), ImVec2(rect.right(), cy + track / 2), kTrack, track / 2);
    dl->AddRectFilled(ImVec2(rect.x, cy - track / 2), ImVec2(knob_x, cy + track / 2), color, track / 2);
    dl->AddCircleFilled(ImVec2(knob_x, cy), S(6.5f), color);
    return changed;
}

void UI::level_bar(ImDrawList* dl, const Rect& rect, double fraction, std::uint32_t color) const {
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), kTrack, rect.h / 2);
    const float w = rect.w * static_cast<float>(std::clamp(fraction, 0.0, 1.0));
    if (w > 1) dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.x + w, rect.bottom()), color, rect.h / 2);
}

/// 回傳內容有沒有改。需要區分 Enter 與移開焦點時，用 submitted 取出送出事件。
bool UI::input_text(const char* id, const Rect& rect, std::string& value, const std::string& hint, bool mono,
                    bool uppercase, std::size_t max_length, bool* submitted) {
    note_hit(id, rect);
    const float font_size = 13.0f;
    ImGui::PushFont(mono ? mono_ : regular_, font_size * scale_);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(9), std::max(0.0f, (rect.h - ImGui::GetFontSize()) / 2)));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(6));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, kWell);
    ImGui::PushStyleColor(ImGuiCol_Border, kButtonRing);
    ImGui::PushStyleColor(ImGuiCol_Text, kText);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, kTertiary);
    ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, rgb(0x44D6D6, 90));
    ImGui::SetCursorScreenPos(ImVec2(rect.x, rect.y));
    ImGui::SetNextItemWidth(rect.w);
    ImGuiInputTextFlags flags = uppercase ? ImGuiInputTextFlags_CharsUppercase : ImGuiInputTextFlags_None;
    if (submitted) flags |= ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll;
    char buffer[256];
    const bool dynamic = max_length == std::string::npos;
    bool result;
    if (dynamic) {
        // 需要按字數驗證的欄位要保留完整草稿，避免貼上超長文字時套用被截斷的內容。
        result = ImGui::InputTextWithHint(id, hint.c_str(), &value, flags);
    } else {
        std::snprintf(buffer, sizeof buffer, "%s", value.c_str());
        const std::size_t capacity = max_length > 0 ? std::min(sizeof buffer, max_length + 1) : sizeof buffer;
        result = ImGui::InputTextWithHint(id, hint.c_str(), buffer, capacity, flags);
    }
    if (submitted) *submitted = result;
    const bool changed = submitted ? ImGui::IsItemEdited() : result;
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(3);
    ImGui::PopFont();
    if (changed && !dynamic) value = buffer;
    return changed;
}

SDL_Texture* UI::texture_for(const PicturePtr& picture) {
    if (!picture || renderer_ == nullptr) return nullptr;
    auto found = textures_.find(picture.get());
    if (found == textures_.end()) {
        // 貼圖和畫面一樣大（96×72；模式 4–7 與 15 的是 192×144）
        if (picture->width() <= 0 || picture->height() <= 0 || picture->rgb.size() < static_cast<std::size_t>(picture->size.rgb_bytes())) return nullptr;
        SDL_Texture* texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGB24, SDL_TEXTUREACCESS_STATIC, picture->width(), picture->height());
        if (texture == nullptr) return nullptr;
        SDL_UpdateTexture(texture, nullptr, picture->rgb.data(), picture->width() * 3);
        SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);   // 畫面的像素原樣放大，不內插
        found = textures_.emplace(picture.get(), CachedTexture{texture, frame_counter_, picture}).first;
    }
    found->second.used = frame_counter_;
    return found->second.texture;
}

/// 畫一張畫面（96×72 或 192×144）：像素原樣放大，不內插。沒有畫面時畫一塊底色。
/// Dear ImGui 的 SDL 繪圖後端預設把每一張貼圖都平滑內插，所以前後各放一個它提供的回呼，只有這一張改成不內插。
void UI::picture(ImDrawList* dl, const PicturePtr& picture, const Rect& rect, float rounding, int round_flags) {
    SDL_Texture* texture = texture_for(picture);
    if (texture == nullptr) {
        dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), kPlaceholder, rounding, round_flags);
        return;
    }
    const ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
    if (platform.DrawCallback_SetSamplerNearest != nullptr) dl->AddCallback(platform.DrawCallback_SetSamplerNearest);
    dl->AddImageRounded(tex(texture), ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, rounding, round_flags);
    if (platform.DrawCallback_SetSamplerLinear != nullptr) dl->AddCallback(platform.DrawCallback_SetSamplerLinear);
}

void UI::update_waterfall_texture() {
    if (renderer_ == nullptr) return;
    if (waterfall_texture_ == nullptr) {
        waterfall_texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, WaterfallStore::kWidth, WaterfallStore::kHeight);
        if (waterfall_texture_ == nullptr) return;
        SDL_SetTextureScaleMode(waterfall_texture_, SDL_SCALEMODE_LINEAR);
        SDL_SetTextureBlendMode(waterfall_texture_, SDL_BLENDMODE_NONE);
        waterfall_version_ = static_cast<std::uint64_t>(-1);
    }
    if (waterfall_version_ == app_.waterfall.version()) return;
    waterfall_version_ = app_.waterfall.version();
    SDL_UpdateTexture(waterfall_texture_, nullptr, app_.waterfall.pixels().data(), WaterfallStore::kWidth * 4);
}

/// 縮圖分兩行，讓接收模型名稱留在縮圖內。
void UI::draw_snr_badge(ImDrawList* dl, float x, float y, const App::ReceivedFrame& frame, float size, bool compact) const {
    const std::string first = compact ? App::snr_text(frame.snr_db) : App::frame_stamp(frame);
    const std::string second = compact ? App::frame_model_name(frame) : std::string();
    const float pad = S(size * 0.35f), line = S(size * 1.25f);
    const float w = std::max(text_width(mono_, size, first), text_width(mono_, size, second)) + 2 * pad;
    const float h = (second.empty() ? line : 2 * line) + S(2);
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), rgb(0x000000, 150), S(3));
    text(dl, mono_, size, x + pad, y + S(1), kText, first);
    if (!second.empty()) text(dl, mono_, size, x + pad, y + line, kText, second);
}

bool UI::handle_key_event(const SDL_KeyboardEvent& event) {
    if (!event.down || event.repeat) return false;
    if (recording_hotkey_) {
        if (!show_settings) {
            recording_hotkey_ = false;
            hotkey_rejected_ = false;
            return false;
        }
        const auto parsed = KeyShortcut::parse_key(event.key, event.mod);
        switch (parsed.action) {
        case KeyShortcut::ParseAction::shortcut:
            app_.settings.transmit_hotkey = parsed.shortcut;
            recording_hotkey_ = false;
            hotkey_rejected_ = false;
            app_.settings.save();
            return true;
        case KeyShortcut::ParseAction::clear:
            app_.settings.transmit_hotkey.reset();
            recording_hotkey_ = false;
            hotkey_rejected_ = false;
            app_.settings.save();
            return true;
        case KeyShortcut::ParseAction::cancel:
            recording_hotkey_ = false;
            hotkey_rejected_ = false;
            return true;
        case KeyShortcut::ParseAction::modifier_only:
            return true;
        case KeyShortcut::ParseAction::rejected:
            hotkey_rejected_ = true;
            return true;
        }
    }
    const bool want_text = ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().WantTextInput;
    if (setup_wizard_.active() || show_settings || modal_open_ || want_text) return false;
    if (!app_.settings.transmit_hotkey || !app_.settings.transmit_hotkey->matches(event.key, event.mod)) return false;
    return app_.handle_transmit_hotkey();
}

// ---------------------------------------------------------------- 整個視窗

void UI::draw(float width, float height) {
    ++frame_counter_;
    hits_.clear();
    modal_open_ = false;
    // 很久沒用到的貼圖還回去（「最近收到」最多 5000 張，只留看得到的那些）
    if (textures_.size() > 96) {
        for (auto it = textures_.begin(); it != textures_.end();) {
            if (frame_counter_ - it->second.used > 120) {
                SDL_DestroyTexture(it->second.texture);
                it = textures_.erase(it);
            } else {
                ++it;
            }
        }
    }
    update_waterfall_texture();

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(width, height));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNav);
    ImGui::PopStyleVar();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(width, height), kBackground);

    const float top = S(52), bottom = S(28), side = std::min(S(320), width * 0.36f);
    const auto lsb_warning = app_.lsb_warning_text();
    const float lsb_h = lsb_warning ? std::max(S(32), S(14) + paragraph_height(bold_, 12.5f, *lsb_warning, std::max(S(160), width - S(52)))) : 0;
    const Rect top_bar{0, 0, width, top}, bottom_bar{0, height - bottom, width, bottom};
    const Rect lsb_bar{0, height - bottom - lsb_h, width, lsb_h};
    const Rect aside{width - side, top, side, height - top - bottom - lsb_h};
    const Rect main{0, top, width - side, height - top - bottom - lsb_h};

    // 主要的區域：上面是畫面與兩個面板，下面是瀑布圖
    const float pad = S(20), gap = S(14);
    const float spectrum_h = std::clamp(main.h * 0.30f, S(150), S(250));
    const float upper_h = main.h - 2 * pad - gap - spectrum_h;
    const float content_w = main.w - 2 * pad;
    // 畫面是 4:3，下面有一條 46 高的說明列；高度不夠時畫面縮小，多出來的寬度給右邊的面板
    const float caption = S(46);
    float picture_w = content_w - gap - std::clamp(content_w * 0.36f, S(260), S(360));
    picture_w = std::min(picture_w, (upper_h - caption) * 4 / 3);
    picture_w = std::max(picture_w, S(240));
    const Rect picture_panel{main.x + pad, main.y + pad, picture_w, picture_w * 3 / 4 + caption};
    const float column_x = picture_panel.right() + gap, column_w = main.x + main.w - pad - column_x;
    const float signal_h = std::min(S(224), picture_panel.h * 0.47f);
    const Rect signal_panel{column_x, picture_panel.y, column_w, signal_h};
    const Rect recent_panel{column_x, picture_panel.y + signal_h + S(12), column_w, picture_panel.h - signal_h - S(12)};
    const Rect message{main.x + pad, picture_panel.bottom() + gap, content_w, S(28)};
    const bool show_message = app_.settings.reporter_enabled && voice::available();
    float spectrum_y = show_message ? message.bottom() + gap : message.y;
    if (app_.show_speaker_warning()) {
        // 喇叭狀態獨立於一般訊息；點警告即可選裝置，不擋住畫面或發射按鈕。
        const Rect warning{message.x, spectrum_y, content_w, S(26)};
        Icon gear = Icon::settings;
        const auto label = text_width(regular_, 12.5f, *app_.speaker_warning) <= content_w - S(44) ?
                           *app_.speaker_warning : L("語音未播放，請檢查喇叭設定");
        if (button("##speakerwarning", warning, label, true, &gear, {}, true)) show_settings = true;
        tooltip(*app_.speaker_warning + "\n" + L("設定"));
        spectrum_y = warning.bottom() + gap;
    }
    const Rect spectrum{main.x + pad, spectrum_y, content_w, main.bottom() - pad - spectrum_y};

    draw_picture_panel(picture_panel);
    draw_signal_panel(signal_panel);
    draw_recent_panel(recent_panel);
    if (show_message) draw_reporter_message(message);
    else reporter_draft_ = app_.reporter_message();
    draw_spectrum(spectrum);
    draw_recording_banner(spectrum);
    draw_side_panel(aside);
    draw_top_bar(top_bar);
    if (lsb_warning) draw_lsb_warning(lsb_bar, *lsb_warning);
    draw_bottom_bar(bottom_bar);
    float banner_y = main.y + S(10);
    if (modes::all().empty() && !app_.receiving_voice_only()) banner_y += draw_models_missing(Rect{main.x + pad, banner_y, content_w, 0}) + S(8);
    if (app_.ptt_warning) banner_y += draw_ptt_warning(Rect{main.x + pad, banner_y, content_w, 0}) + S(8);
    if (app_.show_legacy_model_notice) draw_legacy_model_notice(Rect{main.x + pad, banner_y, content_w, 0});

    draw_mode_menu();
    draw_schedule_menu();
    draw_cat_menu();
    draw_save_video_menu();
    draw_settings();
    if (setup_wizard_.active()) {
        const auto result = setup_wizard_.draw(app_, scale_, bold_);
        if (result != SetupWizard::Result::None) {
            app_.settings.setup_prompt_handled = true;
            if (result == SetupWizard::Result::Finished) {
                const auto old_input = app_.settings.input_device;
                const auto old_output = app_.settings.output_device;
                setup_wizard_.apply(app_.settings);
                if (app_.live && (app_.settings.input_device != old_input || app_.settings.output_device != old_output))
                    app_.devices_changed();
            }
            app_.settings.save();
        }
    }
    ImGui::End();
    if (show_spots_) draw_spots(App::SpotSource::freedv);
    if (show_hamdv_spots_) draw_spots(App::SpotSource::hamdv);
    if (!update_offer.empty() && !show_settings && !setup_wizard_.active()) draw_update_offer(width, height);
}

void UI::draw_update_offer(float width, float height) {
    const float w = std::min(S(480), width - S(36)), pad = S(16);
    const std::string body = LF("發現 NBeeTV %@。現在下載並安裝？驗證完成後會重新啟動，個人設定會保留。", {update_offer});
    const float body_height = paragraph_height(regular_, 14, body, w - 2 * pad);
    const float h = S(94) + body_height;
    ImGui::SetNextWindowPos(ImVec2(S(20), height - S(42) - h));
    ImGui::SetNextWindowSize(ImVec2(w, h));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, kBar);
    ImGui::Begin("##updateoffer", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
    const ImVec2 pos = ImGui::GetWindowPos();
    auto* dl = ImGui::GetWindowDrawList();
    text(dl, bold_, 14, pos.x + pad, pos.y + S(10), kText, L("軟體更新"));
    paragraph(dl, regular_, 14, pos.x + pad, pos.y + S(36), w - 2 * pad, kText, body);
    const float row = pos.y + h - S(42), gap = S(10);
    const float bw = (w - 2 * pad - gap) / 2;
    if (button("##updatelater", {pos.x + pad, row, bw, S(30)}, L("稍後"))) update_choice = false;
    if (button("##updatenow", {pos.x + pad + bw + gap, row, bw, S(30)}, L("下載並重新啟動"))) update_choice = true;
    ImGui::End();
    ImGui::PopStyleColor();
}

void UI::draw_top_bar(const Rect& rect) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), kBar);
    dl->AddLine(ImVec2(rect.x, rect.bottom() - 0.5f), ImVec2(rect.right(), rect.bottom() - 0.5f), kBarBorder);
    const float cy = rect.y + rect.h / 2;
    text(dl, bold_, 14.5f, rect.x + S(20), cy - S(9.5f), kText, window_title());
    if (voice::available()) {
        const float left = rect.x + S(34) + text_width(bold_, 14.5f, window_title());
        if (button("##spots", {left, cy - S(15), S(68), S(30)}, "Spots")) {
            show_spots_ = !show_spots_;
            spot_click_ = {};
            app_.set_spots_open(show_spots_);
        }
        tooltip("NBeeTV Spots · qso.freedv.org");
        if (button("##hamdvspots", {left + S(76), cy - S(15), S(76), S(30)}, "HamDV")) {
            show_hamdv_spots_ = !show_hamdv_spots_;
            hamdv_spot_click_ = {};
            app_.set_spots_open(show_hamdv_spots_, App::SpotSource::hamdv);
        }
        tooltip(L("HamDV 公開回報") + " · hamdv.rfcake.com");
    }

    // 中間的狀態：接收中／準備發射／發射中
    std::string state, detail;
    ImU32 dot = kRx, fill = kRxPill, ring = kRxPillRing, ink = kRx;
    if (app_.tx_phase == App::TxPhase::starting) {
        state = L("準備發射");
        dot = kTx;
        ink = kTx;
        fill = rgb(0x2B2118);
        ring = rgb(0x6E4A2C);
    } else if (app_.is_on_air()) {
        state = L("發射中");
        const auto active = app_.active_transmit_mode();
        const std::string mode_text = active == App::TransmitMode::picture ? L("影像")
            : voice::layout_title(app_.tx_voice_layout().value_or(app_.settings.voice_only_layout));
        detail = mode_text + "  " + App::clock_text(app_.tx_elapsed);
        fill = kTx;
        ring = kTx;
        ink = kTxInk;
        dot = kTxInk;
    } else if (modes::all().empty() && !app_.receiving_voice_only()) {
        // 一個模式的權重檔都找不到：收不了也發不了，不要寫「接收中」。原因與做法在主視窗上方那一條（draw_models_missing）
        state = L("缺少模型");
        dot = kTx;
        ink = kTx;
        fill = rgb(0x2B2118);
        ring = rgb(0x6E4A2C);
    } else if (app_.decoding_recording()) {
        state = L("解碼錄音檔");
        detail = std::to_string(static_cast<int>(std::floor(app_.recording_decode->progress * 100))) + "%";
    } else {
        state = L("接收中");
        if (app_.receiving_voice_only()) {
            const std::string layout = voice::layout_title(app_.reception_layout());
            detail = app_.voice_rx_synced ? layout + " · " + L("收到語音") : layout;
        } else if (app_.voice_rx_synced) {
            detail = L("影像＋語音") + (app_.sync_callsign.empty() ? "" : " · " + app_.sync_callsign);
        } else {
            detail = !app_.synced ? L("等待訊號") : app_.sync_callsign.empty() ? L("已同步") : LF("已同步 %@", {app_.sync_callsign});
        }
    }
    const bool on_air = app_.is_on_air();
    const float state_w = text_width(bold_, 13.5f, state);
    const float detail_w = detail.empty() ? 0 : text_width(on_air ? mono_bold_ : regular_, 13.5f, detail) + S(8);
    const float pill_w = S(14) + S(8) + S(8) + state_w + detail_w + S(14), pill_h = S(30);
    const float px = rect.x + (rect.w - pill_w) / 2, py = cy - pill_h / 2;
    dl->AddRectFilled(ImVec2(px, py), ImVec2(px + pill_w, py + pill_h), fill, pill_h / 2);
    dl->AddRect(ImVec2(px + 0.5f, py + 0.5f), ImVec2(px + pill_w - 0.5f, py + pill_h - 0.5f), ring, pill_h / 2);
    dl->AddCircleFilled(ImVec2(px + S(14) + S(4), cy), S(4), dot);
    text(dl, bold_, 13.5f, px + S(14) + S(16), cy - S(9), ink, state);
    if (!detail.empty()) text(dl, on_air ? mono_bold_ : regular_, 13.5f, px + S(14) + S(16) + state_w + S(8), cy - S(9), on_air ? kTxInk : kText, detail);

    // 右邊：設定、定時發射、CAT、我的呼號
    float x = rect.right() - S(16);
    const Rect settings_button{x - S(36), cy - S(15), S(36), S(30)};
    note_hit("##settings", settings_button);
    ImGui::SetCursorScreenPos(ImVec2(settings_button.x, settings_button.y));
    if (ImGui::InvisibleButton("##settings", ImVec2(settings_button.w, settings_button.h))) show_settings = !show_settings;
    const bool settings_hovered = ImGui::IsItemHovered();
    tooltip(L("設定"));
    dl->AddRectFilled(ImVec2(settings_button.x, settings_button.y), ImVec2(settings_button.right(), settings_button.bottom()), settings_hovered ? kButtonHover : kButton, S(7));
    dl->AddRect(ImVec2(settings_button.x + 0.5f, settings_button.y + 0.5f), ImVec2(settings_button.right() - 0.5f, settings_button.bottom() - 0.5f), kButtonRing, S(7));
    icon(dl, Icon::settings, settings_button.x + (settings_button.w - S(16)) / 2, settings_button.y + (settings_button.h - S(16)) / 2, S(16), S(16), kText);
    x = settings_button.x - S(10);

    const std::string summary = app_.schedule_summary();
    const bool armed = app_.schedule_armed || app_.scheduled_run;
    const float schedule_w = S(12) + S(14) + S(6) + text_width(regular_, 12.5f, summary) + S(12);
    const Rect schedule_button{x - schedule_w, cy - S(15), schedule_w, S(30)};
    note_hit("##schedule", schedule_button);
    ImGui::SetCursorScreenPos(ImVec2(schedule_button.x, schedule_button.y));
    if (ImGui::InvisibleButton("##schedule", ImVec2(schedule_button.w, schedule_button.h))) want_schedule_menu_ = true;
    const bool schedule_hovered = ImGui::IsItemHovered();
    schedule_anchor_ = schedule_button;
    dl->AddRectFilled(ImVec2(schedule_button.x, schedule_button.y), ImVec2(schedule_button.right(), schedule_button.bottom()),
                      armed ? kTx : (schedule_hovered ? kButtonHover : kButton), S(7));
    if (!armed) dl->AddRect(ImVec2(schedule_button.x + 0.5f, schedule_button.y + 0.5f), ImVec2(schedule_button.right() - 0.5f, schedule_button.bottom() - 0.5f), kButtonRing, S(7));
    icon(dl, Icon::clock, schedule_button.x + S(12), cy - S(7), S(14), S(14), armed ? kTxInk : kSecondary);
    text(dl, armed ? bold_ : regular_, 12.5f, schedule_button.x + S(12) + S(20), cy - S(8), armed ? kTxInk : kText, summary);
    x = schedule_button.x;
    if (app_.settings.uses_cat()) {
        cat_anchor_ = Rect{x - S(62), cy - S(15), S(52), S(30)};
        if (button("##cat", cat_anchor_, "CAT")) {
            ImGui::OpenPopup("##catmenu");
            // 只在使用者開啟面板時查詢，重繪與連線失敗都不會自動重試。
            if (!setup_wizard_.active()) app_.run_cat();
        }
        tooltip(L("CAT 電台控制"));
        x = cat_anchor_.x;
    }
    x -= S(16);

    const std::string call = app_.settings.callsign.empty() ? L("未設定") : app_.settings.callsign;
    const float call_w = text_width(mono_bold_, 13.5f, call);
    const float available = x - (px + pill_w) - S(10);
    if (available < call_w) return;
    text(dl, mono_bold_, 13.5f, x - call_w, cy - S(9), app_.settings.callsign.empty() ? kTertiary : kText, call);
    const std::string mine = L("我的呼號");
    const float mine_w = text_width(regular_, 12, mine);
    if (available >= call_w + S(9) + mine_w)
        text(dl, regular_, 12, x - call_w - S(9) - mine_w, cy - S(8), kSecondary, mine);
}

void UI::draw_bottom_bar(const Rect& rect) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), kBar);
    dl->AddLine(ImVec2(rect.x, rect.y + 0.5f), ImVec2(rect.right(), rect.y + 0.5f), kBarBorder);
    const float y = rect.y + (rect.h - S(11.5f)) / 2 - S(1.5f);
    float x = rect.x + S(16);
    const auto pair = [&](const std::string& label, const std::string& value) {
        text(dl, regular_, 11.5f, x, y, kTertiary, label);
        x += text_width(regular_, 11.5f, label) + S(10);
        const std::string shown = fitted(regular_, 11.5f, value, S(220));
        text(dl, regular_, 11.5f, x, y, kText, shown);
        x += text_width(regular_, 11.5f, shown) + S(22);
    };
    pair(L("音訊輸入"), app_.input_device_name);
    pair(L("音訊輸出"), app_.output_device_name);
    pair("PTT", app_.settings.ptt_summary());
    if (app_.notice) {
        // 要讓使用者看到的訊息：放在右邊，按一下就關掉
        const float available = rect.right() - S(16) - x;
        if (available > S(60)) {
            const std::string shown = fitted(regular_, 11.5f, *app_.notice, available);
            const float w = text_width(regular_, 11.5f, shown);
            ImGui::SetCursorScreenPos(ImVec2(rect.right() - S(16) - w, rect.y));
            const bool dismiss = ImGui::InvisibleButton("##notice", ImVec2(w, rect.h));
            tooltip(*app_.notice + "\n" + L("按一下關閉這則訊息"));
            text(dl, regular_, 11.5f, rect.right() - S(16) - w, y, kTx, shown);
            if (dismiss) app_.notice.reset();
        }
    }
}

/// PTT 的指令沒有成功、電台可能還按著：主視窗上方疊一條橘色的警告，按了「知道了」才消失。
float UI::draw_ptt_warning(const Rect& rect) {
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const std::string title = L("PTT 可能還按著"), body = *app_.ptt_warning, ok = L("知道了");
    const float ok_w = text_width(bold_, 12.5f, ok) + S(28);
    const float wrap = rect.w - S(32) - ok_w - S(16);
    const float body_h = paragraph_height(regular_, 12.5f, body, wrap);
    const float h = S(12) + S(22) + body_h + S(12);
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.y + h), kTx, S(9));
    text(dl, bold_, 13.5f, rect.x + S(16), rect.y + S(12), kTxInk, title);
    paragraph(dl, regular_, 12.5f, rect.x + S(16), rect.y + S(12) + S(22), wrap, kTxInk, body);
    const Rect button_rect{rect.right() - S(16) - ok_w, rect.y + (h - S(30)) / 2, ok_w, S(30)};
    note_hit("##pttwarning", button_rect);
    dl->AddRectFilled(ImVec2(button_rect.x, button_rect.y), ImVec2(button_rect.right(), button_rect.bottom()), kTxInk, S(7));
    text(dl, bold_, 12.5f, button_rect.x + (ok_w - text_width(bold_, 12.5f, ok)) / 2, button_rect.y + S(7), kTx, ok);
    ImGui::SetCursorScreenPos(ImVec2(button_rect.x, button_rect.y));
    if (ImGui::InvisibleButton("##pttwarning", ImVec2(button_rect.w, button_rect.h))) app_.ptt_warning.reset();
    return h;
}

/// 新舊模型過渡期一次性說明橫幅（非阻塞，不擋停止發射，設定與選單蓋在上面）。
float UI::draw_legacy_model_notice(const Rect& rect) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const std::string title = L("目前正處於新舊模型過渡期");
    const std::string body = L("你目前發射使用的是舊版影像模型，未來將會被新版模型取代並移除。接收端已同時支援新舊兩版模型，隨時可在「設定」中切換為新版模型。");
    const std::string switch_label = L("改用新版模型");
    const std::string ok_label = L("知道了");
    const bool can_switch = app_.tx_phase == App::TxPhase::idle && Models::shared().has_clean_room_models();
    const float ok_w = text_width(regular_, 12.5f, ok_label) + S(26);
    const float switch_w = can_switch ? text_width(bold_, 12.5f, switch_label) + S(26) : 0;
    const float buttons_w = ok_w + (can_switch ? switch_w + S(8) : 0);
    const float pad = S(16), mark = S(20);
    const float text_x = rect.x + pad + mark + S(12);
    const float wrap_w = std::max(S(140), rect.right() - pad - buttons_w - S(14) - text_x);
    const float body_h = paragraph_height(regular_, 12.5f, body, wrap_w);
    const float h = std::max(S(64), S(12) + S(22) + body_h + S(12));
    note_hit("##legacymodelnotice", Rect{rect.x, rect.y, rect.w, h});
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.y + h), kPanel, S(10));
    dl->AddRect(ImVec2(rect.x + 0.5f, rect.y + 0.5f), ImVec2(rect.right() - 0.5f, rect.y + h - 0.5f), kRxPillRing, S(10));
    // 資訊圓示
    const float cx = rect.x + pad + mark / 2, cy = rect.y + S(22);
    dl->AddCircleFilled(ImVec2(cx, cy), mark / 2, kRx);
    dl->AddCircleFilled(ImVec2(cx, cy - S(4.5f)), S(1.3f), kPanel);
    dl->AddLine(ImVec2(cx, cy - S(1.5f)), ImVec2(cx, cy + S(5.0f)), kPanel, S(2.0f));
    text(dl, bold_, 13.5f, text_x, rect.y + S(12), kText, title);
    paragraph(dl, regular_, 12.5f, text_x, rect.y + S(12) + S(22), wrap_w, kSecondary, body);
    const float by = rect.y + (h - S(30)) / 2;
    const Rect ok_rect{rect.right() - pad - ok_w, by, ok_w, S(30)};
    if (button("##dismisslegacynotice", ok_rect, ok_label)) app_.dismiss_legacy_model_notice();
    if (can_switch) {
        const Rect sw_rect{ok_rect.x - S(8) - switch_w, by, switch_w, S(30)};
        note_hit("##switchnewmodels", sw_rect);
        ImGui::SetCursorScreenPos(ImVec2(sw_rect.x, sw_rect.y));
        const bool clicked = ImGui::InvisibleButton("##switchnewmodels", ImVec2(sw_rect.w, sw_rect.h));
        const bool hovered = ImGui::IsItemHovered();
        dl->AddRectFilled(ImVec2(sw_rect.x, sw_rect.y), ImVec2(sw_rect.right(), sw_rect.bottom()), hovered ? rgb(0x5AE2E2) : kRx, S(7));
        text(dl, bold_, 12.5f, sw_rect.x + (sw_rect.w - text_width(bold_, 12.5f, switch_label)) / 2,
             sw_rect.y + (sw_rect.h - S(12.5f)) / 2 - S(1.5f), rgb(0x0C1A1C), switch_label);
        if (clicked) app_.switch_to_clean_room_models();
    }
    return h;
}

/// 偵測到電台為 LSB／LSB-D 模式時，顯示在主視窗下方（底列之上）的提醒列。
void UI::draw_lsb_warning(const Rect& rect, const std::string& message) {
    note_hit("##lsbwarning", rect);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), kTx);
    dl->AddLine(ImVec2(rect.x, rect.y + 0.5f), ImVec2(rect.right(), rect.y + 0.5f), kBarBorder);
    // 三角警告標誌
    const float tx = rect.x + S(16), cy = rect.y + rect.h / 2;
    dl->AddTriangleFilled(ImVec2(tx + S(7), cy - S(6.5f)), ImVec2(tx, cy + S(6.5f)), ImVec2(tx + S(14), cy + S(6.5f)), kTxInk);
    dl->AddLine(ImVec2(tx + S(7), cy - S(2.5f)), ImVec2(tx + S(7), cy + S(2.0f)), kTx, S(1.8f));
    dl->AddCircleFilled(ImVec2(tx + S(7), cy + S(4.3f)), S(1.0f), kTx);
    const float text_x = tx + S(22), wrap_w = std::max(S(160), rect.right() - S(16) - text_x);
    const float text_h = paragraph_height(bold_, 12.5f, message, wrap_w);
    paragraph(dl, bold_, 12.5f, text_x, rect.y + (rect.h - text_h) / 2, wrap_w, kTxInk, message);
}

/// 解錄音檔的進度與結果：疊在瀑布圖的下半，不擋住正在進來的畫面，也不擋住右側欄。解的時候可以停止；
/// 解完說明解出了什麼，可以存語音、關掉這一條（對應 macOS 版的 RecordingBanner）。
void UI::draw_recording_banner(const Rect& spectrum) {
    if (!app_.recording_decode) return;
    const App::RecordingDecode& decode = *app_.recording_decode;
    const bool running = decode.running();
    std::string title;
    std::vector<std::string> lines;
    if (running) {
        title = decode.total > 1 ? LF("正在解碼錄音檔（第 %d 個，共 %d 個）", {decode.number, decode.total}) : L("正在解碼錄音檔");
        std::string line = LF("「%@」%d%%", {decode.current.value_or(""), static_cast<int>(std::floor(decode.progress * 100))});
        const int pictures = app_.recording_pictures();
        if (pictures > 0) line += " · " + LF("已解出 %d 張畫面", {pictures});
        lines.push_back(line);
    } else {
        title = decode.stopped ? L("錄音檔沒有解完") : L("錄音檔解完了");
        int readable = 0;
        for (const App::RecordingResult& result : decode.results) readable += result.error ? 0 : 1;
        std::string summary = decode.results.size() == 1 ? LF("「%@」：%d 張畫面", {decode.results.front().name, decode.pictures()})
                                                         : LF("%d 個錄音檔：%d 張畫面", {static_cast<int>(decode.results.size()), decode.pictures()});
        if (decode.voice_seconds() > 0) summary += LF("，語音 %@", {App::clock_text(decode.voice_seconds())});
        if (readable > 0 || decode.results.size() > 1) lines.push_back(summary);
        if (decode.stopped) lines.push_back(LF("停下來的原因：%@；已經解出來的留著", {*decode.stopped}));
        for (const App::RecordingResult& result : decode.results) {
            if (result.error) lines.push_back(LF("「%@」讀不了：%@", {result.name, *result.error}));
        }
        if (readable > 0 && decode.pictures() == 0 && decode.voice_seconds() == 0) {
            lines.push_back(L("沒有解出畫面：錄音裡可能沒有這個 app 的訊號，或訊號太弱。"));
        }
        if (decode.voices() > 0) lines.push_back(L("語音存成 WAV 時，時間和錄音檔對得上。"));
    }
    struct Choice {
        const char* id;
        std::string label;
    };
    std::vector<Choice> choices;
    if (running) {
        choices.push_back({"##recordingstop", L("停止")});
    } else {
        if (decode.voices() > 0) choices.push_back({"##recordingvoice", L("儲存語音…")});
        choices.push_back({"##recordingclose", L("關閉")});
    }
    float buttons_w = 0;
    for (const Choice& choice : choices) buttons_w += text_width(regular_, 12.5f, choice.label) + S(28) + S(8);
    const float pad = S(16), mark = S(22);
    const float w = std::min(spectrum.w, S(760));
    const float x = spectrum.x + (spectrum.w - w) / 2;
    const float text_x = x + pad + mark + S(12);
    const float wrap = std::max(S(120), x + w - pad - buttons_w - S(8) - text_x);
    float body = S(20);
    for (const std::string& line : lines) body += S(4) + paragraph_height(regular_, 12, line, wrap);
    if (running) body += S(12);
    const float h = std::max(S(56), S(12) + body + S(12));
    const float y = spectrum.bottom() - S(22) - S(8) - h;   // 頻率刻度的上面
    note_hit("##recordingbanner", Rect{x, y, w, h});
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), kPanel, S(10));
    dl->AddRect(ImVec2(x + 0.5f, y + 0.5f), ImVec2(x + w - 0.5f, y + h - 0.5f), kRxPillRing, S(10));
    // 左邊的記號：解的時候是幾條聲波，解完是打勾（什麼都沒解出來是驚嘆號）
    const float mx = x + pad, my = y + h / 2;
    if (running) {
        const float heights[] = {0.35f, 0.7f, 1.0f, 0.6f, 0.3f};
        for (int i = 0; i < 5; ++i) {
            const float bx = mx + S(2) + static_cast<float>(i) * S(4.5f), half = heights[i] * mark / 2;
            dl->AddLine(ImVec2(bx, my - half), ImVec2(bx, my + half), kRx, S(2));
        }
    } else if (decode.pictures() > 0 || decode.voice_seconds() > 0) {
        dl->AddCircleFilled(ImVec2(mx + mark / 2, my), mark / 2, kRx);
        icon(dl, Icon::check, mx + S(4), my - mark / 2 + S(4), mark - S(8), mark - S(8), kPanel);
    } else {
        dl->AddCircle(ImVec2(mx + mark / 2, my), mark / 2 - S(1), kRx, 0, S(2));
        dl->AddLine(ImVec2(mx + mark / 2, my - S(5)), ImVec2(mx + mark / 2, my + S(2)), kRx, S(2));
        dl->AddCircleFilled(ImVec2(mx + mark / 2, my + S(5.5f)), S(1.3f), kRx);
    }
    float ty = y + S(12);
    text(dl, bold_, 13.5f, text_x, ty, kText, title);
    ty += S(20);
    for (const std::string& line : lines) {
        ty += S(4);
        ty += paragraph(dl, regular_, 12, text_x, ty, wrap, kSecondary, line);
    }
    if (running) level_bar(dl, Rect{text_x, ty + S(6), std::min(wrap, S(360)), S(5)}, decode.progress, kRx);
    // 右邊的按鈕
    float bx = x + w - pad;
    for (auto it = choices.rbegin(); it != choices.rend(); ++it) {
        const float bw = text_width(regular_, 12.5f, it->label) + S(28);
        bx -= bw;
        if (button(it->id, Rect{bx, my - S(15), bw, S(30)}, it->label)) {
            if (std::strcmp(it->id, "##recordingstop") == 0) app_.stop_recording_decode();
            else if (std::strcmp(it->id, "##recordingvoice") == 0) save_recording_voice();
            else app_.dismiss_recording_decode();
        }
        bx -= S(8);
    }
}

/// 一個模式的權重檔都找不到（模式鈕是灰的、按不開，收發都不能用）：主視窗上方疊一條橘色的說明，一直留著。
/// 最常見的原因是下載的壓縮檔沒有整個解開——直接從壓縮檔裡面開啟，或只把執行檔拿出來——所以把做法與找過的位置都寫出來。
/// 回傳這一條有多高。
float UI::draw_models_missing(const Rect& rect) {
    // 畫在主視窗這一層（不是最上層）：設定面板與選單打開時蓋在它上面，不會被它擋住
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const std::string title = L("找不到模型的權重檔");
    const std::string body = L("這個程式要和 models 資料夾放在一起才能收發。請把下載的壓縮檔整個解開（不要直接從壓縮檔裡面開啟），再從解開的資料夾開啟 nbtv-gui。");
    const float wrap_w = rect.w - S(32);
    // 找過的位置：路徑中間沒有空白，照寬度一個字一個字折（wrap 不會把一個單字從中間斷開）
    std::vector<std::string> where;
    {
        const std::string value = LF("找過的位置：%@", {modes::model_folder()});
        std::string line;
        for (std::size_t i = 0; i < value.size();) {
            const unsigned char lead = static_cast<unsigned char>(value[i]);
            const std::size_t length = std::min<std::size_t>(lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4, value.size() - i);
            const std::string piece = value.substr(i, length);
            i += length;
            if (!line.empty() && text_width(regular_, 11.5f, line + piece) > wrap_w) {
                where.push_back(line);
                line.clear();
            }
            line += piece;
        }
        if (!line.empty()) where.push_back(line);
    }
    const float body_h = paragraph_height(regular_, 12.5f, body, wrap_w);
    const float where_line = S(11.5f) * kLineSpacing;
    const float h = S(12) + S(22) + body_h + S(4) + static_cast<float>(where.size()) * where_line + S(12);
    note_hit("##modelsmissing", Rect{rect.x, rect.y, rect.w, h});   // 不是可以按的元件：測試用它知道這一條有畫出來、畫在哪裡
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.y + h), kTx, S(9));
    text(dl, bold_, 13.5f, rect.x + S(16), rect.y + S(12), kTxInk, title);
    float y = rect.y + S(12) + S(22);
    y += paragraph(dl, regular_, 12.5f, rect.x + S(16), y, wrap_w, kTxInk, body) + S(4);
    for (const std::string& line : where) {
        text(dl, regular_, 11.5f, rect.x + S(16), y + (where_line - S(11.5f)) / 2, kTxInk, line);
        y += where_line;
    }
    return h;
}

// ---------------------------------------------------------------- 左邊：畫面、訊號、最近收到、瀑布圖

void UI::draw_picture_panel(const Rect& rect) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool on_air = app_.is_on_air(), starting = app_.tx_phase == App::TxPhase::starting;
    const float radius = S(10), caption = S(46);
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), kPanel, radius);
    const Rect image{rect.x + 1, rect.y + 1, rect.w - 2, rect.h - caption - 1};
    note_hit("##picture", image);   // 不是可以按的元件：測試用它知道主畫面畫在哪裡
    dl->AddRectFilled(ImVec2(image.x, image.y), ImVec2(image.right(), image.bottom()), kWell, radius, ImDrawFlags_RoundTop);
    const float caption_y = rect.bottom() - caption;
    const float text_y = caption_y + (caption - S(17)) / 2 - S(2);

    const auto placeholder = [&](const std::string& title, const std::string& body) {
        const float tw = text_width(bold_, 15, title);
        text(dl, bold_, 15, image.x + (image.w - tw) / 2, image.y + image.h / 2 - S(20), kText, title);
        paragraph(dl, regular_, 12, image.x + S(8), image.y + image.h / 2 + S(2), image.w - S(16), kSecondary, body, true);
    };

    if (on_air || starting) {
        // 發射：正在送出的那一張（壓縮後對方會看到的樣子）；純語音／暫停影像時顯示即時調變波形。
        const bool speech_only = app_.active_transmit_mode() != App::TransmitMode::picture;
        const bool switching = app_.switching_pause_voice();
        const bool paused = switching || app_.picture_pause() == App::PicturePause::paused;
        const auto voice_layout = app_.tx_voice_layout().value_or(app_.settings.voice_only_layout);
        if (paused) {
            const auto title = switching ? L("切換語音中…") : voice::layout_title(voice_layout);
            const auto detail = starting ? L("準備發射")
                : app_.tx_phase == App::TxPhase::stopping ? L("語音收尾中")
                : switching ? std::string()
                : voice_only(voice_layout) ? L("純語音發射中") : L("影像已暫停，語音持續發射");
            draw_tx_waveform(dl, image, radius, title, detail, !switching && app_.tx_phase == App::TxPhase::transmitting);
        } else if (speech_only) {
            const auto detail = starting ? L("準備發射") : app_.tx_phase == App::TxPhase::stopping ? L("語音收尾中") : L("純語音發射中");
            draw_tx_waveform(dl, image, radius, voice::layout_title(voice_layout), detail, app_.tx_phase == App::TxPhase::transmitting);
        } else if (app_.tx_preview) {
            picture(dl, app_.tx_preview, image, radius, ImDrawFlags_RoundTop);
        } else {
            placeholder(L("準備發射"), L("正在處理第一張畫面"));
        }
        dl->AddRect(ImVec2(rect.x + 1, rect.y + 1), ImVec2(rect.right() - 1, rect.bottom() - 1), kTx, radius, S(2));
        float x = rect.x + S(14);
        text(dl, mono_bold_, 17, x, text_y, kText, app_.settings.callsign);
        x += text_width(mono_bold_, 17, app_.settings.callsign) + S(14);
        const float note_y = caption_y + (caption - S(12)) / 2 - S(1.5f);
        if (speech_only || paused) {
            const std::string band = voice::voice_band_text(voice_layout);
            const float band_w = text_width(mono_, 12, band);
            const float band_x = rect.right() - S(14) - band_w;
            const std::string info = switching ? L("切換語音中…") : voice::layout_title(voice_layout);
            text(dl, regular_, 12, x, note_y, kSecondary, fitted(regular_, 12, info, std::max(0.0f, band_x - S(12) - x)));
            if (band_x > x) text(dl, mono_, 12, band_x, note_y, kSecondary, band);
        } else {
            const std::string note = L("對方收到的樣子（沒有雜訊時）");
            const float note_w = text_width(regular_, 12, note);
            const float note_x = rect.right() - S(14) - note_w;
            if (const ModeInfo* mode = app_.tx_mode()) {
                const std::string info = app_.tx_frame_number > 0 ? mode->label() + " · " + LF("第 %d 張", {app_.tx_frame_number}) : mode->label();
                text(dl, regular_, 12, x, note_y, kSecondary, fitted(regular_, 12, info, std::max(0.0f, note_x - S(12) - x)));
            }
            if (note_x > x) text(dl, regular_, 12, note_x, note_y, kSecondary, note);
        }
        return;
    }

    const App::ReceivedFrame* frame = app_.displayed_frame();
    if (frame != nullptr) {
        picture(dl, frame->picture, image, radius, ImDrawFlags_RoundTop);
        if (app_.settings.show_frame_snr) draw_snr_badge(dl, image.x + S(10), image.y + S(10), *frame, 13, false);
    } else if (app_.receiving_voice_only()) {
        draw_voice_waterfall(dl, image, radius);
        const float info_y = caption_y + (caption - S(12.5f)) / 2 - S(1.5f);
        if (app_.voice_rx_snr_db) {
            float x = rect.x + S(14);
            const std::string snr = L("訊雜比") + "  " + App::db_text(*app_.voice_rx_snr_db);
            text(dl, mono_, 12.5f, x, info_y, kText, snr);
            if (app_.voice_rx_synced && app_.voice_rx_tuning) {
                x += text_width(mono_, 12.5f, snr) + S(8);
                text(dl, mono_, 12, x, caption_y + (caption - S(12)) / 2 - S(1.5f), kSecondary, "· " + App::offset_text(app_.voice_rx_tuning->offset_hz));
            }
        } else {
            text(dl, regular_, 12.5f, rect.x + S(14), info_y, kSecondary, L("訊雜比") + "  —");
        }
        if (!app_.selecting_video_frames) return;
    } else if (modes::all().empty()) {
        placeholder(L("缺少模型"), L("找不到模型的權重檔"));
    } else {
        placeholder(L("等待訊號"), L("偵測到同步訊號後會自動解碼並顯示畫面"));
    }

    // 說明列右邊的兩個按鈕
    Icon download = Icon::download, video = Icon::video_file;
    const auto sequence_size = app_.selecting_video_frames ? app_.video_frame_ids.size() : app_.displayed_sequence().size();
    const bool enough_frames = sequence_size >= (app_.selecting_video_frames ? 1U : 2U);
    const std::string save_image_label = L("儲存圖片"), save_video_label = app_.exporting_video ? L("儲存中…") : L("儲存影片");
    const std::string count = enough_frames && !app_.exporting_video ? LF("%d 張", {static_cast<int>(sequence_size)}) : std::string();
    const float image_w = S(14) + S(6) + text_width(regular_, 12.5f, save_image_label) + S(24);
    const float video_w = S(14) + S(6) + text_width(regular_, 12.5f, save_video_label) + (count.empty() ? 0 : text_width(mono_, 11.5f, count) + S(7)) + S(24);
    const Rect image_button{rect.right() - S(12) - image_w, caption_y + (caption - S(30)) / 2, image_w, S(30)};
    const Rect video_button{image_button.x - S(8) - video_w, image_button.y, video_w, S(30)};
    const bool can_save_video = enough_frames && !app_.exporting_video && FileSource::ffmpeg_available();
    // 按了先跳出一小塊選項（要不要印上訊雜比），在那裡按「儲存…」才開存檔的對話框（見 draw_save_video_menu）
    if (!want_save_video_menu_ && !ImGui::IsPopupOpen("##savevideomenu")) save_video_anchor_ = video_button;
    if (button("##savevideo", video_button, save_video_label, can_save_video, &video, count)) want_save_video_menu_ = true;
    if (app_.exporting_video) tooltip(L("正在存影片檔"));
    else if (!app_.selecting_video_frames && sequence_size < 2) tooltip(LF("這一張前後沒有連續收到的畫面：同一個呼號、空檔不到 %d 秒的才能串成影片", {static_cast<int>(App::kSequenceGapSeconds)}));
    else if (!FileSource::ffmpeg_available()) tooltip(L("要存成影片，這台電腦要先裝 ffmpeg"));
    else if (app_.selecting_video_frames) tooltip(L("按接收順序匯出所選畫面"));
    else tooltip(LF("把這一段連續收到的 %d 張串成影片檔（.mp4）：同一個呼號，兩張之間的空檔不到 %d 秒", {static_cast<int>(sequence_size), static_cast<int>(App::kSequenceGapSeconds)}));
    if (button("##saveimage", image_button, save_image_label, frame != nullptr, &download)) save_image();

    // 說明列左邊：呼號、模式、第幾張、時間
    const float limit = video_button.x - S(12);
    if (frame != nullptr) {
        float x = rect.x + S(14);
        const std::string call = frame->callsign.empty() ? "—" : frame->callsign;
        text(dl, mono_bold_, 17, x, text_y, kText, call);
        x += text_width(mono_bold_, 17, call) + S(14);
        const std::string tag = contact_tag_text(frame->contact_tag);
        if (!tag.empty()) {
            const float tag_w = text_width(mono_bold_, 12, tag);
            if (x + tag_w <= limit) {
                text(dl, mono_bold_, 12, x, caption_y + (caption - S(12)) / 2 - S(1.5f), kText, tag);
                x += tag_w + S(12);
            } else {
                // 窄視窗仍要看得到完整的 QSY 頻率。
                const float tx = image.x + S(12), ty = image.bottom() - S(28);
                dl->AddRectFilled(ImVec2(tx, ty), ImVec2(tx + tag_w + S(12), ty + S(20)), kWell, S(4));
                text(dl, mono_bold_, 12, tx + S(6), ty + S(3), kText, tag);
            }
        }
        std::string info = LF("模式 %d", {frame->mode_id});
        if (const ModeInfo* mode = modes::find(frame->mode_id)) info = mode->label();
        if (frame->hq_groups > 0) info += " · " + LF("已收 %d/%d 組", {frame->hq_received, frame->hq_groups});
        if (frame->sequence >= 0) info += " · " + LF("第 %d 張", {frame->sequence + 1});
        info += " · " + schedule::time_text(frame->time);
        text(dl, regular_, 12, x, caption_y + (caption - S(12)) / 2 - S(1.5f), kSecondary, fitted(regular_, 12, info, limit - x));
    } else if (!app_.receiving_voice_only()) {
        text(dl, regular_, 12.5f, rect.x + S(14), caption_y + (caption - S(12.5f)) / 2 - S(1.5f), kSecondary,
             fitted(regular_, 12.5f, L("尚未收到畫面"), limit - rect.x - S(14)));
    }
}

void UI::draw_voice_waterfall(ImDrawList* dl, const Rect& image, float radius) const {
    const auto layout = app_.reception_layout();
    const bool synced = app_.voice_rx_synced;
    const float axis_h = S(22);
    const float fall_bottom = std::max(image.y, image.bottom() - axis_h);

    dl->AddRectFilled(ImVec2(image.x, image.y), ImVec2(image.right(), image.bottom()), kWaterfall, radius, ImDrawFlags_RoundTop);
    dl->PushClipRect(ImVec2(image.x, image.y), ImVec2(image.right(), image.bottom()), true);
    if (waterfall_texture_ != nullptr) {
        const float lines = std::min(static_cast<float>(WaterfallStore::kHeight), image.h / scale_);
        dl->AddImageRounded(tex(waterfall_texture_), ImVec2(image.x, image.y), ImVec2(image.right(), image.bottom()),
                            ImVec2(0, 0), ImVec2(1, lines / WaterfallStore::kHeight), IM_COL32_WHITE, radius, ImDrawFlags_RoundTop);
    }

    const auto x_of = [&](double hz) { return image.x + image.w * static_cast<float>(hz / kSpectrumMaxHz); };
    // 500 Hz 垂直格線
    for (int i = 1; i < 6; ++i) {
        const float gx = x_of(i * 500.0);
        dl->AddLine(ImVec2(gx, image.y), ImVec2(gx, fall_bottom), rgb(0xFFFFFF, 20), 1.0f);
    }
    // 語音通帶標示（半透明底色＋左右兩條青色界線）
    const float x_low = x_of(voice::voice_low_hz(layout));
    const float x_high = x_of(voice::voice_high_hz(layout));
    dl->AddRectFilled(ImVec2(x_low, image.y), ImVec2(x_high, fall_bottom), rgb(0x44D6D6, synced ? 26 : 14));
    const ImU32 edge_color = rgb(0x44D6D6, synced ? 216 : 174);
    const float edge_w = synced ? S(1.5f) : S(1.0f);
    dl->AddLine(ImVec2(x_low, image.y), ImVec2(x_low, fall_bottom), edge_color, edge_w);
    dl->AddLine(ImVec2(x_high, image.y), ImVec2(x_high, fall_bottom), edge_color, edge_w);

    // 底部頻率刻度條
    dl->AddRectFilled(ImVec2(image.x, fall_bottom), ImVec2(image.right(), image.bottom()), rgb(0x05070A, 214));
    dl->AddLine(ImVec2(image.x, fall_bottom), ImVec2(image.right(), fall_bottom), rgb(0xFFFFFF, 26), 1.0f);
    const float label_y = fall_bottom + (axis_h - S(10.5f)) / 2 - S(1.0f);
    for (int hz = 0; hz <= 3000; hz += 500) {
        const std::string label = hz == 3000 ? "3000 Hz" : std::to_string(hz);
        const float w = text_width(mono_, 10.5f, label);
        const float x = hz == 0 ? image.x + S(6) : hz == 3000 ? image.right() - S(6) - w : x_of(hz) - w / 2;
        text(dl, mono_, 10.5f, x, label_y, kSecondary, label);
    }

    // 頂部半透明狀態膠囊（左上狀態＋右上頻段）
    const float inset = S(10), pill_h = S(24), pill_pad = S(9);
    const std::string band = voice::voice_band_text(layout);
    const float band_pill_w = text_width(mono_, 11.0f, band) + S(16);
    const float band_x = image.right() - inset - band_pill_w;
    dl->AddRectFilled(ImVec2(band_x, image.y + inset), ImVec2(band_x + band_pill_w, image.y + inset + pill_h), rgb(0x000000, 158), S(5));
    dl->AddRect(ImVec2(band_x, image.y + inset), ImVec2(band_x + band_pill_w, image.y + inset + pill_h), rgb(0x44D6D6, 82), S(5), 1.0f);
    text(dl, mono_, 11.0f, band_x + S(8), image.y + inset + (pill_h - S(11.0f)) / 2 - S(1.0f), kRx, band);

    const std::string title = voice::layout_title(layout);
    const std::string tuning = app_.voice_tuning_text();
    const std::string status = synced ? L("收到語音") : tuning.empty() ? L("等待訊號") : tuning;
    const ImU32 status_color = synced ? kRx : tuning.empty() ? kSecondary : kTx;
    const float dot_w = S(6), gap = S(6);
    const float title_w = text_width(bold_, 12.0f, title);
    const float sep_w = text_width(regular_, 12.0f, "·");
    const float max_pill_w = std::max(S(80), band_x - S(8) - (image.x + inset));
    const float max_status_w = std::max(0.0f, max_pill_w - 2 * pill_pad - dot_w - 3 * gap - title_w - sep_w);
    const std::string shown_status = fitted(regular_, 12.0f, status, max_status_w);
    const float status_w = text_width(regular_, 12.0f, shown_status);
    const float left_pill_w = std::min(max_pill_w, 2 * pill_pad + dot_w + gap + title_w + (shown_status.empty() ? 0 : 2 * gap + sep_w + status_w));
    const float px = image.x + inset, py = image.y + inset;
    dl->AddRectFilled(ImVec2(px, py), ImVec2(px + left_pill_w, py + pill_h), rgb(0x000000, 174), S(5));
    dl->AddRect(ImVec2(px, py), ImVec2(px + left_pill_w, py + pill_h), synced ? rgb(0x44D6D6, 140) : rgb(0xFFFFFF, 36), S(5), 1.0f);
    const float cy = py + pill_h / 2;
    if (synced) dl->AddCircleFilled(ImVec2(px + pill_pad + dot_w / 2, cy), dot_w / 2, kRx);
    else dl->AddCircle(ImVec2(px + pill_pad + dot_w / 2, cy), dot_w / 2, kSecondary, 0, S(1.2f));
    float cx = px + pill_pad + dot_w + gap;
    const float ty = py + (pill_h - S(12.0f)) / 2 - S(1.0f);
    text(dl, bold_, 12.0f, cx, ty, kText, title);
    if (!shown_status.empty()) {
        cx += title_w + gap;
        text(dl, regular_, 12.0f, cx, ty, kTertiary, "·");
        cx += sep_w + gap;
        text(dl, regular_, 12.0f, cx, ty, status_color, shown_status);
    }
    dl->PopClipRect();
}

void UI::draw_tx_waveform(ImDrawList* dl, const Rect& image, float radius, const std::string& title, const std::string& detail, bool active) const {
    constexpr ImU32 kClipColor = rgb(0xFF6B57);
    dl->AddRectFilled(ImVec2(image.x, image.y), ImVec2(image.right(), image.bottom()), kWaterfall, radius, ImDrawFlags_RoundTop);
    dl->PushClipRect(ImVec2(image.x, image.y), ImVec2(image.right(), image.bottom()), true);

    const float mid_y = image.y + image.h * 0.53f;
    const float amp = image.h * 0.35f;

    // 時間格線（4 等分）
    for (int i = 1; i < 4; ++i) {
        const float gx = image.x + image.w * static_cast<float>(i) / 4.0f;
        dl->AddLine(ImVec2(gx, image.y), ImVec2(gx, image.bottom()), rgb(0xFFFFFF, 13), 1.0f);
    }
    // 振幅參考線（±1.0、±0.5、0）
    for (const auto& [level, alpha] : std::array<std::pair<float, unsigned>, 4>{{{1.0f, 15}, {0.5f, 20}, {-0.5f, 20}, {-1.0f, 15}}}) {
        const float gy = mid_y - level * amp;
        dl->AddLine(ImVec2(image.x, gy), ImVec2(image.right(), gy), rgb(0xFFFFFF, alpha), 1.0f);
    }
    dl->AddLine(ImVec2(image.x, mid_y), ImVec2(image.right(), mid_y), rgb(0xFFFFFF, 40), 1.0f);

    const auto& bins = app_.tx_waveform;
    const std::size_t total = TxWaveformBuffer::kBins;
    if (bins.empty()) {
        dl->AddLine(ImVec2(image.x, mid_y), ImVec2(image.right(), mid_y), rgb(0xF9A870, active ? 166 : 90), S(1.5f));
    } else {
        const std::size_t count = std::min(bins.size(), total);
        const std::size_t start_bin = bins.size() - count;
        const std::size_t offset = total - count;
        const float step = total > 1 ? image.w / static_cast<float>(total - 1) : image.w;

        if (offset > 0) {
            dl->AddLine(ImVec2(image.x, mid_y), ImVec2(image.x + static_cast<float>(offset) * step, mid_y), rgb(0xF9A870, 115), S(1.2f));
        }

        std::vector<ImVec2> top_pts;
        std::vector<ImVec2> bot_pts;
        top_pts.reserve(count);
        bot_pts.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const TxWaveformBin& bin = bins[start_bin + i];
            const float x = image.x + static_cast<float>(offset + i) * step;
            const float hi = std::clamp(bin.high, -1.0f, 1.0f);
            const float lo = std::clamp(bin.low, -1.0f, 1.0f);
            top_pts.emplace_back(x, mid_y - hi * amp);
            bot_pts.emplace_back(x, mid_y - lo * amp);
        }
        // 以凸四邊形逐段填滿峰值外包絡與 RMS 核心帶，避免凹多邊形破面。
        for (std::size_t i = 0; i + 1 < count; ++i) {
            dl->AddQuadFilled(top_pts[i], top_pts[i + 1], bot_pts[i + 1], bot_pts[i], rgb(0xF9A870, 62));
            const float r0 = std::clamp(bins[start_bin + i].rms, 0.0f, 1.0f) * amp;
            const float r1 = std::clamp(bins[start_bin + i + 1].rms, 0.0f, 1.0f) * amp;
            dl->AddQuadFilled(ImVec2(top_pts[i].x, mid_y - r0), ImVec2(top_pts[i + 1].x, mid_y - r1),
                              ImVec2(top_pts[i + 1].x, mid_y + r1), ImVec2(top_pts[i].x, mid_y + r0), rgb(0xF9A870, 108));
        }
        if (count >= 2) {
            dl->AddPolyline(top_pts.data(), static_cast<int>(count), kTx, S(1.4f));
            dl->AddPolyline(bot_pts.data(), static_cast<int>(count), kTx, S(1.4f));
        } else if (count == 1) {
            dl->AddLine(top_pts[0], bot_pts[0], kTx, S(1.5f));
        }
        // 接近削波（≥ 0.95）的尖峰用橘紅色提醒
        for (std::size_t i = 0; i < count; ++i) {
            const TxWaveformBin& bin = bins[start_bin + i];
            if (std::max(std::abs(bin.high), std::abs(bin.low)) >= 0.95f) {
                dl->AddLine(top_pts[i], bot_pts[i], rgb(0xFF6B57, 230), std::max(S(1.5f), step));
            }
        }
    }

    // 右側極淡刻度（放在參考線外緣一點，避免被基準線橫穿）
    {
        const auto tick = [&](const char* label, float y) {
            const float tw = text_width(mono_, 10.0f, label);
            text(dl, mono_, 10.0f, image.right() - S(6) - tw, y, rgb(0x909AA5, 140), label);
        };
        tick("+1", mid_y - amp - S(13.0f));
        tick("0", mid_y - S(13.0f));
        tick("−1", mid_y + amp + S(2.0f));
    }

    // 頂部半透明狀態膠囊＋麥克風電平
    const float inset = S(10), pill_h = S(24), pill_pad = S(9);
    float right_limit = image.right() - inset;
    if (app_.voice_tx_level_db && *app_.voice_tx_level_db > -119.0) {
        const double db = *app_.voice_tx_level_db;
        const bool hot = db >= -3.0;
        const std::string mic_label = L("麥克風");
        const std::string db_str = App::db_text(db);
        const float lw = text_width(regular_, 11.0f, mic_label);
        const float dw = text_width(mono_, 11.0f, db_str);
        const float mic_pill_w = lw + S(5) + dw + S(16);
        const float mx = image.right() - inset - mic_pill_w;
        dl->AddRectFilled(ImVec2(mx, image.y + inset), ImVec2(mx + mic_pill_w, image.y + inset + pill_h), rgb(0x000000, 166), S(5));
        dl->AddRect(ImVec2(mx, image.y + inset), ImVec2(mx + mic_pill_w, image.y + inset + pill_h), hot ? rgb(0xFF6B57, 178) : rgb(0xFFFFFF, 36), S(5), 1.0f);
        const float my = image.y + inset + (pill_h - S(11.0f)) / 2 - S(1.0f);
        text(dl, regular_, 11.0f, mx + S(8), my, kSecondary, mic_label);
        text(dl, mono_, 11.0f, mx + S(8) + lw + S(5), my, hot ? kClipColor : kText, db_str);
        right_limit = mx - S(8);
    }

    const float dot_w = S(6), gap = S(6);
    const float title_w = text_width(bold_, 12.0f, title);
    const float sep_w = text_width(regular_, 12.0f, "·");
    const float max_pill_w = std::max(S(80), right_limit - (image.x + inset));
    const float max_detail_w = std::max(0.0f, max_pill_w - 2 * pill_pad - dot_w - 3 * gap - title_w - sep_w);
    const std::string shown_detail = detail.empty() ? std::string() : fitted(regular_, 12.0f, detail, max_detail_w);
    const float detail_w = shown_detail.empty() ? 0 : text_width(regular_, 12.0f, shown_detail);
    const float left_pill_w = std::min(max_pill_w, 2 * pill_pad + dot_w + gap + title_w + (shown_detail.empty() ? 0 : 2 * gap + sep_w + detail_w));
    const float px = image.x + inset, py = image.y + inset;
    dl->AddRectFilled(ImVec2(px, py), ImVec2(px + left_pill_w, py + pill_h), rgb(0x000000, 178), S(5));
    dl->AddRect(ImVec2(px, py), ImVec2(px + left_pill_w, py + pill_h), rgb(0xF9A870, 140), S(5), 1.0f);
    dl->AddCircleFilled(ImVec2(px + pill_pad + dot_w / 2, py + pill_h / 2), dot_w / 2, kTx);
    float cx = px + pill_pad + dot_w + gap;
    const float ty = py + (pill_h - S(12.0f)) / 2 - S(1.0f);
    text(dl, bold_, 12.0f, cx, ty, kText, title);
    if (!shown_detail.empty()) {
        cx += title_w + gap;
        text(dl, regular_, 12.0f, cx, ty, kTertiary, "·");
        cx += sep_w + gap;
        text(dl, regular_, 12.0f, cx, ty, kTx, shown_detail);
    }
    dl->PopClipRect();
}

void UI::draw_signal_panel(const Rect& rect) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), kPanel, S(10));
    const bool on_air = app_.is_on_air(), starting = app_.tx_phase == App::TxPhase::starting;
    const float row_h = rect.h / 5, left = rect.x + S(14), right = rect.right() - S(14);
    const auto row = [&](int index, const std::string& label, const std::string& value, bool mono, bool big = false, ImU32 color = kText) {
        const float y = rect.y + row_h * static_cast<float>(index);
        if (index > 0) dl->AddLine(ImVec2(left, y), ImVec2(right, y), kSeparator);
        text(dl, index == 0 ? bold_ : regular_, 13.0f, left, y + (row_h - S(13)) / 2 - S(1.5f), index == 0 ? kText : kSecondary, label);
        ImFont* font = big ? mono_bold_ : mono ? mono_ : regular_;
        const float size = big ? 17.0f : (mono ? 13.5f : 13.0f);
        // 右邊的值放不下時截短，不要疊到左邊的名稱上（視窗縮到最小、別的語言的說法又比較長的時候）
        const std::string shown = fitted(font, size, value, right - left - text_width(index == 0 ? bold_ : regular_, 13.0f, label) - S(10));
        text(dl, font, size, right - text_width(font, size, shown), y + (row_h - S(size)) / 2 - S(1.5f), color, shown);
    };
    /// 「模式」那一列的值：放得下就寫完整的「模式 5 · FM 無導頻」，放不下只寫「模式 5」（大畫面模式的說法比較長）
    const auto mode_text = [&](const std::string& label, const ModeInfo* info, int id) {
        if (info == nullptr) return LF("模式 %d", {id});
        const std::string full = info->label();
        return text_width(regular_, 13.0f, full) <= right - left - text_width(regular_, 13.0f, label) - S(10) ? full : info->name();
    };
    const auto status = [&](const std::string& label, ImU32 color, bool filled) {
        const float y = rect.y + row_h / 2, w = text_width(regular_, 12, label);
        text(dl, regular_, 12, right - w, y - S(8), color, label);
        if (filled) dl->AddCircleFilled(ImVec2(right - w - S(9), y), S(3), color);
        else dl->AddCircle(ImVec2(right - w - S(9), y), S(3), color, 0, S(1.2f));
    };

    if (on_air || starting) {
        row(0, L("發射"), "", false);
        status(starting ? L("準備中") : app_.settings.ptt_mode == PTTMode::none ? L("發射中（VOX）") : L("PTT 已按下"), kTx, !starting);
        row(1, L("已發射"), App::clock_text(app_.tx_elapsed), true, true);
        if (app_.pure_voice_selected() && !app_.scheduled_run) {
            row(2, L("語音模式"), voice::layout_title(app_.settings.voice_only_layout), false);
        } else {
            row(2, L("已送出"), LF("%d 張", {app_.tx_frames_sent}), false);
            row(3, L("模式"), app_.tx_mode() != nullptr ? mode_text(L("模式"), app_.tx_mode(), app_.tx_mode_id) : std::string("—"), false);
        }
        row(4, L("接收"), L("暫停，停止發射後自動恢復"), false, false, kSecondary);
        return;
    }
    const bool voice = app_.receiving_voice_only() && app_.voice_rx_synced;
    const bool synced = app_.voice_rx_synced || app_.synced;
    row(0, L("訊號"), "", false);
    status(synced ? L("已同步") : L("搜尋同步訊號中"), synced ? kRx : kSecondary, synced);
    const auto snr = voice ? app_.voice_rx_snr_db : app_.snr_db;
    row(1, L("訊雜比"), snr ? App::db_text(*snr) : std::string("—"), true, snr.has_value());
    auto offset_hz = app_.offset_hz;
    if (voice) offset_hz = app_.voice_rx_tuning ? std::optional<double>(app_.voice_rx_tuning->offset_hz) : std::nullopt;
    row(2, L("頻率偏移"), offset_hz ? App::offset_text(*offset_hz) : std::string("—"), true);
    if (voice) {
        row(3, L("語音模式"), voice::layout_title(app_.reception_layout()), false);
    } else {
        const std::string mode = app_.rx_mode_id ? mode_text(L("模式（自動偵測）"), modes::find(*app_.rx_mode_id), *app_.rx_mode_id) : std::string("—");
        row(3, L("模式（自動偵測）"), mode, false);
    }
    const std::string last = app_.last_result == App::LastResult::ok ? L("解碼成功") : app_.last_result == App::LastResult::failed ? L("解碼失敗")
                             : app_.last_result == App::LastResult::model_missing ? L("模型不符")
                             : app_.last_result == App::LastResult::skipped ? L("來不及解") : std::string("—");
    const bool trouble = app_.last_result == App::LastResult::failed || app_.last_result == App::LastResult::model_missing ||
                         app_.last_result == App::LastResult::skipped;
    row(4, L("上一張"), last, false, false, trouble ? kTx : kText);
}

void UI::draw_recent_panel(const Rect& rect) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), kPanel, S(10));
    text(dl, bold_, 13, rect.x + S(14), rect.y + S(13), kText, L("最近收到"));
    float grid_y = S(40);
    if (!app_.history.empty()) {
        const std::string edit = app_.selecting_video_frames ? L("取消") : L("選取");
        const float ew = text_width(regular_, 12.5f, edit) + S(18);
        const Rect edit_rect{rect.right() - S(12) - ew, rect.y + S(5), ew, S(29)};
        if (button("##selectrecent", edit_rect, edit)) {
            app_.selecting_video_frames = !app_.selecting_video_frames;
            app_.video_frame_ids.clear();
        }
        if (app_.selecting_video_frames) {
            const bool all = app_.video_frame_ids.size() == app_.history.size();
            const std::string bulk = all ? L("清除選取") : L("全選");
            const float bw = text_width(regular_, 12.5f, bulk) + S(18);
            const Rect bulk_rect{rect.x + S(12), rect.y + grid_y, bw, S(28)};
            if (button("##bulkframes", bulk_rect, bulk)) {
                if (all) app_.video_frame_ids.clear();
                else for (const auto& f : app_.history) app_.video_frame_ids.insert(f.id);
            }
            const std::string save = L("儲存所選影片");
            const std::string count = std::to_string(app_.video_frame_ids.size());
            const float sw = text_width(regular_, 12.5f, save) + text_width(mono_, 11.5f, count) + S(31);
            const Rect export_rect{rect.right() - S(12) - sw, bulk_rect.y, sw, bulk_rect.h};
            if (button("##exportselected", export_rect, save, !app_.video_frame_ids.empty() && !app_.exporting_video && FileSource::ffmpeg_available(), nullptr, count)) {
                save_video_anchor_ = export_rect;
                want_save_video_menu_ = true;
            }
            grid_y += S(34);
        } else {
            const std::string clear = L("清除…");
            const float cw = text_width(regular_, 12.5f, clear) + S(18);
            const Rect clear_rect{edit_rect.x - S(6) - cw, edit_rect.y, cw, edit_rect.h};
            if (button("##clearrecent", clear_rect, clear, app_.can_clear_recent())) {
                pending_clear_ids_.clear();
                for (const auto& frame : app_.history) pending_clear_ids_.insert(frame.id);
                ImGui::OpenPopup("##clearrecentdialog");
            }
            if (app_.history.size() > 6) {
                const std::string total = LF("%d 張", {static_cast<int>(app_.history.size())});
                const float x = clear_rect.x - S(8) - text_width(regular_, 11, total);
                if (x > rect.x + S(14) + text_width(bold_, 13, L("最近收到"))) text(dl, regular_, 11, x, rect.y + S(15), kTertiary, total);
            }
        }
    }
    if (ImGui::IsPopupOpen("##clearrecentdialog")) draw_clear_recent_dialog();
    const Rect list{rect.x + S(12), rect.y + grid_y, rect.w - S(24), rect.h - grid_y - S(6)};
    if (app_.history.empty()) {
        dl->AddRect(ImVec2(list.x + 0.5f, list.y + 0.5f), ImVec2(list.right() - 0.5f, list.bottom() - 0.5f), kSeparator, S(7));
        const std::string hint = L("收到的畫面會依時間排在這裡"), drop = L("錄下來的訊號可以拖進視窗解碼");
        const float h = paragraph_height(regular_, 12, hint, list.w - S(24)), drop_h = paragraph_height(regular_, 12, drop, list.w - S(24));
        const float top = list.y + (list.h - h - S(6) - drop_h) / 2;
        paragraph(dl, regular_, 12, list.x + S(12), top, list.w - S(24), kTertiary, hint, true);
        paragraph(dl, regular_, 12, list.x + S(12), top + h + S(6), list.w - S(24), kTertiary, drop, true);
        return;
    }
    ImGui::SetCursorScreenPos(ImVec2(list.x, list.y));
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, S(7));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, kButtonRing);
    ImGui::BeginChild("##recent", ImVec2(list.w + S(10), list.h), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    ImDrawList* cdl = ImGui::GetWindowDrawList();
    const int columns = 3;
    const float cell_gap = S(8);
    const float cell_w = (list.w - cell_gap * (columns - 1)) / columns, picture_h = cell_w * 3 / 4, cell_h = picture_h + S(21);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const int rows = (static_cast<int>(app_.history.size()) + columns - 1) / columns;
    const bool idle = app_.tx_phase == App::TxPhase::idle;   // 發射中主畫面顯示的是送出的那一張，不標「正在看的」
    // 只畫看得到的那幾列
    const float scroll = ImGui::GetScrollY();
    const int first_row = std::max(0, static_cast<int>(scroll / (cell_h + cell_gap)) - 1);
    const int last_row = std::min(rows, static_cast<int>((scroll + list.h) / (cell_h + cell_gap)) + 2);
    for (int r = first_row; r < last_row; ++r) {
        for (int c = 0; c < columns; ++c) {
            const std::size_t index = static_cast<std::size_t>(r * columns + c);
            if (index >= app_.history.size()) break;
            const App::ReceivedFrame& frame = app_.history[index];
            const Rect cell{origin.x + (cell_w + cell_gap) * static_cast<float>(c), origin.y + (cell_h + cell_gap) * static_cast<float>(r), cell_w, picture_h};
            note_hit("##thumb/" + std::to_string(index), Rect{cell.x, cell.y, cell.w, cell_h});
            ImGui::SetCursorScreenPos(ImVec2(cell.x, cell.y));
            ImGui::PushID(static_cast<int>(frame.id & 0x7FFFFFFF));
            if (ImGui::InvisibleButton("##thumb", ImVec2(cell.w, cell_h))) {
                if (!app_.selecting_video_frames) app_.select(frame);
                else if (!app_.video_frame_ids.erase(frame.id)) app_.video_frame_ids.insert(frame.id);
            }
            ImGui::PopID();
            picture(cdl, frame.picture, cell, S(4));
            if (app_.selecting_video_frames) {
                const float side = S(15);
                const ImVec2 mark(cell.right() - side - S(3), cell.bottom() - side - S(3));
                const bool selected = app_.video_frame_ids.count(frame.id) != 0;
                cdl->AddRectFilled(mark, ImVec2(mark.x + side, mark.y + side), selected ? kRx : kWell, S(3));
                cdl->AddRect(mark, ImVec2(mark.x + side, mark.y + side), kText, S(3));
                if (selected) icon(cdl, Icon::check, mark.x, mark.y, side, side, kWell);
            } else if (idle && app_.is_displayed(frame)) cdl->AddRect(ImVec2(cell.x + S(1), cell.y + S(1)), ImVec2(cell.right() - S(1), cell.bottom() - S(1)), kRx, S(4), S(2));
            if (app_.settings.show_frame_snr) draw_snr_badge(cdl, cell.x + S(3), cell.y + S(3), frame, 9, true);
            // 時間在左、模式在右；格子太窄放不下兩樣時只留時間
            const std::string time = schedule::time_text(frame.time), mode = LF("模式 %d", {frame.mode_id});
            const float time_w = text_width(mono_, 10.5f, time), mode_w = text_width(regular_, 10.5f, mode);
            text(cdl, mono_, 10.5f, cell.x, cell.bottom() + S(5), kSecondary, time);
            if (time_w + mode_w + S(4) <= cell.w) text(cdl, regular_, 10.5f, cell.right() - mode_w, cell.bottom() + S(4.5f), kTertiary, mode);
        }
    }
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy(ImVec2(list.w, static_cast<float>(rows) * (cell_h + cell_gap) - cell_gap));
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
}

void UI::draw_clear_recent_dialog() {
    const auto size = ImGui::GetIO().DisplaySize;
    const float w = std::min(S(460), size.x - S(32)), pad = S(18), inner = w - 2 * pad;
    const std::string title = L("清除最近收到的所有圖片？");
    const std::string hint = L("清除後無法復原。已儲存的檔案和等待確認時收到的新圖片會保留。");
    const float title_h = paragraph_height(bold_, 15, title, inner);
    const float h = 2 * pad + title_h + S(8) + paragraph_height(regular_, 13, hint, inner) + S(48);
    ImGui::SetNextWindowPos({(size.x - w) / 2, (size.y - h) / 2});
    ImGui::SetNextWindowSize({w, h});
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kPanel);
    ImGui::PushStyleColor(ImGuiCol_Border, kButtonRing);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(12));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    const bool open = ImGui::BeginPopupModal("##clearrecentdialog", nullptr,
                                           ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    if (!open) return;
    modal_open_ = true;
    const ImVec2 pos = ImGui::GetWindowPos();
    auto* dl = ImGui::GetWindowDrawList();
    paragraph(dl, bold_, 15, pos.x + pad, pos.y + pad, inner, kText, title);
    paragraph(dl, regular_, 13, pos.x + pad, pos.y + pad + title_h + S(8), inner, kSecondary, hint);
    const float bw = (inner - S(10)) / 2, y = pos.y + h - pad - S(30);
    const bool cancel = button("##cancelclearrecent", {pos.x + pad, y, bw, S(30)}, L("取消"));
    const bool clear = button("##confirmclearrecent", {pos.x + w - pad - bw, y, bw, S(30)}, L("清除全部"), app_.can_clear_recent(), nullptr, {}, true);
    const bool dismiss = cancel || ImGui::IsKeyPressed(ImGuiKey_Escape, false) || !app_.can_clear_recent();
    if (dismiss || clear) {
        if (!dismiss) app_.clear_recent(pending_clear_ids_);
        pending_clear_ids_.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void UI::draw_reporter_message(const Rect& rect) {
    const auto title = L("FreeDV 公開訊息"), update = L("更新"), clear = L("清除");
    const float gap = S(8), y = rect.y + (rect.h - S(12)) / 2 - S(1);
    const float clear_w = text_width(regular_, 12.5f, clear) + S(22);
    const float update_w = text_width(regular_, 12.5f, update) + S(22);
    const Rect erase{rect.right() - clear_w, rect.y, clear_w, rect.h};
    const Rect apply{erase.x - gap - update_w, rect.y, update_w, rect.h};
    const float count_w = text_width(mono_, 12, "9999/80");
    const float field_end = apply.x - count_w - 2 * gap;
    const float label_x = rect.x + S(13);
    const auto label = fitted(bold_, 12, title, std::max(0.0f, field_end - label_x - S(160)));
    const bool online = app_.reporter_status() == NBTV_REPORTER_ONLINE;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddCircleFilled(ImVec2(rect.x + S(3.5f), rect.y + rect.h / 2), S(3.5f), online ? kRx : kTertiary);
    text(dl, bold_, 12, label_x, y, kSecondary, label);
    const float field_x = label_x + text_width(bold_, 12, label) + gap;

    // 編輯公開訊息不會讓通報斷線，只有按下 Enter、更新或清除才改變通報內容。
    bool submitted = false;
    input_text("##reportermessage", Rect{field_x, rect.y, field_end - field_x, rect.h}, reporter_draft_, "qso.freedv.org",
               false, false, std::string::npos, &submitted);
    const auto value = App::trim_reporter_message(reporter_draft_);
    const bool valid = nbtv_reporter_message_valid(value.c_str());
    const auto hint = valid ? L("按 Enter 更新公開訊息，離線時會在下次連線後送出。") : L("請輸入單行訊息，最多 80 個字。");
    tooltip(hint);
    const auto count = std::to_string(SDL_utf8strlen(value.c_str())) + "/" + std::to_string(NBTV_REPORTER_MESSAGE_MAX);
    text(dl, mono_, 12, apply.x - gap - text_width(mono_, 12, count), y, valid ? kTertiary : kTx, count);
    const bool clicked = button("##reporterupdate", apply, update, valid && value != app_.reporter_message());
    tooltip(hint);
    if ((submitted || clicked) && app_.set_reporter_message(reporter_draft_)) reporter_draft_ = app_.reporter_message();
    if (button("##reporterclear", erase, clear, !reporter_draft_.empty() || !app_.reporter_message().empty())) {
        reporter_draft_.clear();
        app_.set_reporter_message("");
    }
}

void UI::draw_spectrum(const Rect& rect) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool on_air = app_.is_on_air();
    const auto layout = on_air ? app_.tx_voice_layout().value_or(VoiceLayout::standard) : app_.reception_layout();
    const bool pure = voice_only(layout);
    // 標題列
    const std::string title = L("音訊頻譜 0–3 kHz");
    const std::string hint = pure ? voice::layout_title(layout) + " · " + voice::voice_band_text(layout)
                                  : on_air ? L("發射中顯示送出的訊號") : L("白線之間是訊號頻帶 352–2648 Hz");
    const std::string meter_label = on_air ? L("輸出音量") : L("輸入音量");
    const std::string meter_value = App::db_text(on_air ? app_.settings.output_level_db : std::max(app_.input_level_db, -99.0));
    const float value_w = text_width(mono_, 12, "−99 dB");
    const Rect bar{rect.right() - value_w - S(10) - S(120), rect.y + S(5), S(120), S(5)};
    const float label_x = bar.x - S(10) - text_width(regular_, 12, meter_label);
    text(dl, mono_, 12, rect.right() - text_width(mono_, 12, meter_value), rect.y, kText, meter_value);
    level_bar(dl, bar, on_air ? App::level_fraction(app_.settings.output_level_db, -40) : App::level_fraction(app_.input_level_db), on_air ? kTx : kRx);
    text(dl, regular_, 12, label_x, rect.y, kSecondary, meter_label);
    // 錄下來的訊號也可以拿來解（拖進視窗也可以）：解的時候這裡顯示的就是錄音檔裡的訊號
    float hint_right = label_x - S(14);
    if (!on_air) {
        const std::string decode = L("解碼錄音檔…");
        const float w = text_width(regular_, 12.5f, decode) + S(20);
        const Rect decode_rect{label_x - S(14) - w, rect.y - S(5), w, S(25)};
        if (button("##decoderecording", decode_rect, decode, !app_.decoding_recording())) choose_recordings();
        tooltip(L("把錄下來的訊號（電台 SD 卡、網路 SDR 錄的 WAV 等）當成收到的音訊解碼。錄音檔也可以直接拖進視窗。"));
        hint_right = decode_rect.x - S(14);
    }
    const std::string record = app_.recording_signal(true) || app_.recording_signal(false) ? L("訊號錄音中") : L("訊號錄音");
    const float record_w = text_width(regular_, 12.5f, record) + S(20);
    const Rect record_rect{hint_right - record_w, rect.y - S(5), record_w, S(25)};
    if (button("##signalrecord", record_rect, record, app_.live)) ImGui::OpenPopup("signal-recordings");
    if (ImGui::BeginPopup("signal-recordings")) {
        for (bool tx : {false, true}) {
            const bool active = app_.recording_signal(tx);
            const auto action = active ? (tx ? L("停止錄製發射訊號") : L("停止錄製接收訊號")) :
                                         (tx ? L("錄製發射訊號 WAV…") : L("錄製接收訊號 WAV…"));
            if (ImGui::MenuItem(action.c_str())) {
                if (active) app_.stop_signal_recording(tx);
                else choose_signal_file(tx);
            }
        }
        ImGui::EndPopup();
    }
    hint_right = record_rect.x - S(14);
    // 小視窗加上較長的翻譯時，保留頻率範圍，讓出錄音按鈕的位置。
    const auto heading = rect.x + text_width(bold_, 12, title) <= hint_right ? title : "0–3 kHz";
    text(dl, bold_, 12, rect.x, rect.y, kText, heading);
    const float hint_x = rect.x + text_width(bold_, 12, heading) + S(12);
    if (hint_right - hint_x > S(30)) text(dl, regular_, 12, hint_x, rect.y, kTertiary, fitted(regular_, 12, hint, hint_right - hint_x));

    // 瀑布圖：最新的在上面；顯示的高度相當於圖上的幾列，就取那幾列
    const float axis = S(22);
    const Rect fall{rect.x, rect.y + S(26), rect.w, std::max(S(40), rect.h - S(26) - axis)};
    dl->AddRectFilled(ImVec2(fall.x, fall.y), ImVec2(fall.right(), fall.bottom()), kWaterfall, S(8));
    if (waterfall_texture_ != nullptr) {
        const float lines = std::min(static_cast<float>(WaterfallStore::kHeight), fall.h / scale_);   // 圖上的一列畫成一個點高
        dl->AddImageRounded(tex(waterfall_texture_), ImVec2(fall.x, fall.y), ImVec2(fall.right(), fall.bottom()), ImVec2(0, 0), ImVec2(1, lines / WaterfallStore::kHeight), IM_COL32_WHITE, S(8));
    }
    const auto x_of = [&](double hz) { return fall.x + fall.w * static_cast<float>(hz / kSpectrumMaxHz); };
    const double low = pure ? voice::voice_low_hz(layout) : kBandLowHz;
    const double high = pure ? voice::voice_high_hz(layout) : kBandHighHz;
    for (const double edge : {low, high}) dl->AddLine(ImVec2(x_of(edge), fall.y), ImVec2(x_of(edge), fall.bottom()), rgb(0xFFFFFF, 190));
    for (int hz = 0; hz <= 3000; hz += 500) {
        const std::string label = hz == 3000 ? "3000 Hz" : std::to_string(hz);
        const float w = text_width(mono_, 10.5f, label);
        const float x = hz == 0 ? fall.x : hz == 3000 ? fall.right() - w : x_of(hz) - w / 2;
        text(dl, mono_, 10.5f, x, fall.bottom() + S(6), kTertiary, label);
    }
}

// ---------------------------------------------------------------- 右側欄

void UI::draw_voice_switch(const Rect& rect) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool on_air = app_.tx_phase != App::TxPhase::idle;
    const bool interactive = on_air ? app_.can_hot_switch() : app_.can_switch_voice();
    const auto active_mode = app_.active_transmit_mode();
    const bool can_picture = !on_air || app_.can_hot_switch_to_picture();
    const std::string tx_tip = L("發射中可直接切換，不斷開 PTT");
    const float pad = S(2), gap = S(2);
    const float cell_w = (rect.w - 2 * pad - 2 * gap) / 3.0f;
    const float cell_h = (rect.h - 2 * pad - gap) / 2.0f;
    dl->AddRectFilled({rect.x, rect.y}, {rect.right(), rect.bottom()}, kWell, S(7));
    const auto choice = [&](int index, const char* id, bool active, bool enabled, Icon symbol, const std::string& label, const std::string& tip, const auto& on_click) {
        const Rect cell{rect.x + pad + static_cast<float>(index % 3) * (cell_w + gap),
                        rect.y + pad + static_cast<float>(index / 3) * (cell_h + gap), cell_w, cell_h};
        note_hit(id, cell);
        ImGui::SetCursorScreenPos({cell.x, cell.y});
        ImGui::BeginDisabled(!enabled);
        const bool clicked = ImGui::InvisibleButton(id, {cell.w, cell.h});
        const bool hover = enabled && ImGui::IsItemHovered();
        ImGui::EndDisabled();
        tooltip(tip);
        if (clicked) on_click();
        const ImU32 active_ink = on_air ? kTx : kRx;
        const ImU32 active_fill = on_air ? rgb(0x2B2118) : kRxPill;
        const ImU32 active_ring = on_air ? kTx : kRxPillRing;
        const ImU32 ink = active ? active_ink : enabled ? kSecondary : kTertiary;
        if (active) {
            dl->AddRectFilled({cell.x, cell.y}, {cell.right(), cell.bottom()}, active_fill, S(6));
            dl->AddRect({cell.x, cell.y}, {cell.right(), cell.bottom()}, active_ring, S(6));
        } else if (hover) {
            dl->AddRectFilled({cell.x, cell.y}, {cell.right(), cell.bottom()}, kButtonHover, S(6));
        }
        ImFont* font = active ? bold_ : regular_;
        // 窄側欄優先保留完整模式名稱。
        const bool show_icon = cell.w >= text_width(bold_, 11.0f, "Mondrian") + S(25);
        const float icon_sz = show_icon ? S(13) : 0, icon_gap = show_icon ? S(4) : 0;
        float size = 12.0f;
        const float room = std::max(S(16), cell.w - S(8) - icon_sz - icon_gap);
        const float natural = text_width(bold_, size, label);
        if (natural > room && natural > 0) size = std::max(9.5f, size * room / natural);
        const float w = text_width(font, size, label);
        const float x = cell.x + (cell.w - icon_sz - icon_gap - w) / 2;
        if (show_icon) icon(dl, symbol, x, cell.y + (cell.h - icon_sz) / 2, icon_sz, icon_sz, ink);
        text(dl, font, size, x + icon_sz + icon_gap, cell.y + (cell.h - S(size)) / 2 - S(1.5f), ink, label);
    };
    const std::string prefix = L("發射模式") + " · ";
    const std::string pic_tip = on_air ? (can_picture ? L("影像") + " · " + tx_tip : L("等來源有畫面後才能發射")) : prefix + L("影像");
    choice(0, "##picturemode", active_mode == App::TransmitMode::picture, interactive && can_picture, Icon::image_file, L("影像"), pic_tip,
           [&] { app_.select_transmit_mode(App::TransmitMode::picture); });
    int index = 1;
    for (const auto& [mode, layout] : App::kVoiceTargets) {
        const auto label = voice::layout_title(layout);
        const bool keep_nora = on_air && mode == App::TransmitMode::nora_v2 && app_.tx_voice_layout() &&
                               split_nora(*app_.tx_voice_layout()) && !app_.tx_using_video_voice();
        const auto call_tip = keep_nora ? L("暫停影像時繼續傳送分頻 NORA V2 語音。") : LF("%@ 純語音，請用語音報呼號", {label});
        const auto tip = on_air ? call_tip + " · " + tx_tip : call_tip;
        const auto id = std::string("##purevoice/") + (layout == VoiceLayout::voice_only_v1 ? "v1" :
                                                      layout == VoiceLayout::voice_only_v2 ? "v2" : voice::layout_key(layout));
        choice(index++, id.c_str(), active_mode == mode, interactive, Icon::microphone, label, tip,
               [&] { app_.select_transmit_mode(mode); });
    }
}

void UI::draw_receive_menu(const Rect& anchor) {
    const bool enabled = app_.can_select_receive_mode();
    const auto mode = app_.settings.receive_mode;
    if (popup_button("##receivemode", anchor, voice::receive_title(mode), enabled)) ImGui::OpenPopup("##receivemenu");
    tooltip(L("自動辨識影像、影像＋語音、RADE V1／V2、NORA V1／V2 及 Mondrian。接收模式不影響發射。"));
    ImGui::SetNextWindowPos({anchor.x, anchor.bottom() + S(4)});
    ImGui::SetNextWindowSize({anchor.w, 0});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(8), S(8)));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(8));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kMenu);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, kMenuSelected);
    ImGui::PushStyleColor(ImGuiCol_Header, kMenuSelected);
    ImGui::PushStyleColor(ImGuiCol_Text, kText);
    if (ImGui::BeginPopup("##receivemenu")) {
        close_popup_on_escape();
        if (!enabled) ImGui::CloseCurrentPopup();
        ImGui::PushFont(regular_, 12.5f * scale_);
        for (const auto choice : voice::kReceiveModes) {
            if (ImGui::Selectable(voice::receive_title(choice).c_str(), choice == mode, ImGuiSelectableFlags_None, {0, S(23)}))
                app_.select_receive_mode(choice);
            const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            note_hit(std::string("##receivemode/") + voice::receive_key(choice), Rect{a.x, a.y, b.x - a.x, b.y - a.y});
        }
        ImGui::PopFont();
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(2);
}

// 短波只有一種畫面頻帶，FM 在同一個選單裡另選標準／窄版面。
static std::string picture_voice_title(VoiceLayout layout) {
    if (hf_split(layout)) return split_nora(layout) ? "NORA V2" : "RADE V2";
    return voice::layout_title(layout);
}

void UI::draw_voice_menu(const Rect& anchor, bool enabled) {
    auto& settings = app_.settings;
    const auto selected = app_.compatible_picture_voice_layout();
    const char* key = "##voicelayout";
    const char* popup = "##voicelayoutmenu";
    if (popup_button(key, anchor, picture_voice_title(selected), enabled)) ImGui::OpenPopup(popup);
    tooltip(L("影像可搭配 RADE V2 或窄頻 NORA V2。短波與 FM 窄版面將畫面放慢 1.8 倍，FM 標準版面放慢 1.5 倍。"));
    const float width = anchor.w;
    ImGui::SetNextWindowPos({anchor.right() - width, anchor.bottom() + S(4)});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(6), S(6)));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(8));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kMenu);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, kMenuSelected);
    ImGui::PushStyleColor(ImGuiCol_Header, kMenuSelected);
    ImGui::PushStyleColor(ImGuiCol_Text, kText);
    if (ImGui::BeginPopup(popup)) {
        close_popup_on_escape();
        if (!enabled) ImGui::CloseCurrentPopup();
        ImGui::PushFont(regular_, 12.5f * scale_);
        for (const auto each : voice::kLayouts) {
            if (voice_only(each) || !voice::supports(modes::find(settings.tx_mode_id), each)) continue;
            if (ImGui::Selectable(picture_voice_title(each).c_str(), each == selected, ImGuiSelectableFlags_None, ImVec2(width - S(12), S(23))) &&
                enabled && each != selected) {
                app_.set_picture_voice_layout(each);
            }
            const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            note_hit(std::string(key) + "/" + voice::layout_key(each), Rect{a.x, a.y, b.x - a.x, b.y - a.y});
        }
        ImGui::PopFont();
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(2);
}

void UI::draw_side_panel(const Rect& rect) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(rect.x, rect.y), ImVec2(rect.right(), rect.bottom()), kAside);
    dl->AddLine(ImVec2(rect.x + 0.5f, rect.y), ImVec2(rect.x + 0.5f, rect.bottom()), kBarBorder);
    const float left = rect.x + S(16), width = rect.w - S(32);
    const bool busy = app_.tx_phase != App::TxPhase::idle;
    Settings& settings = app_.settings;
    const bool pure = app_.active_transmit_mode() != App::TransmitMode::picture;
    const bool paused = app_.picture_pause() == App::PicturePause::paused && app_.tx_has_picture_session();
    const bool switching = app_.switching_pause_voice();
    const bool pending = app_.picture_pause() == App::PicturePause::pending;
    const std::string pure_hint = L("發射模式") + " · " + voice::layout_title(settings.voice_only_layout);
    const bool is_video = settings.source_kind == SourceKind::video && app_.video_name && !app_.video_is_image;
    const bool is_images = settings.source_kind == SourceKind::images && !app_.image_files.empty();

    // 先把會折行的兩段字準備好：它們有多高，決定預覽可以多大
    const ModeInfo* mode = busy ? app_.tx_mode() : modes::find(settings.tx_mode_id);
    const std::string mode_label = mode != nullptr ? mode->label() : L("沒有可以用的模式");
    const VoiceLayout pic_voice_layout = app_.compatible_picture_voice_layout();
    const bool split_enabled = !pure && !app_.scheduled_run && mode && app_.voice_on();
    const bool hf_split_hq = split_enabled && hf_split(pic_voice_layout) && mode->progressive();
    const bool split_tx = split_enabled && app_.voice_with_transmit();
    const double slow = split_tx ? voice::slow_factor(pic_voice_layout) : 1.0;
    const int groups = settings.picture_groups(settings.tx_mode_id, split_tx && hf_split(pic_voice_layout));
    const std::string summary = busy ? L("發射中不能更換模式；來源可以隨時切換，下一張生效") : mode != nullptr ? mode->summary(groups, slow, app_.tx_model_generation()) : L("找不到模型的權重檔");
    const std::string mode_heading = L("發射模式");
    const float summary_h = pure ? 0 : paragraph_height(regular_, 12, summary, width);
    std::string hint;
    if (app_.tx_phase == App::TxPhase::stopping) hint = pure || paused || switching ? L("語音收尾中") : L("正在送完這張；再按一次立刻停止（這張不完整）");
    else if (busy && app_.scheduled_run) hint = L("定時發射：影片播完會自動停止，也可以隨時按停止");
    else if (switching) hint = L("切換語音中…");
    else if (paused && app_.tx_voice_layout() && split_nora(*app_.tx_voice_layout()))
        hint = L("暫停影像時繼續傳送分頻 NORA V2 語音。");
    else if (paused && app_.tx_voice_layout() && nora_or_mondrian(*app_.tx_voice_layout()))
        hint = LF("%@ 純語音，請用語音報呼號", {voice::layout_title(*app_.tx_voice_layout())});
    else if (paused && app_.tx_voice_layout() == VoiceLayout::voice_only_v1) hint = L("純語音發射中");
    else if (paused && app_.standard_pause_voice()) hint = L("標準 RADE V2 · 重新同步時語音會短暫中斷");
    else if (paused) hint = L("影像已暫停，語音持續發射");
    else if (pending) hint = app_.is_reconfiguring_picture_overlay() ? L("切換語音中…")
                                 : (hf_split_hq && groups > 1 ? L("送完目前這一組後暫停影像") : L("送完這張後暫停影像"));
    else if (busy && pure) hint = app_.tx_phase == App::TxPhase::starting ? L("準備發射") : L("純語音發射中");
    else if (busy && app_.video_plays_once()) hint = L("影片播完會自動停止，也可以隨時按停止");
    else if (busy && app_.images_play_once()) hint = L("圖片送完會自動停止，也可以隨時按停止");
    else if (busy) hint = L("送完目前這張後放開 PTT，自動回到接收");
    else if (modes::all().empty() && !app_.pure_voice_selected()) hint = L("找不到模型的權重檔");
    else if (settings.callsign.empty()) hint = L("還沒設定呼號，請先到設定裡填寫");
    else if (app_.decoding_recording()) hint = L("正在解碼錄音檔，解完或按停止之後才能發射");
    else if (!app_.can_transmit()) hint = L("等來源有畫面後才能發射");
    else if (app_.pure_voice_selected()) hint = LF("%@ 純語音，請用語音報呼號", {voice::layout_title(settings.voice_only_layout)});
    else if (!app_.pure_voice_selected() && app_.video_plays_once()) hint = LF("以 %@ 發射，影片播完自動停止", {settings.callsign});
    else if (!app_.pure_voice_selected() && app_.images_play_once()) hint = LF("以 %@ 發射，圖片送完自動停止", {settings.callsign});
    else hint = LF("以 %@ 發射，停止後自動回到接收", {settings.callsign});
    const float hint_h = paragraph_height(regular_, 11.5f, hint, width);
    // 「同時送語音」那一列與它下面的說明（程式裡有語音的編解碼器才有）：正在和語音一起送、正在收對方的語音，或現在按下發射會怎麼送
    const bool voice_row = voice::available();
    std::string voice_note;
    const std::string tuning = app_.voice_tuning_text();
    if (voice_row && (pure || settings.voice_enabled || app_.voice_rx_synced || !tuning.empty())) {
        const ModeInfo* chosen = modes::find(settings.tx_mode_id);
        if (app_.voice_tx_on) {
            if (!app_.voice_tx_level_db) voice_note = L("語音發射中");
            else if (!pure && app_.tx_using_video_voice())
                voice_note = LF("語音發射中 · 影片編碼輸入峰值 %.0f dBFS", {*app_.voice_tx_level_db});
            else voice_note = LF("語音發射中 · 麥克風 %@", {App::db_text(*app_.voice_tx_level_db)});
        } else if (pure && app_.tx_phase == App::TxPhase::stopping) {
            voice_note = L("語音收尾中");
        } else if (app_.is_on_air()) {
            voice_note = L("這一次發射沒有語音");
        } else if (app_.voice_rx_synced) {
            voice_note = app_.voice_rx_snr_db ? LF("收到語音 · 訊雜比 %@", {App::snr_text(*app_.voice_rx_snr_db)}) : L("收到語音");
            if (!tuning.empty()) voice_note += "\n" + tuning;
        } else if (!tuning.empty()) {
            voice_note = tuning;
        } else if (pure) {
            voice_note = pure_hint;
        } else if (const auto problem = app_.video_voice_problem()) {
            voice_note = *problem;
        } else if (chosen && hf_split(pic_voice_layout)) {
            const auto seconds = chosen->seconds_text(groups, slow);
            voice_note = LF("語音 %@，畫面 %@，每張 %@。", {voice::voice_band_text(pic_voice_layout), std::string("1335–2611 Hz"), seconds});
        } else if (chosen) {
            const double slow_fm = voice::slow_factor(pic_voice_layout);
            char factor[16];
            std::snprintf(factor, sizeof factor, "%.1f", slow_fm);
            voice_note = LF("和語音一起送時每張 %@（畫面放慢 %@ 倍）", {LF("%.2f 秒", {chosen->frame_seconds * slow_fm}), std::string(factor)});
        }
    }
    const float voice_note_h = voice_note.empty() ? 0 : paragraph_height(regular_, 12, voice_note, width);
    const float voice_input_h = voice_row && !pure && settings.voice_enabled ? S(32) : 0;
    const float voice_h = voice_row ? S(10) + S(30) + voice_input_h + (voice_note.empty() ? 0 : S(4) + voice_note_h) : 0;
    // 影像與五種純語音快切固定在側欄頂部（待機切換、發射中熱切換）；通聯標記、音量和發射按鈕固定在底部，只有來源區可以捲動。
    const float top_switch_h = voice_row ? S(106) : 0;
    const float content_top = rect.y + top_switch_h;
    const float bottom_block = (pure ? 0 : S(36)) + S(22) + S(14) + S(44) + S(10) + hint_h + S(16);
    const bool adjustable_groups = (mode && mode->id == 10) || hf_split_hq;
    const float mode_h = S(24) + S(40) + (adjustable_groups ? S(32) : 0) + summary_h + voice_h + S(14);
    const float source_h = std::max(S(1), rect.h - top_switch_h - bottom_block - mode_h);
    const float top_pad = voice_row ? S(14) : S(18);
    const float source_controls_h = top_pad + S(24 + 40 + 40 + 8 + 26 + 38 + 42 + 14) + (is_video || is_images ? S(34) : 0);
    const float min_preview = std::min(S(48), width * 3 / 4);
    const float preview_h = std::clamp(source_h - source_controls_h, min_preview, width * 3 / 4);
    // 圖片序列、HQ 組數與較長的語音說明同時出現時，先縮預覽；仍放不下才捲動來源區。
    // 頂部接收與發射選擇、模式按鈕和底部發射控制留在原視窗，捲動時也能使用。
    const bool scroll_source = source_controls_h + min_preview > source_h;
    if (voice_row) {
        const auto label = L("接收模式");
        const float label_w = text_width(bold_, 12, label) + S(14);
        text(dl, bold_, 12, left, rect.y + S(16), kSecondary, label);
        draw_receive_menu({left + label_w, rect.y + S(9), width - label_w, S(30)});
        text(dl, mono_bold_, 12, left, rect.y + S(63), kSecondary, "TX");
        draw_voice_switch({left + S(26), rect.y + S(44), width - S(26), S(54)});
        dl->AddLine(ImVec2(rect.x, content_top - S(0.5f)), ImVec2(rect.right(), content_top - S(0.5f)), kBarBorder);
    }
    float y = content_top + top_pad;
    if (pure) {
        text(dl, bold_, 12, left, y, kSecondary, L("發射來源"));
        y += S(24);
        const std::string mic = app_.microphone_name.empty() || app_.microphone_name == "—"
                                    ? (settings.microphone.empty() ? L("系統預設") : settings.microphone)
                                    : app_.microphone_name;
        const std::string mic_line = LF("語音用的麥克風：%@", {mic});
        icon(dl, Icon::microphone, left, y + S(1.5f), S(14), S(14), kSecondary);
        const float mic_h = paragraph(dl, regular_, 13, left + S(20), y, width - S(20), kText, mic_line);
        y += std::max(S(20), mic_h) + S(8);
        if (!voice_note.empty()) {
            paragraph(dl, regular_, 12, left, y, width, tuning.empty() ? kTertiary : app_.voice_rx_synced ? kRx : kTx, voice_note);
            note_hit("##voicenote", Rect{left, y, width, voice_note_h});
            y += voice_note_h + S(12);
        }
        Icon gear = Icon::settings;
        const std::string audio_btn = L("音訊設定…");
        const float btn_w = std::min(width, S(14) + S(6) + text_width(regular_, 12.5f, audio_btn) + S(24));
        if (button("##voiceaudiosettings", Rect{left, y, btn_w, S(30)}, fitted(regular_, 12.5f, audio_btn, btn_w - S(28)), true, &gear)) {
            show_settings = true;
        }
    } else {
        if (scroll_source) {
            const float scroll_h = std::max(S(1), source_h - S(8));
            note_hit("##sourcearea", Rect{rect.x, content_top, rect.w, scroll_h});
            ImGui::SetCursorScreenPos(ImVec2(rect.x, content_top));
            ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, S(8));
            ImGui::BeginChild("##sourcearea", ImVec2(rect.w, scroll_h), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
            y -= ImGui::GetScrollY();
            dl = ImGui::GetWindowDrawList();
        }

        // ---- 發射來源
        text(dl, bold_, 12, left, y, kSecondary, L("發射來源"));
        y += S(24);
        const int current_source = settings.source_kind == SourceKind::camera ? 0 : settings.source_kind == SourceKind::video ? 1 : 2;
        const int source = segmented("##source", Rect{left, y, width, S(30)}, {L("鏡頭"), L("影片檔"), L("圖片序列")}, current_source);
        if (source != current_source) app_.set_source_kind(source == 0 ? SourceKind::camera : source == 1 ? SourceKind::video : SourceKind::images);
        y += S(40);
        if (settings.source_kind == SourceKind::camera) {
            Icon camera = Icon::camera;
            const std::string name = app_.cameras.empty() ? L("（沒有鏡頭）") : app_.camera_name();
            if (popup_button("##camera", Rect{left, y, width, S(30)}, name, !app_.cameras.empty(), &camera)) ImGui::OpenPopup("##cameramenu");
            tooltip(LF("選擇鏡頭：%@", {name}));
            ImGui::SetNextWindowPos(ImVec2(left, y + S(34)));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(6), S(6)));
            ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(8));
            ImGui::PushStyleColor(ImGuiCol_PopupBg, kMenu);
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, kMenuSelected);
            ImGui::PushStyleColor(ImGuiCol_Header, kMenuSelected);
            ImGui::PushStyleColor(ImGuiCol_Text, kText);
            if (ImGui::BeginPopup("##cameramenu")) {
                close_popup_on_escape();
                ImGui::PushFont(regular_, 12.5f * scale_);
                for (const CameraInfo& info : app_.cameras) {
                    if (ImGui::Selectable(info.name.c_str(), info.name == name, ImGuiSelectableFlags_None, ImVec2(width - S(12), 0))) app_.select_camera(info.name);
                }
                ImGui::PopFont();
                ImGui::EndPopup();
            }
            ImGui::PopStyleColor(4);
            ImGui::PopStyleVar(2);
        } else if (settings.source_kind == SourceKind::video) {
            const std::string choose = L("選擇…");
            const float choose_w = text_width(regular_, 12.5f, choose) + S(24);
            const Rect name_box{left, y, width - choose_w - S(8), S(30)};
            dl->AddRectFilled(ImVec2(name_box.x, name_box.y), ImVec2(name_box.right(), name_box.bottom()), kWell, S(7));
            dl->AddRect(ImVec2(name_box.x + 0.5f, name_box.y + 0.5f), ImVec2(name_box.right() - 0.5f, name_box.bottom() - 0.5f), kSeparator, S(7));
            icon(dl, Icon::video_file, name_box.x + S(9), name_box.y + S(8), S(14), S(14), kSecondary);
            const std::string name = app_.video_name ? *app_.video_name : L("尚未選擇影片檔");
            text(dl, regular_, 12.5f, name_box.x + S(30), name_box.y + S(7), app_.video_name ? kText : kTertiary, fitted(regular_, 12.5f, name, name_box.w - S(40)));
            if (button("##choosevideo", Rect{name_box.right() + S(8), y, choose_w, S(30)}, choose)) choose_video_file();
        } else {
            // 圖片序列：框裡寫的是「下一張要送的」那個圖片檔（就是下面預覽的那一張）；「選擇…」換一批圖片
            const std::string choose = L("選擇…");
            const float choose_w = text_width(regular_, 12.5f, choose) + S(24);
            const Rect name_box{left, y, width - choose_w - S(8), S(30)};
            dl->AddRectFilled(ImVec2(name_box.x, name_box.y), ImVec2(name_box.right(), name_box.bottom()), kWell, S(7));
            dl->AddRect(ImVec2(name_box.x + 0.5f, name_box.y + 0.5f), ImVec2(name_box.right() - 0.5f, name_box.bottom() - 0.5f), kSeparator, S(7));
            icon(dl, Icon::image_file, name_box.x + S(9), name_box.y + S(8), S(14), S(14), kSecondary);
            const std::optional<std::string> next = app_.next_image();
            const std::string name = next ? file_name(*next) : L("尚未選擇圖片");
            text(dl, regular_, 12.5f, name_box.x + S(30), name_box.y + S(7), next ? kText : kTertiary, fitted(regular_, 12.5f, name, name_box.w - S(40)));
            ImGui::SetCursorScreenPos(ImVec2(name_box.x, name_box.y));
            ImGui::Dummy(ImVec2(name_box.w, name_box.h));
            tooltip(next ? LF("下一張要送的圖片：%@", {*next}) : L("選擇要依序發射的圖片，或選一個資料夾"));
            // 系統的開檔對話框一次只能選檔案或選資料夾，所以「選擇…」先問是哪一種
            const Rect choose_rect{name_box.right() + S(8), y, choose_w, S(30)};
            if (button("##chooseimages", choose_rect, choose)) ImGui::OpenPopup("##imagesmenu");
            tooltip(L("選擇要依序發射的圖片（可以多選），或選資料夾：裡面的圖片全部加入。順序照檔名"));
            const std::string pick_files = L("選擇圖片檔…"), pick_folder = L("選擇資料夾…");
            const float menu_w = std::max(text_width(regular_, 12.5f, pick_files), text_width(regular_, 12.5f, pick_folder)) + S(28);
            ImGui::SetNextWindowPos(ImVec2(choose_rect.right() - menu_w - S(12), y + S(34)));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(6), S(6)));
            ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(8));
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(S(6), S(5)));
            ImGui::PushStyleColor(ImGuiCol_PopupBg, kMenu);
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, kMenuSelected);
            ImGui::PushStyleColor(ImGuiCol_Header, kMenuSelected);
            ImGui::PushStyleColor(ImGuiCol_Text, kText);
            if (ImGui::BeginPopup("##imagesmenu")) {
                close_popup_on_escape();
                ImGui::PushFont(regular_, 12.5f * scale_);
                const auto item = [&](const char* id, const std::string& label) {
                    const bool chosen = ImGui::Selectable(label.c_str(), false, ImGuiSelectableFlags_None, ImVec2(menu_w, 0));
                    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                    note_hit(id, Rect{a.x, a.y, b.x - a.x, b.y - a.y});
                    return chosen;
                };
                if (item("##imagesmenu/files", pick_files)) choose_images();
                if (item("##imagesmenu/folder", pick_folder)) choose_image_folder();
                ImGui::PopFont();
                ImGui::EndPopup();
            }
            ImGui::PopStyleColor(4);
            ImGui::PopStyleVar(3);
        }
        y += S(40);

        // ---- 預覽：縮成送出的大小（跟著發射模式）、印好畫布的字，就是會送出去的樣子。平常和側欄一樣寬；視窗矮的時候縮小，讓底下的東西都放得下
        const Rect preview{left + (width - preview_h * 4 / 3) / 2, y, preview_h * 4 / 3, preview_h};
        note_hit("##preview", preview);   // 同上：測試用它知道預覽畫在哪裡
        if (app_.source_preview) {
            picture(dl, app_.source_preview, preview, S(6));
        } else {
            dl->AddRectFilled(ImVec2(preview.x, preview.y), ImVec2(preview.right(), preview.bottom()), kPlaceholder, S(6));
            const std::string message = app_.source_message ? *app_.source_message : L("等待來源畫面");
            const float pad = std::min(S(16), preview.w / 10), wrap = preview.w - 2 * pad;
            dl->PushClipRect(ImVec2(preview.x, preview.y), ImVec2(preview.right(), preview.bottom()), true);
            paragraph(dl, regular_, 12, preview.x + pad, preview.y + (preview.h - paragraph_height(regular_, 12, message, wrap)) / 2, wrap, kTertiary, message, true);
            dl->PopClipRect();
        }
        y += preview.h + S(8);

        // ---- 影片的播放列
        if (is_video) {
            const Rect play{left, y, S(26), S(26)};
            note_hit("##play", play);
            ImGui::SetCursorScreenPos(ImVec2(play.x, play.y));
            ImGui::BeginDisabled(paused || pending);
            if (ImGui::InvisibleButton("##play", ImVec2(play.w, play.h))) app_.toggle_video_playback();
            const bool hovered = ImGui::IsItemHovered();
            ImGui::EndDisabled();
            tooltip(app_.video_playing ? L("暫停") : L("播放"));
            dl->AddRectFilled(ImVec2(play.x, play.y), ImVec2(play.right(), play.bottom()), hovered ? kButtonHover : kButton, S(6));
            dl->AddRect(ImVec2(play.x + 0.5f, play.y + 0.5f), ImVec2(play.right() - 0.5f, play.bottom() - 0.5f), kButtonRing, S(6));
            icon(dl, app_.video_playing ? Icon::pause : Icon::play, play.x + S(7.5f), play.y + S(7.5f), S(11), S(11), paused || pending ? kTertiary : kText);
            const std::string time = App::clock_text(app_.video_position) + " / " + App::clock_text(app_.video_duration);
            const float time_w = text_width(mono_, 11.5f, time);
            double position = app_.video_position;
            const Rect bar{play.right() + S(12), y, width - S(26) - S(12) - S(10) - time_w, S(26)};
            const bool moved = slider("##scrub", bar, position, 0, std::max(app_.video_duration, 0.1), kRx);
            const bool dragging = ImGui::IsItemActive();
            tooltip(L("播放位置"));
            if (moved) app_.scrub_video(position, true);
            else if (!dragging && ImGui::IsItemDeactivated()) app_.scrub_video(position, false);
            text(dl, mono_, 11.5f, rect.right() - S(16) - time_w, y + S(6), kSecondary, time);
            y += S(34);
        }
        // ---- 圖片序列的位置：上一張、下一張、拖到第幾張，以及「第幾張 / 共幾張」。指的都是「下一張要送的」那一張
        if (is_images) {
            const int count = static_cast<int>(app_.image_files.size()), index = app_.image_index;
            const auto step = [&](const char* id, Icon kind, float x, bool enabled, const std::string& title, int target) {
                const Rect box{x, y, S(26), S(26)};
                note_hit(id, box);
                ImGui::SetCursorScreenPos(ImVec2(box.x, box.y));
                ImGui::BeginDisabled(!enabled);
                const bool clicked = ImGui::InvisibleButton(id, ImVec2(box.w, box.h));
                const bool hovered = ImGui::IsItemHovered();
                ImGui::EndDisabled();
                tooltip(title);
                dl->AddRectFilled(ImVec2(box.x, box.y), ImVec2(box.right(), box.bottom()), enabled ? (hovered ? kButtonHover : kButton) : kDisabledFill, S(6));
                dl->AddRect(ImVec2(box.x + 0.5f, box.y + 0.5f), ImVec2(box.right() - 0.5f, box.bottom() - 0.5f), enabled ? kButtonRing : kSeparator, S(6));
                icon(dl, kind, box.x + S(7.5f), box.y + S(7.5f), S(11), S(11), enabled ? kText : kTertiary, 1.6f);
                if (clicked && enabled) app_.select_image(target);
            };
            step("##previmage", Icon::previous, left, index > 0, L("上一張圖片"), index - 1);
            step("##nextimage", Icon::next, left + S(30), index < count - 1, L("下一張圖片"), index + 1);
            const std::string place = std::to_string(index + 1) + " / " + std::to_string(count);
            const float place_w = text_width(mono_, 11.5f, place);
            if (count > 1) {
                double position = index + 1;
                const float bar_x = left + S(56) + S(12);
                const Rect bar{bar_x, y, rect.right() - S(16) - place_w - S(10) - bar_x, S(26)};
                if (slider("##imageposition", bar, position, 1, count, kRx)) app_.select_image(static_cast<int>(std::lround(position)) - 1);
                tooltip(L("下一張要送第幾張"));
            }
            text(dl, mono_, 11.5f, rect.right() - S(16) - place_w, y + S(6), kSecondary, place);
            y += S(34);
        }
        // 送出的大小跟著發射模式：96×72，模式 4–7 與 15 是 192×144
        const std::string sent_size = app_.tx_picture_size().text();
        const std::string size_note = app_.source_size ? LF("來源 %d×%d → 送出 %@", {app_.source_size->first, app_.source_size->second, sent_size}) : LF("來源 — → 送出 %@", {sent_size});
        text(dl, regular_, 11.5f, left, y, kTertiary, fitted(regular_, 11.5f, size_note, width));
        y += S(26);

        // ---- 循環播放、縮放方式
        const std::string fill = L("填滿"), fit = L("完整");
        const float scale_w = text_width(bold_, 12.5f, fill) + text_width(bold_, 12.5f, fit) + S(44);
        const Rect scale_rect{rect.right() - S(16) - scale_w, y, scale_w, S(28)};
        if (is_video) {
            if (checkbox("##loop", left, y + S(5), fitted(regular_, 12.5f, L("循環播放"), scale_rect.x - left - S(34)), settings.loop_video)) settings.loop_video = !settings.loop_video;
            tooltip(L("沒有勾：按下發射才開始播放，播完自動停止發射。勾了：影片循環播放，要自己按停止。兩種都是每送一張取當下那一格"));
        } else if (is_images) {
            // 圖片序列的「循環播放」和影片檔的是分開的兩個設定
            if (checkbox("##loopimages", left, y + S(5), fitted(regular_, 12.5f, L("循環播放"), scale_rect.x - left - S(34)), settings.loop_images)) settings.loop_images = !settings.loop_images;
            tooltip(L("沒有勾：從預覽的這一張送到最後一張，每張送一次，送完自動停止發射。勾了：送完最後一張再從第一張開始，要自己按停止"));
        } else {
            text(dl, regular_, 12.5f, left, y + S(6), kSecondary, fitted(regular_, 12.5f, L("縮放方式"), scale_rect.x - left - S(8)));
        }
        const int scale_mode = segmented("##scale", scale_rect, {fill, fit}, settings.scale_mode == ScaleMode::fill ? 0 : 1);
        settings.scale_mode = scale_mode == 0 ? ScaleMode::fill : ScaleMode::fit;
        tooltip(L("縮放方式。填滿：把畫面放大到蓋滿，裁掉多出來的邊。完整：整個畫面都留著，上下或左右補黑邊"));
        y += S(38);

        // ---- 畫布
        const std::string canvas = L("畫布"), top_label = L("上"), bottom_label = L("下");
        if (checkbox("##canvas", left, y + S(6), canvas, settings.canvas_enabled)) app_.set_canvas_enabled(!settings.canvas_enabled);
        tooltip(LF("在送出去的每一張畫面上印字，例如「CQ %@」。上面的預覽就是送出去的樣子", {settings.callsign.empty() ? L("呼號") : settings.callsign}));
        const float canvas_x = left + S(15) + S(8) + text_width(regular_, 12.5f, canvas) + S(10);
        const float position_w = std::max(S(62), text_width(bold_, 12.5f, top_label) + text_width(bold_, 12.5f, bottom_label) + S(36));
        const Rect position_rect{rect.right() - S(16) - position_w, y, position_w, S(30)};
        const Rect canvas_field{canvas_x, y, position_rect.x - S(8) - canvas_x, S(30)};
        if (canvas_buffer_ != settings.canvas_text && !ImGui::IsAnyItemActive()) canvas_buffer_ = settings.canvas_text;
        if (input_text("##canvastext", canvas_field, canvas_buffer_, L("要印的字"), false, false, 120)) settings.canvas_text = canvas_buffer_;
        const int position = segmented("##canvaspos", position_rect, {top_label, bottom_label}, settings.canvas_position == CanvasPosition::top ? 0 : 1);
        settings.canvas_position = position == 0 ? CanvasPosition::top : CanvasPosition::bottom;
        y += S(42);
        dl->AddLine(ImVec2(left, y), ImVec2(left + width, y), kSeparator);
        y += S(14);
        if (scroll_source) {
            ImGui::SetCursorScreenPos(ImVec2(left, y));
            ImGui::Dummy(ImVec2(1, 1));
            ImGui::EndChild();
            ImGui::PopStyleVar();
            dl = ImGui::GetWindowDrawList();
            y = content_top + source_h;
        }

        // ---- 發射模式
        text(dl, bold_, 12, left, y, kSecondary, mode_heading);
        y += S(24);
        mode_anchor_ = Rect{left, y, width, S(32)};
        if (popup_button("##mode", mode_anchor_, mode_label, mode != nullptr, nullptr, busy)) want_mode_menu_ = true;
        tooltip(busy ? L("發射中不能更換模式；來源可以隨時切換，下一張生效") : mode_label);
        y += S(40);
        if (adjustable_groups) {
            const auto group_text = [hf_split_hq](int n) { return hf_split_hq ? (n == 1 ? L("單組（微調）") : LF("%d 組（原版）", {n})) : std::to_string(n); };
            const int first_multi = mode->id == 8 ? 2 : 4;
            const int last_multi = mode->id == 10 ? 11 : first_multi;
            const float selector_width = hf_split_hq ? std::max(text_width(regular_, 12, group_text(1)), text_width(regular_, 12, group_text(last_multi))) + S(40) : S(66);
            const Rect selector{left + width - selector_width, y, selector_width, S(26)};
            const int selected = settings.picture_groups(mode->id, hf_split_hq);
            text(dl, regular_, 12, left, y + S(5), kSecondary, L("每張組數"));
            if (popup_button("##hqgroups", selector, group_text(selected), !busy))
                ImGui::OpenPopup("##hqgroupmenu");
            if (hf_split_hq) tooltip(L("選擇發射組數。接收時會自動辨認組數和模型。"));
            ImGui::SetNextWindowPos(ImVec2(selector.x, selector.bottom() + S(2)));
            if (ImGui::BeginPopup("##hqgroupmenu")) {
                close_popup_on_escape();
                for (int count = hf_split_hq ? 1 : first_multi; count <= last_multi; ++count) {
                    if (count > 1 && count < first_multi) continue;
                    if (ImGui::Selectable(group_text(count).c_str(), count == selected, 0, ImVec2(selector_width - S(12), 0))) {
                        settings.set_picture_groups(mode->id, hf_split_hq, count);
                        settings.save();
                    }
                    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                    note_hit("##hqgroups/" + std::to_string(count), Rect{a.x, a.y, b.x - a.x, b.y - a.y});
                }
                ImGui::EndPopup();
            }
            y += S(32);
        }
        paragraph(dl, regular_, 12, left, y, width, kTertiary, summary);
    }

    // ---- 影像疊加語音：短波與 FM 均提供 RADE V2／NORA V2。
    if (voice_row && !pure) {
        y += summary_h + S(10);
        float layout_w = 0;
        for (const auto each : voice::kLayouts) {
            if (!voice_only(each) && voice::supports(mode, each))
                layout_w = std::max(layout_w, text_width(regular_, 12.5f, picture_voice_title(each)));
        }
        layout_w += S(40);
        const Rect layout_rect{rect.right() - S(16) - layout_w, y, layout_w, S(28)};
        const bool can_edit = app_.can_edit_picture_overlay() && mode;
        ImGui::BeginDisabled(!can_edit);
        const float label_max_w = layout_rect.x - left - S(34);
        if (checkbox("##voice", left, y + S(5), fitted(regular_, 12.5f, L("影像疊加語音"), label_max_w), settings.voice_enabled)) {
            app_.set_picture_voice_enabled(!settings.voice_enabled);
        }
        ImGui::EndDisabled();
        tooltip(busy ? L("發射中可直接切換，不斷開 PTT") : L("發射時將所選語音來源與畫面一起送。接收會自動辨識語音。"));
        if (mode) draw_voice_menu(layout_rect, can_edit && settings.voice_enabled);
        if (voice_input_h > 0) {
            y += voice_input_h;
            const std::string label = L("語音來源");
            text(dl, regular_, 12, left, y + S(5), kSecondary, label);
            const float sx = left + text_width(regular_, 12, label) + S(10);
            const Rect source_rect{sx, y, left + width - sx, S(26)};
            if (app_.voice_source_locked_to_microphone()) {
                popup_button("##voicesourcelocked", source_rect, L("麥克風"), true, nullptr, true);
                tooltip(L("鏡頭模式固定使用麥克風"));
            } else {
                const int current = settings.voice_source == VoiceSource::video ? 1 : 0;
                const int selected = segmented("##voicesource", source_rect, {L("麥克風"), L("影片音軌")}, current, can_edit);
                if (selected != current) app_.set_voice_source(selected == 1 ? VoiceSource::video : VoiceSource::microphone);
            }
        }
        y += S(30);
    }
    if (!pure && !voice_note.empty()) {
        const float note_y = y + S(4);
        paragraph(dl, regular_, 12, left, note_y, width, tuning.empty() ? kTertiary : app_.voice_rx_synced ? kRx : kTx, voice_note);
        note_hit("##voicenote", Rect{left, note_y, width, voice_note_h});
    }

    // ---- 從底下往上排：說明、發射鈕、輸出音量
    float by = rect.bottom() - S(16) - hint_h;
    paragraph(dl, regular_, 11.5f, left, by, width, kTertiary, hint, true);
    by -= S(10) + S(44);
    const Rect tx_button{left, by, width, S(44)};
    note_hit("##transmit", tx_button);
    const bool can_start = app_.can_transmit() && !settings.callsign.empty() && !app_.decoding_recording();
    const bool enabled = busy || can_start;
    ImGui::SetCursorScreenPos(ImVec2(tx_button.x, tx_button.y));
    ImGui::BeginDisabled(!enabled);
    if (ImGui::InvisibleButton("##transmit", ImVec2(tx_button.w, tx_button.h))) app_.toggle_transmit();
    const bool tx_hovered = ImGui::IsItemHovered();
    ImGui::EndDisabled();
    const std::string tx_action = app_.tx_phase == App::TxPhase::idle ? L("開始發射") : L("停止發射");
    tooltip(settings.transmit_hotkey ? tx_action + " (" + settings.transmit_hotkey->display_text() + ")" : tx_action);
    const std::string tx_label = app_.tx_phase == App::TxPhase::idle ? L("開始發射") : app_.tx_phase == App::TxPhase::stopping ? (pure || paused ? L("語音收尾中") : L("這張送完就停止…")) : L("停止發射");
    if (busy) {
        dl->AddRectFilled(ImVec2(tx_button.x, tx_button.y), ImVec2(tx_button.right(), tx_button.bottom()), tx_hovered ? rgb(0x2B2118) : kAside, S(9));
        dl->AddRect(ImVec2(tx_button.x + 1, tx_button.y + 1), ImVec2(tx_button.right() - 1, tx_button.bottom() - 1), kTx, S(9), S(2));
    } else {
        dl->AddRectFilled(ImVec2(tx_button.x, tx_button.y), ImVec2(tx_button.right(), tx_button.bottom()), enabled ? (tx_hovered ? rgb(0xFFB888) : kTx) : kDisabledFill, S(9));
    }
    const std::string tx_shown = fitted(bold_, 15, tx_label, tx_button.w - S(16));
    text(dl, bold_, 15, tx_button.x + (tx_button.w - text_width(bold_, 15, tx_shown)) / 2, tx_button.y + (tx_button.h - S(15)) / 2 - S(2), busy ? kTx : enabled ? kTxInk : kTertiary, tx_shown);
    by -= S(14) + S(22);
    const std::string level_label = L("輸出音量"), level_value = App::db_text(settings.output_level_db);
    text(dl, regular_, 12.5f, left, by + S(3), kSecondary, level_label);
    const float level_value_w = text_width(mono_, 12, "−40 dB");
    text(dl, mono_, 12, rect.right() - S(16) - text_width(mono_, 12, level_value), by + S(3), kText, level_value);
    const float slider_x = left + text_width(regular_, 12.5f, level_label) + S(12);
    double level = settings.output_level_db;
    if (slider("##level", Rect{slider_x, by, rect.right() - S(16) - level_value_w - S(10) - slider_x, S(22)}, level, -40, 0, kTx)) settings.output_level_db = std::round(level);
    tooltip(L("送去電台的聲音大小。發射中看著電台的 ALC 調：ALC 剛好不動或只動一點點"));
    if (pure) return;
    by -= S(8) + S(28);
    const float tag_w = S(45), gap = S(5), tag_x = left + width - (3 * tag_w + 2 * gap);
    const bool can_tag = app_.tx_phase != App::TxPhase::stopping;
    text(dl, regular_, 12.5f, left, by + S(6), kSecondary, fitted(regular_, 12.5f, L("通聯標記"), tag_x - left - gap));
    const auto tag_button = [&](const char* key, const char* label, int column, int tag_id) {
        const bool selected = app_.tx_contact_tag.id == tag_id;
        if (button(key, {tag_x + column * (tag_w + gap), by, tag_w, S(28)}, label, can_tag, nullptr, {}, selected)) {
            if (selected) app_.tx_contact_tag = {};
            else if (tag_id == NBTV_TAG_QSY) ImGui::OpenPopup("##qsyeditor");
            else app_.tx_contact_tag = {tag_id, 0};
        }
        if (app_.tx_contact_tag.id == tag_id) tooltip(contact_tag_text(app_.tx_contact_tag) + "\n" + L("每張畫面都會重送選定的標記。再按一次即可取消。"));
        else if (tag_id == NBTV_TAG_QSY) tooltip(L("QSY 頻率（kHz）"));
    };
    tag_button("##tagcq", "CQ", 0, NBTV_TAG_CQ);
    tag_button("##tagqsy", "QSY…", 1, NBTV_TAG_QSY);
    tag_button("##tag73", "73", 2, NBTV_TAG_73);
    if (ImGui::BeginPopup("##qsyeditor")) {
        close_popup_on_escape();
        ImGui::PushFont(regular_, 13 * scale_);
        ImGui::TextUnformatted(L("QSY 頻率（kHz）").c_str());
        ImGui::TextUnformatted(L("短波請填 USB 模式下的電台顯示頻率。").c_str());
        const auto field = ImGui::GetCursorScreenPos();
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        input_text("##qsyfrequency", Rect{field.x, field.y, S(152), S(30)}, qsy_khz_, "7128.5", true);
        const bool enter = ImGui::IsItemActive() && ImGui::IsKeyPressed(ImGuiKey_Enter);
        const auto hz = qsy_frequency_hz(qsy_khz_);
        if (button("##qsyapply", {field.x + S(160), field.y, S(64), S(30)}, L("套用"), can_tag && hz.has_value()) || (can_tag && hz && enter)) {
            app_.tx_contact_tag = {NBTV_TAG_QSY, *hz};
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopFont();
        ImGui::EndPopup();
    }
}

// ---------------------------------------------------------------- 浮在上面的面板

void UI::draw_mode_menu() {
    if (want_mode_menu_) {
        ImGui::OpenPopup("##modemenu");
        ImGui::SetNextWindowScroll(ImVec2(-1, 0));
        want_mode_menu_ = false;
    }
    if (!ImGui::IsPopupOpen("##modemenu")) return;
    // 四組：標準畫面的、給 FM 用的快速模式（標準畫面、幀裡沒有導頻）、給 FM 用的大畫面、大畫面而且幀裡沒有導頻的。
    // 哪個模式在哪一組看核心的模式表，不看編號
    const modes::MenuGroups groups = modes::menu_groups();
    struct Section {
        std::string title, note;
        const std::vector<ModeInfo>* list;
    };
    std::vector<Section> sections;
    if (!groups.standard.empty()) sections.push_back({L("短波模式"), L("訊號愈弱畫面愈糊，不會整張收不到；兩邊要用同一份權重"), &groups.standard});
    // 說明裡的畫面大小取自那一組的第一個模式
    if (!groups.quick.empty()) {
        sections.push_back({L("FM 語音通道用的快速模式，幀裡沒有導頻（實驗中）"),
                            LF("畫面 %@。和最快的模式一樣快、比較清楚；只給訊號穩定的 FM 用，不適合短波", {groups.quick.front().picture.text()}), &groups.quick});
    }
    if (!groups.large.empty()) {
        sections.push_back({L("FM 語音通道用的大畫面（實驗中）"),
                            LF("畫面 %@，比較清楚。給 VHF／UHF 的 FM 用：訊號弱時比上面的模式差，不適合短波", {groups.large.front().picture.text()}), &groups.large});
    }
    if (!groups.pilot_free.empty()) {
        sections.push_back({L("FM 大畫面，幀裡沒有導頻（實驗中）"),
                            LF("畫面 %@。同樣的時間多送 2 成的資料；只給訊號穩定的 FM 用，不適合短波", {groups.pilot_free.front().picture.text()}), &groups.pilot_free});
    }
    // 每一組的標題是粗體的一行：別的語言比較長、字型又比較寬的時候（Linux 上的英文、西班牙文），選單跟著加寬到放得下，
    // 最多加到 480（再長的在下面折成兩行）
    float w = std::max(S(400), mode_anchor_.w + S(90));
    for (const Section& section : sections) w = std::max(w, std::min(S(480), text_width(bold_, 12, section.title) + S(44)));
    w = std::min(w, std::max(S(280), ImGui::GetIO().DisplaySize.x - S(16)));
    // 選單若在按鈕上下都放不下，往側欄左邊開，保留側欄的操作位置。比畫面高時由彈出選單捲動。
    const float display_h = ImGui::GetIO().DisplaySize.y, edge = S(8);
    float menu_top = mode_anchor_.bottom() + S(6);
    float menu_left = std::max(edge, mode_anchor_.right() - w);
    if (mode_menu_height_ > 0 && menu_top + mode_menu_height_ > display_h - edge) {
        const float above = mode_anchor_.y - S(6) - mode_menu_height_;
        menu_top = above >= edge ? above : std::max(edge, display_h - edge - mode_menu_height_);
        if (above < edge && mode_anchor_.x - S(6) - w >= edge) menu_left = mode_anchor_.x - S(6) - w;
    }
    ImGui::SetNextWindowPos(ImVec2(menu_left, menu_top));
    ImGui::SetNextWindowSize(ImVec2(w, 0));
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(w, std::max(S(160), display_h - 2 * edge)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10), S(12)));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(11));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kMenu);
    ImGui::PushStyleColor(ImGuiCol_Border, kButtonRing);
    if (ImGui::BeginPopup("##modemenu")) {
        close_popup_on_escape();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const ImVec2 clip_min = dl->GetClipRectMin(), clip_max = dl->GetClipRectMax();
        note_hit("##modeview", Rect{clip_min.x, clip_min.y, clip_max.x - clip_min.x, clip_max.y - clip_min.y});
        const float inner = ImGui::GetContentRegionAvail().x;
        const float col_name = origin.x + S(34), col_quality = origin.x + S(110), col_time = origin.x + inner - S(120), col_content = origin.x + inner - S(10);
        float y = origin.y;
        const float help_y = y;
        const auto help = voice::available() ? L("自動辨識影像、影像＋語音、RADE V1／V2、NORA V1／V2 及 Mondrian。接收模式不影響發射。")
                                             : L("模式（自動偵測）");
        y += paragraph(dl, regular_, 12, origin.x + S(12), y, inner - S(24), kSecondary, help);
        note_hit("##modehelp", Rect{origin.x, help_y, inner, y - help_y});
        y += S(10);
        text(dl, regular_, 11.5f, col_name, y, kTertiary, L("模式"));
        text(dl, regular_, 11.5f, col_time - text_width(regular_, 11.5f, L("每張")), y, kTertiary, L("每張"));
        text(dl, regular_, 11.5f, col_content - text_width(regular_, 11.5f, L("內容")), y, kTertiary, L("內容"));
        y += S(24);
        const float row_height = display_h <= S(720) ? S(26) : S(30);
        // 一組：標題、一段說明、每個模式一列
        bool first_group = true;
        for (const Section& section : sections) {
            if (!first_group) y += S(8);   // 和上一組隔開
            first_group = false;
            for (const std::string& line : wrap(bold_, 12, section.title, inner - S(24))) {
                text(dl, bold_, 12, origin.x + S(12), y, kSecondary, line);
                y += S(16);
            }
            y += S(3);
            y += paragraph(dl, regular_, 11.5f, origin.x + S(12), y, inner - S(24), kTertiary, section.note) + S(8);
            for (const ModeInfo& mode : *section.list) {
                const Rect row{origin.x, y, inner, row_height};
                note_hit("##moderow/" + std::to_string(mode.id), row);
                ImGui::SetCursorScreenPos(ImVec2(row.x, row.y));
                ImGui::PushID(mode.id);
                const bool clicked = ImGui::InvisibleButton("##moderow", ImVec2(row.w, row.h));
                ImGui::PopID();
                const bool selected = mode.id == app_.settings.tx_mode_id;
                if (selected || ImGui::IsItemHovered()) dl->AddRectFilled(ImVec2(row.x, row.y), ImVec2(row.right(), row.bottom()), kMenuSelected, S(7));
                if (selected) icon(dl, Icon::check, row.x + S(10), row.y + (row.h - S(14)) / 2, S(14), S(14), kRx, 2.0f);
                const float ty = row.y + (row.h - S(16)) / 2;
                text(dl, bold_, 13, col_name, ty, kText, mode.name());
                const bool split = app_.voice_on() && !app_.scheduled_run && !app_.video_voice_problem();
                const auto layout = voice::picture_layout(&mode, app_.settings.voice_layout);
                const std::string seconds = mode.seconds_text(app_.settings.picture_groups(mode.id, split && !mode.fm()),
                                                              split ? voice::slow_factor(layout) : 1.0);
                const std::string content = mode.content_text();
                const float seconds_x = col_time - text_width(mono_, 13, seconds);
                // 中間那一欄放不下時截短（別的語言的說法比較長），不要蓋到每張幾秒
                text(dl, regular_, 12.5f, col_quality, ty, kSecondary, fitted(regular_, 12.5f, mode.menu_detail(), seconds_x - S(8) - col_quality));
                text(dl, mono_, 13, seconds_x, ty, kText, seconds);
                text(dl, regular_, 12.5f, col_content - text_width(regular_, 12.5f, content), ty, kSecondary, content);
                if (clicked) {
                    app_.choose_mode(mode.id);
                    ImGui::CloseCurrentPopup();
                }
                y += row.h + S(2);
            }
        }
        if (sections.empty()) {
            text(dl, regular_, 12.5f, origin.x + S(12), y, kSecondary, L("沒有可以用的模式"));
            y += S(22);
            text(dl, regular_, 11.5f, origin.x + S(12), y, kTertiary, L("找不到模型的權重檔"));
            y += S(24);
        }
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(inner, y - origin.y));
        mode_menu_height_ = y - origin.y + 2 * S(12);   // 加上選單上下的留白
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

void UI::draw_spots(App::SpotSource source) {
    const bool hamdv = source == App::SpotSource::hamdv;
    bool& open = hamdv ? show_hamdv_spots_ : show_spots_;
    const auto size = ImGui::GetIO().DisplaySize;
    const auto list = app_.spot_list(source);
    const bool online = list.status == NBTV_REPORTER_ONLINE;
    const bool ready = online && app_.can_tune_spot() && !setup_wizard_.active();
    auto& click = hamdv ? hamdv_spot_click_ : spot_click_;
    const auto count = hamdv && online ? " (" + std::to_string(list.rows.size()) + ")" : "";
    const auto title = hamdv ? L("HamDV 公開回報") + count + "###hamdvreports" : "NBeeTV Spots";
    const bool cascade = hamdv && show_spots_;
    ImGui::SetNextWindowPos(ImVec2(S(cascade ? 46 : 20), S(cascade ? 102 : 64)), ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(ImVec2(S(hamdv ? 966 : 770), S(hamdv ? 370 : 330)), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(size.x, S(hamdv ? 836 : 650)), std::min(size.y, S(210))), size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(14), S(12)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(9));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(8), S(6)));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(S(8), S(6)));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, kPanel);
    ImGui::PushStyleColor(ImGuiCol_Border, kButtonRing);
    ImGui::PushStyleColor(ImGuiCol_TitleBg, kButton);
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, kButton);
    ImGui::PushStyleColor(ImGuiCol_TableHeaderBg, kWell);
    ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, kMenu);
    ImGui::PushStyleColor(ImGuiCol_Header, kRxPill);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, kButtonHover);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, kTrack);
    if (ImGui::Begin(title.c_str(), &open, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse)) {
        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            open = false;
        const float width = ImGui::GetContentRegionAvail().x;
        const auto origin = ImGui::GetCursorScreenPos();
        const auto map_label = L("開啟 HamDV 地圖");
        const float map_width = text_width(regular_, 13, map_label) + S(24);
        if (hamdv) ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, online ? kRx : kSecondary);
        ImGui::TextUnformatted(hamdv ? "hamdv.rfcake.com" : "qso.freedv.org");
        ImGui::PopStyleColor();
        ImGui::SameLine(0, S(16));
        std::string hint;
        if (list.status == NBTV_REPORTER_REFUSED)
            hint = hamdv ? L("伺服器拒絕連線，請重新開啟 HamDV。") : L("伺服器拒絕連線，請重新開啟 Spots。");
        else if (list.status == NBTV_REPORTER_RETRY) hint = L("連線失敗，稍後重試");
        else if (!online) hint = hamdv ? L("正在連線到 HamDV…") : L("正在連線到 FreeDV Reporter…");
        else if (list.rows.empty()) hint = hamdv ? L("目前沒有 HamDV 電台回報。") : L("目前沒有使用 NBeeTV 的電台。");
        else if (!app_.cat_configured()) {
            hint = L("未啟用 CAT，僅供查看。");
            if (hamdv) hint += " " + L("右鍵點擊呼號可直接開啟 QRZ.com");
        }
        else if (app_.cat_busy) hint = L("正在與電台通訊…");
        else if (!ready) hint = L("請在接收時操作，並先關閉定時發射。");
        else hint = L("連按兩下電台可用 CAT 切換頻率；右鍵點擊呼號可開啟 QRZ.com。");
        if (hamdv) {
            const float x = origin.x + width - map_width;
            const auto label = fitted(regular_, 13, hint, std::max(S(10), x - ImGui::GetCursorScreenPos().x - S(12)));
            ImGui::TextUnformatted(label.c_str());
            if (label != hint) tooltip(hint);
            ImGui::SameLine();
            if (button("##hamdvreportsmap", {x, origin.y, map_width, S(27)}, map_label))
                App::open_external_url("https://hamdv.rfcake.com/");
        } else ImGui::TextUnformatted(hint.c_str());
        ImGui::Spacing();
        if (!ready || !ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) ||
            (click.target && click.target != app_.cat_target())) click = {};
        const auto previous = click.station;
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) click = {};
        const auto legend = hamdv ? L("RX 表示最近 5 秒有收訊，呼號與 SNR 顯示最近 5 分鐘內的最後一次收訊。") : "";
        const auto& notice = app_.spot_notice(source);
        const bool feedback = app_.cat_configured() && !app_.cat_busy && !notice.empty();
        float footer = hamdv ? ImGui::CalcTextSize(legend.c_str(), nullptr, false, width).y + S(9)
                             : ImGui::GetTextLineHeightWithSpacing() + S(5);
        if (hamdv && feedback) footer += ImGui::GetTextLineHeightWithSpacing();
        if (ImGui::BeginTable("##spotlist", hamdv ? 8 : 6, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_NoSavedSettings,
                              ImVec2(0, -footer))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn(L("呼號").c_str(), ImGuiTableColumnFlags_WidthFixed, S(hamdv ? 96 : 105));
            ImGui::TableSetupColumn(L("網格").c_str(), ImGuiTableColumnFlags_WidthFixed, S(hamdv ? 62 : 70));
            ImGui::TableSetupColumn(L("頻率（kHz）").c_str(), ImGuiTableColumnFlags_WidthFixed, S(hamdv ? 112 : 124));
            if (hamdv) ImGui::TableSetupColumn(L("模式").c_str(), ImGuiTableColumnFlags_WidthFixed, S(92));
            const auto status = L("狀態");
            const auto idle = L("待機");
            const float status_width = std::max(hamdv ? ImGui::CalcTextSize(idle.c_str()).x + S(4) : S(30),
                                                ImGui::CalcTextSize(status.c_str()).x + S(4));
            ImGui::TableSetupColumn(status.c_str(), ImGuiTableColumnFlags_WidthFixed, status_width);
            if (hamdv) ImGui::TableSetupColumn(L("收到的呼號").c_str(), ImGuiTableColumnFlags_WidthFixed, S(96));
            const auto snr = hamdv ? "SNR (dB)" : L("語音 SNR（dB）");
            ImGui::TableSetupColumn(snr.c_str(), ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize(snr.c_str()).x + S(4));
            ImGui::TableSetupColumn(L("訊息").c_str(), ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(list.rows.size()));
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const auto& row = list.rows[static_cast<std::size_t>(i)];
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    const auto id = (hamdv ? "##hamdvspot/" : "##spot/") + std::to_string(row.id);
                    const auto pos = ImGui::GetCursorScreenPos();
                    const float call_w = ImGui::GetColumnWidth(0);
                    const auto key = std::make_pair(row.id, row.hz);
                    ImGui::Selectable(id.c_str(), previous == key, ImGuiSelectableFlags_SpanAllColumns);
                    const auto min = ImGui::GetItemRectMin(), extent = ImGui::GetItemRectSize();
                    note_hit(id, {min.x, min.y, extent.x, extent.y});
                    const Rect call_rect{min.x, min.y, call_w, extent.y};
                    note_hit(id + "/call", call_rect);
                    if (open && ready && row.id && row.hz > 0 && ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                        // 更新列表可能會讓同一位置換成別台，兩下必須點到同一連線、同一頻率。
                        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && previous == key)
                            app_.tune_spot(row.id, row.hz, source);
                        click = {key, app_.cat_target()};
                    }
                    const ImVec2 mouse = ImGui::GetIO().MousePos;
                    const bool on_call = mouse.x >= call_rect.x && mouse.x <= call_rect.right() &&
                                         mouse.y >= call_rect.y && mouse.y <= call_rect.bottom();
                    if (on_call && ImGui::IsItemHovered()) {
                        if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) app_.open_spot_qrz(row.callsign);
                        const bool clipped = text_width(mono_bold_, 13, row.callsign) > call_w - S(6);
                        tooltip(clipped ? std::string(row.callsign) + "\n" + L("右鍵點擊呼號可直接開啟 QRZ.com")
                                        : L("右鍵點擊呼號可直接開啟 QRZ.com"));
                    }
                    text(ImGui::GetWindowDrawList(), mono_bold_, 13, pos.x, pos.y, kText, row.callsign);
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(row.grid);
                    ImGui::TableSetColumnIndex(2);
                    const auto khz = App::format_khz(row.hz);
                    ImGui::PushFont(mono_, S(13));
                    ImGui::TextUnformatted(row.hz > 0 ? khz.c_str() : "—");
                    ImGui::PopFont();
                    if (hamdv) {
                        ImGui::TableSetColumnIndex(3);
                        const char* mode = row.mode && *row.mode ? row.mode : "—";
                        ImGui::TextUnformatted(mode);
                        if (ImGui::GetItemRectSize().x > ImGui::GetColumnWidth(3) - S(12)) tooltip(mode);
                    }
                    ImGui::TableSetColumnIndex(hamdv ? 4 : 3);
                    const auto cell = ImGui::GetCursorScreenPos();
                    const float width = ImGui::GetContentRegionAvail().x, height = ImGui::GetTextLineHeight();
                    if (row.transmitting || (!row.related && (hamdv || row.receiving))) {
                        const auto* label = row.transmitting ? "TX" : row.receiving ? "RX" : idle.c_str();
                        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (width - ImGui::CalcTextSize(label).x) / 2);
                        ImGui::PushStyleColor(ImGuiCol_Text, row.transmitting ? kTx : row.receiving ? kRx : kTertiary);
                        ImGui::TextUnformatted(label);
                        ImGui::PopStyleColor();
                    } else {
                        const ImVec2 center(cell.x + width / 2, cell.y + height / 2);
                        ImGui::Dummy(ImVec2(width, height));
                        ImGui::GetWindowDrawList()->AddCircleFilled(center, S(5), row.related ? kSpotMatch : kTertiary);
                        note_hit(id + "/dot", {center.x - S(5), center.y - S(5), S(10), S(10)});
                        tooltip(row.related ? L("同頻電台在本台發射期間回報收訊（最近 5 秒）") : L("無近期收訊回報"));
                    }
                    if (hamdv) {
                        ImGui::TableSetColumnIndex(5);
                        ImGui::PushFont(mono_, S(13));
                        const char* heard = row.heard && *row.heard ? row.heard : "—";
                        ImGui::TextUnformatted(heard);
                        if (ImGui::GetItemRectSize().x > ImGui::GetColumnWidth(5) - S(12)) tooltip(heard);
                        ImGui::PopFont();
                    }
                    ImGui::TableSetColumnIndex(hamdv ? 6 : 4);
                    const auto value = App::spot_snr_text(row, source);
                    ImGui::PushFont(mono_, S(13));
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(value.c_str()).x) / 2);
                    ImGui::TextUnformatted(value.c_str());
                    ImGui::PopFont();
                    ImGui::TableSetColumnIndex(hamdv ? 7 : 5);
                    const bool clipped = text_width(regular_, 13, row.message) > ImGui::GetContentRegionAvail().x;
                    ImGui::TextUnformatted(row.message);
                    if (clipped) tooltip(row.message);
                }
            }
            ImGui::EndTable();
        }
        if (feedback) ImGui::TextUnformatted(notice.c_str());
        if (hamdv) {
            ImGui::PushStyleColor(ImGuiCol_Text, kSecondary);
            ImGui::TextWrapped("%s", legend.c_str());
            ImGui::PopStyleColor();
        }
    }
    ImGui::End();
    ImGui::PopStyleColor(9);
    ImGui::PopStyleVar(5);
    if (!open) {
        click = {};
        app_.set_spots_open(false, source);
    }
}

void UI::draw_cat_menu() {
    if (!ImGui::IsPopupOpen("##catmenu")) return;
    if (!app_.settings.uses_cat()) {
        if (ImGui::BeginPopup("##catmenu")) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        return;
    }
    const float w = S(390);
    ImGui::SetNextWindowPos(ImVec2(cat_anchor_.right() - w, cat_anchor_.bottom() + S(8)));
    ImGui::SetNextWindowSize(ImVec2(w, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(16), S(16)));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(11));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kMenu);
    ImGui::PushStyleColor(ImGuiCol_Border, kButtonRing);
    if (ImGui::BeginPopup("##catmenu")) {
        close_popup_on_escape();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float left = origin.x, inner = w - S(32);
        float y = origin.y;
        const bool configured = app_.cat_configured();
        const bool ready = app_.can_control_cat() && !setup_wizard_.active();
        const auto* reply = app_.cat_reading();
        const auto line = [&](const std::string& s, ImU32 color = kSecondary) {
            y += paragraph(dl, regular_, 12, left, y, inner, color, s) + S(8);
        };
        const auto action = [&](const std::string& label) {
            const float width = std::max(S(90), text_width(regular_, 12.5f, label) + S(22));
            return Rect{left + inner - width, y, width, S(30)};
        };
        const std::string read = configured ? L("讀取電台") : L("設定…");
        const Rect top = action(read);
        text(dl, bold_, 14, left, y, kText, L("CAT 電台控制"));
        if (configured) {
            text(dl, regular_, 12, left, y + S(20), kSecondary,
                 fitted(regular_, 12, app_.settings.ptt_summary(), top.x - left - S(8)));
            if (button("##catread", top, read, ready)) app_.run_cat();
        } else if (button("##catsettings", top, read)) {
            ImGui::CloseCurrentPopup();
            show_settings = true;
        }
        y += S(44);
        dl->AddLine(ImVec2(left, y), ImVec2(left + inner, y), kSeparator);
        y += S(12);
        if (reply && reply->state.status == NBTV_CAT_OK) {
            const auto& state = reply->state;
            if (state.receiver) line(std::string("SmartSDR · Slice ") + static_cast<char>(state.receiver));
            const auto title = [](int mode) {
                switch (mode) {
                case NBTV_CAT_USB: return "USB";
                case NBTV_CAT_PKTUSB: return "USB-D";
                case NBTV_CAT_FM: return "FM";
                case NBTV_CAT_PKTFM: return "FM-D";
                case NBTV_CAT_LSB: return "LSB";
                case NBTV_CAT_PKTLSB: return "LSB-D";
                default: return "—";
                }
            };
            const auto frequency = App::format_khz(state.hz);
            if (reset_cat_frequency_ || ImGui::IsWindowAppearing()) cat_khz_ = frequency;
            text(dl, mono_bold_, 18, left, y, kRx, state.hz ? frequency + " kHz" : "—");
            const std::string mode = title(state.mode) + (state.width > 0 ? "   " + std::to_string(state.width) + " Hz" : std::string());
            text(dl, mono_bold_, 13, left + inner - text_width(mono_bold_, 13, mode), y + S(3), kText, mode);
            y += S(36);
            if (state.can_set_freq) {
                line(L("電台頻率（kHz）"));
                const std::string label = L("設定頻率");
                const Rect apply = action(label);
                bool submitted = false;
                ImGui::BeginDisabled(!ready);
                input_text("##catkhz", Rect{left, y, apply.x - left - S(10), apply.h}, cat_khz_, "kHz", true, false, 0, &submitted);
                ImGui::EndDisabled();
                const auto hz = nbtv_cat_parse_khz(cat_khz_.c_str());
                const bool enabled = ready && hz && hz != state.hz;
                const bool clicked = button("##catfreq", apply, label, enabled);
                if (enabled && (submitted || clicked)) app_.run_cat(hz);
                y += S(40);
                if (!hz) line(L("請輸入有效的 kHz 頻率，最多三位小數。"), kTx);
            }
            if (state.modes) {
                line(L("模式"));
                std::vector<int> modes;
                std::vector<std::string> labels;
                int selected = -1;
                for (int bit : {NBTV_CAT_PKTUSB, NBTV_CAT_PKTFM}) {
                    if (!(bit & state.modes)) continue;
                    if (bit == state.mode) selected = static_cast<int>(modes.size());
                    modes.push_back(bit);
                    labels.emplace_back(title(bit));
                }
                const Rect choices{left, y, inner, S(30)};
                const int chosen = segmented("##catmode", choices, labels, selected, ready);
                if (ready && chosen >= 0 && chosen != selected) app_.run_cat(0, modes[chosen]);
                y += S(40);
            } else if (!state.can_set_freq) line(L("只能讀取"));
        }
        reset_cat_frequency_ = app_.cat_busy;
        if (app_.cat_busy) line(L("正在與電台通訊…"), kRx);
        else if (!configured) line(L("請在「PTT 控制」中完成 CAT 連線設定。"));
        else if (!ready) line(L("請在接收時操作，並先關閉定時發射。"), kTx);
        else if (!reply) line(L("請先讀取電台，再調整頻率或模式。"));
        else if (!reply->message.empty()) line(reply->message, reply->state.status == NBTV_CAT_OK ? kRx : kTx);
        line(L("短波數據模式請使用 USB-D／DATA-U。"), kTertiary);
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(inner, y - origin.y));
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

void UI::draw_schedule_menu() {
    if (want_schedule_menu_) {
        ImGui::OpenPopup("##schedulemenu");
        want_schedule_menu_ = false;
    }
    Settings& settings = app_.settings;
    const float w = S(372);
    ImGui::SetNextWindowPos(ImVec2(schedule_anchor_.right() - w, schedule_anchor_.bottom() + S(8)));
    ImGui::SetNextWindowSize(ImVec2(w, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(16), S(16)));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(11));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kMenu);
    ImGui::PushStyleColor(ImGuiCol_Border, kButtonRing);
    if (ImGui::BeginPopup("##schedulemenu")) {
        close_popup_on_escape();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float inner = w - S(32), left = origin.x;
        float y = origin.y;
        text(dl, bold_, 14, left, y, kText, L("定時發射"));
        y += S(22);
        y += paragraph(dl, regular_, 12, left, y, inner, kSecondary, L("到了時間自動把影片檔從頭發射一次，播完就停止")) + S(12);
        ImGui::BeginDisabled(app_.cat_busy);
        if (checkbox("##armed", left, y, L("開啟定時發射"), app_.schedule_armed)) app_.set_schedule_armed(!app_.schedule_armed);
        ImGui::EndDisabled();
        y += S(30);
        text(dl, regular_, 12, left, y, kSecondary, L("每隔幾分鐘"));
        y += S(22);
        std::vector<std::string> labels;
        int selected = 0;
        for (std::size_t i = 0; i < schedule::intervals().size(); ++i) {
            labels.push_back(std::to_string(schedule::intervals()[i]));
            if (schedule::intervals()[i] == settings.schedule_interval_minutes) selected = static_cast<int>(i);
        }
        const int chosen = segmented("##interval", Rect{left, y, inner, S(30)}, labels, selected);
        if (chosen != selected) {
            settings.schedule_interval_minutes = schedule::intervals()[static_cast<std::size_t>(chosen)];
            app_.schedule_interval_changed();
        }
        y += S(40);
        y += paragraph(dl, regular_, 12, left, y, inner, kSecondary, LF("每小時的 %@ 分整", {schedule::minutes_text(settings.schedule_interval_minutes)})) + S(10);
        text(dl, regular_, 12, left, y, kSecondary, L("要播的影片"));
        y += S(22);
        const std::string choose = L("選擇…");
        const float choose_w = text_width(regular_, 12.5f, choose) + S(24);
        const Rect name_box{left, y, inner - choose_w - S(8), S(30)};
        dl->AddRectFilled(ImVec2(name_box.x, name_box.y), ImVec2(name_box.right(), name_box.bottom()), kWell, S(7));
        dl->AddRect(ImVec2(name_box.x + 0.5f, name_box.y + 0.5f), ImVec2(name_box.right() - 0.5f, name_box.bottom() - 0.5f), kSeparator, S(7));
        icon(dl, Icon::video_file, name_box.x + S(9), name_box.y + S(8), S(14), S(14), kSecondary);
        const std::string duration = app_.video_name && !app_.video_is_image ? App::clock_text(app_.video_duration) : std::string();
        const float duration_w = duration.empty() ? 0 : text_width(mono_, 11.5f, duration) + S(10);
        text(dl, regular_, 12.5f, name_box.x + S(30), name_box.y + S(7), app_.video_name ? kText : kTertiary,
             fitted(regular_, 12.5f, app_.video_name ? *app_.video_name : L("尚未選擇影片檔"), name_box.w - S(40) - duration_w));
        if (!duration.empty()) text(dl, mono_, 11.5f, name_box.right() - duration_w, name_box.y + S(8), kTertiary, duration);
        if (button("##schedulevideo", Rect{name_box.right() + S(8), y, choose_w, S(30)}, choose)) choose_video_file();
        y += S(40);
        if (app_.video_is_image) {
            y += paragraph(dl, regular_, 11.5f, left, y, inner, kTertiary, LF("選的是圖片：每次連續送 %d 秒", {static_cast<int>(App::still_schedule_seconds)})) + S(6);
        }
        if (checkbox("##busy", left, y, L("正在收別人的畫面時，那一次不發射"), settings.schedule_skip_when_busy)) settings.schedule_skip_when_busy = !settings.schedule_skip_when_busy;
        y += S(32);
        dl->AddLine(ImVec2(left, y), ImVec2(left + inner, y), kSeparator);
        y += S(14);
        std::string state;
        if (app_.scheduled_run) state = L("正在發射這一次的影片");
        else if (!app_.schedule_armed) state = L("目前關著，不會自己發射");
        else if (const std::optional<std::string> problem = app_.schedule_problem()) state = LF("%@，到了時間不會發射", {*problem});
        else if (app_.schedule_next_fire) state = LF("下一次 %@", {schedule::clock_text(*app_.schedule_next_fire)});
        y += paragraph(dl, bold_, 12.5f, left, y, inner, kText, state) + S(4);
        if (app_.schedule_last_event) {
            y += paragraph(dl, regular_, 12, left, y, inner, kSecondary, LF("上一次：%@", {*app_.schedule_last_event})) + S(6);
        }
        for (const std::string& note : {L("用當時選的發射模式；來源是鏡頭的話，播完會換回鏡頭。正在發射時到了時間，那一次就跳過。"),
                                             L("開著的時候會請系統不要因為閒置而睡眠；重新開啟 app 之後要再打開一次。")}) {
            y += paragraph(dl, regular_, 11.5f, left, y, inner, kTertiary, note) + S(4);
        }
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(inner, y - origin.y));
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

/// 按了「儲存影片」跳出來的一小塊：存檔之前的選項「在每一張的左上角印上訊雜比」，按「儲存…」才開系統的存檔對話框。
/// macOS 版把這個選項放在系統的存檔對話框裡；這裡的存檔對話框也是系統畫的，但 SDL 沒有辦法往裡面加東西，所以放在它前面一步。
/// 勾不勾當下就記進設定，下一次存影片時沿用。
void UI::draw_save_video_menu() {
    if (want_save_video_menu_) {
        pending_video_frames_ = app_.video_frames();
        pending_video_selection_ = app_.selecting_video_frames;
        ImGui::OpenPopup("##savevideomenu");
        want_save_video_menu_ = false;
    }
    Settings& settings = app_.settings;
    const std::string option = L("在影片左上角標示日期、影像 SNR、模型與語音 SNR"), go = L("儲存…");
    const float go_w = text_width(regular_, 12.5f, go) + S(32);
    const float inner = std::max(S(15) + S(8) + text_width(regular_, 12.5f, option), go_w), w = inner + S(28);
    ImGui::SetNextWindowPos(ImVec2(std::max(S(8), save_video_anchor_.right() - w), save_video_anchor_.bottom() + S(6)));
    ImGui::SetNextWindowSize(ImVec2(w, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(14), S(14)));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(11));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kMenu);
    ImGui::PushStyleColor(ImGuiCol_Border, kButtonRing);
    if (ImGui::BeginPopup("##savevideomenu")) {
        close_popup_on_escape();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        if (checkbox("##stampsnr", origin.x, origin.y, option, settings.stamp_video_snr)) settings.stamp_video_snr = !settings.stamp_video_snr;
        // 選項開啟時已保留這一批，存檔對話框等待期間仍可以收圖。
        const bool can_save = pending_video_frames_.size() >= (pending_video_selection_ ? 1U : 2U) && !app_.exporting_video && FileSource::ffmpeg_available();
        const Rect go_rect{origin.x + inner - go_w, origin.y + S(18) + S(12), go_w, S(30)};
        if (button("##savevideogo", go_rect, go, can_save)) {
            ImGui::CloseCurrentPopup();
            save_video();
        }
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(inner, S(18) + S(12) + S(30)));
        ImGui::EndPopup();
    } else {
        pending_video_frames_.clear();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

void UI::forget_muse_token() {
    volatile char* p = muse_token_.data();
    for (std::size_t i = 0; i < muse_token_.size(); ++i) p[i] = 0;
}

void UI::suspend_muse() {
    forget_muse_token();
    app_.muse.suspend();
    muse_close_ = true;
}

// 首次使用、重新檢視條款、配對及解除配對共用一個面板。內容可捲動，確認按鈕固定在下緣。
void UI::draw_muse() {
    auto& muse = app_.muse;
    const bool terms = !muse_remove_ && (!muse.accepted() || muse_terms_);
    const auto size = ImGui::GetIO().DisplaySize;
    const float w = std::min(S(554), size.x - S(30));
    const float height = muse_remove_ ? 195 : (terms || muse.paired()) ? 540 : muse.confirming() ? 280 : 375;
    const float h = std::min(S(height), size.y - S(32));
    ImGui::SetNextWindowPos({(size.x - w) / 2, (size.y - h) / 2});
    ImGui::SetNextWindowSize({w, h});
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kPanel);
    ImGui::PushStyleColor(ImGuiCol_Border, kButtonRing);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(12));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
    const bool open = ImGui::BeginPopupModal("##musedialog", nullptr,
                                           ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    if (!open) return;
    if (muse_close_) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    modal_open_ = true;
    const auto pos = ImGui::GetWindowPos();
    const float x = pos.x + S(20), inner = w - S(40), by = pos.y + h - S(47);
    auto* panel = ImGui::GetWindowDrawList();
    const auto title = muse_remove_ ? L("解除這台電腦與 Muse 的配對？") : terms ? L("Muse 條款與資料使用說明") : L("Muse 主動通知");
    text(panel, bold_, 16, x, pos.y + S(16), kText, title);
    panel->AddLine({x, by - S(12)}, {x + inner, by - S(12)}, kSeparator);
    ImGui::SetCursorScreenPos({x, pos.y + S(51)});
    const char* page = muse_remove_ ? "##remove" : terms ? "##terms" : muse.paired() ? "##paired" : muse.pairing() ? "##pairing" : "##setup";
    ImGui::BeginChild(page, {inner + S(16), h - S(116)});
    const auto origin = ImGui::GetCursorScreenPos();
    float y = origin.y;
    auto* dl = ImGui::GetWindowDrawList();
    const auto info = [&](const std::string& value, ImU32 color = kSecondary) {
        y += paragraph(dl, regular_, 13, x, y, inner, color, value) + S(10);
    };
    const auto heading = [&](const std::string& value) {
        y += paragraph(dl, bold_, 13, x, y, inner, kText, value) + S(3);
    };
    const auto row = [&](const char* id, const std::string& value, bool on) {
        const bool hit = checkbox(id, x, y, fitted(regular_, 12.5f, value, inner - S(24)), on);
        tooltip(value);
        y += S(28);
        return hit;
    };
    const auto action = [&](const char* id, const std::string& label, bool enabled = true) {
        const bool hit = button(id, {x, y, std::min(inner, text_width(regular_, 12.5f, label) + S(24)), S(30)}, label, enabled);
        y += S(40);
        return hit;
    };
    const auto pair_guide = [&] {
        info(L("請在可信任的環境中配對，並留在此頁。在手機的 Muse 開啟 Settings → Devices → Developer mode → Allow community devices，再選 Add Device。"));
#ifdef _WIN32
        info(L("Windows 會廣播系統藍牙名稱。若找不到裝置，請確認藍牙名稱以 MG- 開頭（例如 MG-RADIO）。NBeeTV 不會變更電腦名稱。"));
#endif
    };
    const float half = (inner - S(10)) / 2;
    if (muse_remove_) {
        info(L("通知會停止，這台電腦中的配對資料也會刪除。請另在手機的 Muse 中移除裝置。"));
    } else {
        if (muse.paired()) {
            const auto unpair = L("解除配對");
            const float bw = text_width(regular_, 12.5f, unpair) + S(24);
            text(dl, mono_, 13, x, y + S(6), kRx, fitted(mono_, 13, L("已配對") + "   " + muse.device(), inner - bw - S(12)));
            if (button("##museunpair", {x + inner - bw, y, bw, S(30)}, unpair)) muse_remove_ = true;
            y += S(43);
        }
        if (terms) {
            if (muse.failed()) info(muse.notice(), kTx);
            heading(L("個人使用與權杖"));
            info(L("NBeeTV 提供第三方整合，使用時須遵守 Muse 服務與 SDK 權杖條款。僅限個人非商業用途。請用自己的 Muse 帳號申請權杖，切勿分享。每枚權杖最多連結 50 台裝置。"));
            if (action("##museofficial", L("閱讀 Muse SDK 權杖條款"))) App::open_external_url("https://gadgets.muse.ai/sdk-terms");
            heading(L("配對與儲存"));
            info(L("經你確認後，NBeeTV 會透過藍牙將 SDK 權杖傳到手機。這台電腦會使用 Windows DPAPI 或 Linux Secret Service 保護權杖與裝置憑證。NBeeTV 會透過網路向 Muse 驗證及更新憑證。"));
#ifdef _WIN32
            info(L("配對期間，附近的裝置可能會看到這台電腦的藍牙名稱。"));
#endif
            heading(L("傳送到 Muse 的資料"));
            info(L("啟用通知後，即時收到新圖或手動傳送 TEST 時，NBeeTV 會直接通知 Muse 雲端，可能消耗額度。閒置時不輪詢。收圖通知預設包含張數、模式與訊雜比（SNR）。可另附呼號或圖片，圖片可能含個資。"));
            heading(L("停止通知"));
            info(L("你可以隨時停用通知，或解除配對以刪除本機的配對資料。這些操作無法撤回已送達 Muse 的資料。"));
        } else if (muse.paired()) {
            if (row("##museenabled", L("收到新圖時通知 Muse"), muse.enabled())) muse.enable(!muse.enabled());
            info(L("重啟後會沿用通知設定。傳送圖片或呼號到 Muse 雲端須每次另行勾選。圖片可能含個資。"));
            if (row("##museimages", L("附上收到的圖片"), muse.images())) muse.share(!muse.images(), muse.callsigns(), muse.signal());
            if (row("##musecalls", L("附上對方呼號"), muse.callsigns())) muse.share(muse.images(), !muse.callsigns(), muse.signal());
            if (row("##musesignal", L("附上模式與訊雜比（SNR）"), muse.signal())) muse.share(muse.images(), muse.callsigns(), !muse.signal());
            if (row("##musehq", L("HQ 模式等收到最終畫面再通知"), muse.wait_for_hq())) muse.set_wait_for_hq(!muse.wait_for_hq());
            heading(L("最短通知間隔"));
            constexpr std::array<int, 5> intervals{0, 10, 30, 60, 300};
            const auto current = std::find(intervals.begin(), intervals.end(), muse.interval()) - intervals.begin();
            const int index = segmented("##museinterval", {x, y, inner, S(31)},
                                        {L("不限"), LF("%d 秒", {10}), LF("%d 秒", {30}), LF("%d 分鐘", {1}), LF("%d 分鐘", {5})},
                                        static_cast<int>(current));
            if (index != current) muse.set_interval(intervals[index]);
            y += S(40);
            if (muse.interval()) info(L("第一張立即通知。間隔內合併回報張數，若允許附圖，只附最新一張。"));
            else info(L("每張圖都會通知，連續收圖可能很快用完 Muse 額度。"), kTx);
            if (muse.enabled()) {
                if (action("##musetest", L("傳送 TEST 到 Muse"), !muse.busy())) muse.send_test();
                info(L("會傳送實際通知，不會從電台發射。"));
            }
        } else if (muse.pairing()) {
            heading(L("正在配對") + "   " + muse.device());
            if (muse.confirming()) {
                info(L("確認你的手機正在配對，才允許透過藍牙傳送 SDK 權杖。"), kTx);
                info(L("請在 60 秒內確認。若不是你發起的配對，請拒絕。"));
                if (button("##musereject", {x, y, half, S(31)}, L("拒絕"))) muse.cancel_pairing();
                if (button("##museapprove", {x + half + S(10), y, half, S(31)}, L("允許傳送權杖"))) muse.approve();
                y += S(40);
            } else {
                pair_guide();
#ifdef _WIN32
                info(L("在手機的裝置搜尋頁等至少 5 秒，再選取這台電腦的藍牙名稱。若詢問 Wi-Fi，請選 Use current connection。"));
#else
                info(L("在手機上開啟裝置搜尋頁後，請至少等 5 秒，再選取上方裝置並確認配對。若詢問 Wi-Fi，請選 Use current connection。"));
#endif
            }
        } else {
            info(L("請用自己的 Muse 帳號申請 SDK 權杖。配對後仍須手動啟用通知。"));
            if (button("##musegettoken", {x, y, half, S(30)}, L("取得權杖"))) App::open_external_url("https://gadgets.muse.ai/settings/sdk-tokens");
            if (button("##musesdkterms", {x + half + S(10), y, half, S(30)}, L("SDK 條款"))) App::open_external_url("https://gadgets.muse.ai/sdk-terms");
            y += S(43);
            heading(L("個人 SDK 權杖"));
            const auto pair = L("透過藍牙配對");
            const float bw = text_width(regular_, 12.5f, pair) + S(24);
            const Rect field{x, y, inner - bw - S(10), S(32)};
            note_hit("##musetoken", field);
            ImGui::SetCursorScreenPos({x, y});
            ImGui::SetNextItemWidth(field.w);
            ImGui::PushFont(mono_, S(13));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(9), S(9)});
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(6));
            ImGui::PushStyleColor(ImGuiCol_FrameBg, kWell);
            ImGui::InputText("##musetoken", muse_token_.data(), muse_token_.size(),
                             ImGuiInputTextFlags_Password | ImGuiInputTextFlags_NoUndoRedo);
            ImGui::PopStyleColor();
            ImGui::PopStyleVar(2);
            ImGui::PopFont();
            if (button("##musepair", {x + inner - bw, y, bw, S(32)}, pair, muse_token_[0] && !muse.busy())) {
                muse.pair(muse_token_.data());
                forget_muse_token();
            }
            y += S(46);
            pair_guide();
        }
        if (!terms && !muse.notice().empty()) info(muse.notice(), muse.failed() ? kTx : kRx);
    }
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy({inner, y - origin.y});
    ImGui::EndChild();

    const bool confirm = muse_remove_ || !muse.accepted();
    const auto close = muse.pairing() ? L("取消配對") : confirm ? L("取消") : L("關閉");
    const bool dismiss = button("##museclose", {x, by, half, S(31)}, close) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    const Rect right{x + half + S(10), by, half, S(31)};
    if (dismiss) {
        if (muse_remove_) muse_remove_ = false;
        else if (muse_terms_) muse_terms_ = false;
        else {
            forget_muse_token();
            muse.cancel_pairing();
            ImGui::CloseCurrentPopup();
        }
    } else if (muse_remove_) {
        if (button("##museconfirmremove", right, L("解除配對"), true, nullptr, {}, true)) {
            muse.unpair();
            muse_remove_ = muse_terms_ = false;
        }
    } else if (!muse.inspected() && muse.failed()) {
        if (button("##museretry", right, L("重試"))) muse.inspect();
    } else if (!muse.accepted()) {
        if (button("##museaccept", right, L("同意條款並繼續"), muse.inspected() && !muse.busy())) muse.accept();
    } else if (!terms && !muse.pairing()) {
        if (button("##musereview", right, L("查看條款與資料使用說明"))) {
            forget_muse_token();
            muse_terms_ = true;
        }
    }
    ImGui::EndPopup();
}

// 這個連接器不開放一般 HTTP 服務。保留本機埠後，由使用者自行設定及管理 HTTPS 轉送。
float UI::draw_claude_connector(float left, float top, float width) {
    auto* dl = ImGui::GetWindowDrawList();
    const float x = left + S(14), room = width - S(28), half = (room - S(10)) / 2;
    const int port = app_.mcp_claude_port();
    const auto url = app_.mcp_claude_url();
    const bool published = !url.empty();
    const std::string privacy = L("Claude 經由公開 HTTPS 代理唯讀查詢收圖。沒有自動通知或定時輪詢。");
    const std::string cache_hint = L("Claude 和 Duet 最多可讀取最近 1,024 張收圖。僅在連接器開啟時延長保留時間，縮短範圍立即生效。圖片與呼號沿用 MCP 權限。");
    const std::string guide = !port ? "" : published
        ? L("在 Claude 新增自訂連接器，貼上網址並命名為 NBeeTV。只在相同網域的 NBeeTV 授權頁輸入一次性碼，請勿貼到對話中。")
        : L("將專用 HTTPS 網域的所有路徑轉送至下方位址，保留 Host。也可在終端機執行 cloudflared 指令建立臨時公開網址。");
    const std::string reminder = L("結束前請先停止外部轉送。取消勾選會撤銷授權。");
    std::string duration_hint = L("適用於新授權。若要立即變更，請撤銷現有授權，再從 Claude 重新連接。");
    if (const auto remaining = app_.mcp_claude_remaining_seconds(); remaining > 0) {
        const double expires = schedule::now() + static_cast<double>(remaining);
        duration_hint = LF("目前授權到期時間為 %@。", {schedule::date_text(expires) + " " + schedule::clock_text(expires)}) +
                        " " + duration_hint;
    }
    const bool error = !claude_error_.empty();
    const std::string notice = error ? claude_error_ : uptime_seconds() < claude_feedback_until_ ? claude_feedback_ : "";
    const float url_height = published ? mono_->CalcTextSizeA(S(12), FLT_MAX, room, url.c_str()).y : 0;
    const auto height_of = [&](const std::string& value) { return paragraph_height(regular_, 12, value, room); };
    float height = S(146) + height_of(privacy) + height_of(cache_hint) + height_of(duration_hint);
    if (port) height += S(100) + height_of(guide) + url_height + height_of(reminder);
    if (!notice.empty()) height += S(6) + height_of(notice);
    dl->AddRectFilled({left, top}, {left + width, top + height}, kPanel, S(10));
    const float right_x = x + room - S(78);
    const auto port_label = L("連接埠");
    text(dl, regular_, 12, right_x - S(8) - text_width(regular_, 12, port_label), top + S(18), kSecondary, port_label);
    ImGui::BeginDisabled(port != 0);
    if (input_text("##claudeport", {right_x, top + S(10), S(78), S(30)}, claude_port_, "8767", true, false, std::string::npos))
        claude_error_.clear();
    ImGui::EndDisabled();
    if (checkbox("##claude", x, top + S(16), L("Claude 網頁連接器（本次執行）"), port != 0)) {
        claude_error_.clear();
        claude_feedback_until_ = 0;
        claude_origin_.clear();
        if (port) {
            app_.stop_mcp_claude();
        } else if (const auto requested = mcp_port_number(claude_port_)) {
            if (app_.start_mcp_claude(requested)) claude_port_ = std::to_string(requested);
            else claude_error_ = L("無法保留 Claude 連接埠，請改用其他連接埠。");
        } else {
            claude_error_ = L("請輸入 1024 到 65535 的連接埠。");
        }
        return height;
    }
    float y = top + S(46);
    const auto note = [&](const std::string& value, ImU32 color = kSecondary) {
        y += paragraph(dl, regular_, 12, x, y, room, color, value);
    };
    note(privacy);
    y += S(8);
    const auto cache_label = L("Claude 收圖範圍");
    const auto duration_label = L("授權期限");
    const float offset = std::max(text_width(regular_, 12, cache_label), text_width(regular_, 12, duration_label)) + S(14);
    text(dl, regular_, 12, x, y + S(8), kSecondary, cache_label);
    const auto& intervals = Settings::claude_cache_options;
    std::vector<std::string> times;
    int current = 0;
    for (int minutes : intervals) {
        if (minutes == app_.settings.claude_cache_minutes) current = static_cast<int>(times.size());
        times.push_back(minutes < 60 ? LF("%d 分鐘", {minutes}) : LF("%d 小時", {minutes / 60}));
    }
    const int range = segmented("##claudecache", {x + offset, y, room - offset, S(30)}, times, current);
    if (range != current && app_.set_mcp_claude_cache_minutes(intervals[static_cast<std::size_t>(range)])) app_.settings.save();
    y += S(36);
    note(cache_hint);
    y += S(8);
    text(dl, regular_, 12, x, y + S(8), kSecondary, duration_label);
    const auto& options = Settings::claude_day_options;
    std::vector<std::string> labels;
    int selected = 0;
    for (int days : options) {
        if (days == app_.settings.claude_days) selected = static_cast<int>(labels.size());
        labels.push_back(LF("%d 天", {days}));
    }
    const int choice = segmented("##claudedays", {x + offset, y, room - offset, S(30)}, labels, selected);
    if (choice != selected && app_.set_mcp_claude_days(options[static_cast<std::size_t>(choice)])) app_.settings.save();
    y += S(36);
    note(duration_hint);
    if (port) {
        y += S(8);
        dl->AddLine({x, y}, {x + room, y}, kSeparator);
        y += S(8);
        note(guide);
        y += S(4);
        const auto copied = [&](const std::string& value, const std::string& message) {
            claude_error_.clear();
            if (SDL_SetClipboardText(value.c_str())) {
                claude_feedback_ = message;
                claude_feedback_until_ = uptime_seconds() + 4;
            } else claude_error_ = L("無法複製到剪貼簿。");
        };
        if (!published) {
            const std::string local = "http://127.0.0.1:" + std::to_string(port);
            text(dl, mono_, 12, x, y + S(8), kRx, local);
            if (button("##claudetunnel", {x + half + S(10), y, half, S(30)}, L("複製 cloudflared 指令")))
                copied("cloudflared tunnel --no-autoupdate --no-chunked-encoding --url " + local, L("已複製指令，執行後請貼上產生的 HTTPS 網址。"));
            y += S(40);
            const auto label = L("開啟 Claude 授權");
            const float bw = text_width(regular_, 12.5f, label) + S(24);
            if (input_text("##claudeorigin", {x, y, room - bw - S(10), S(30)}, claude_origin_, "https://mcp.example.com",
                           true, false, std::string::npos)) {
                claude_error_.clear();
                claude_feedback_until_ = 0;
            }
            if (button("##claudepublish", {x + room - bw, y, bw, S(30)}, label, !claude_origin_.empty())) {
                claude_feedback_until_ = 0;
                claude_error_.clear();
                if (!app_.publish_mcp_claude(claude_origin_))
                    claude_error_ = L("請輸入公開 HTTPS 網址，只保留網域或 /mcp，不要附加帳密、權杖或參數。");
                else claude_origin_.clear();
            }
            y += S(40);
        } else {
            // 顯示完整目的網域，方便在輸入一次性碼前比對。剪貼簿只能取得公開網址。
            dl->AddText(mono_, S(12), {x, y + S(3)}, kRx, url.c_str(), nullptr, room);
            y += url_height + S(10);
            const auto code = app_.mcp_claude_code();
            const bool connected = app_.mcp_claude_connected();
            if (connected) text(dl, bold_, 13, x, y, kRx, L("Claude 已取得授權"));
            else if (code.empty()) text(dl, regular_, 12, x, y, kTx, L("授權碼已使用或失效。若連線失敗，請產生新碼。"));
            else {
                text(dl, regular_, 12, x, y, kSecondary, L("一次性授權碼（10 分鐘內有效）"));
                text(dl, mono_bold_, 16, x + room - text_width(mono_bold_, 16, code), y - S(2), kText, code);
            }
            y += S(30);
            if (button("##claudeurl", {x, y, half, S(30)}, L("複製 Claude 網址")))
                copied(url, L("已複製 Claude 連接器網址。"));
            if (button("##clauderenew", {x + half + S(10), y, half, S(30)}, L("撤銷並產生新碼"))) {
                claude_feedback_until_ = 0;
                claude_error_.clear();
                if (!app_.renew_mcp_claude()) claude_error_ = L("無法產生新碼，Claude 連接器已關閉。");
            }
            y += S(40);
        }
        note(reminder);
    }
    if (!notice.empty()) {
        y += S(6);
        note(notice, error ? kTx : kRx);
    }
    return height;
}

std::string UI::ai_setup_prompt(int topic, int claude_port, int http_port, int days) {
    std::string prompt;
    for (int i = 0; const auto* line = nbtv_ai_guide_line(topic, i); ++i) {
        if (i) prompt += '\n';
        prompt += L(line);
    }
    const auto fill = [&](std::string_view key, const std::string& value) {
        std::size_t pos = 0;
        while ((pos = prompt.find(key, pos)) != std::string::npos) {
            prompt.replace(pos, key.size(), value);
            pos += value.size();
        }
    };
#ifdef _WIN32
    fill("{OS}", "Windows");
#elif defined(__APPLE__)
    fill("{OS}", "macOS");
#else
    fill("{OS}", "Linux");
#endif
    fill("{CLAUDE_PORT}", std::to_string(claude_port > 0 ? claude_port : 8767));
    fill("{HTTP_PORT}", std::to_string(http_port > 0 ? http_port : 8765));
    fill("{DAYS}", std::to_string(days));
    return prompt;
}

void UI::draw_settings() {
    ImGuiIO& io = ImGui::GetIO();
    Settings& settings = app_.settings;
    app_.reporter_editing = setup_wizard_.active();
    app_.reporter_settings_open = show_settings;
    // 設定是一個蓋在主視窗上面的對話框：開著的時候底下的東西按不到、顏色壓暗；按到外面或按 Esc 就關掉
    if (show_settings && !ImGui::IsPopupOpen("##settingsdialog")) ImGui::OpenPopup("##settingsdialog");
    if (!show_settings && !ImGui::IsPopupOpen("##settingsdialog")) return;
    // 語音裝置和電台裝置排在同一區；視窗不夠高就捲動
    const float w = std::min(S(580), io.DisplaySize.x - S(40)), h = std::min(S(866) + (voice::available() ? S(156) : 0), io.DisplaySize.y - S(24));
    const ImVec2 corner((io.DisplaySize.x - w) / 2, (io.DisplaySize.y - h) / 2);
    ImGui::SetNextWindowPos(corner);
    ImGui::SetNextWindowSize(ImVec2(w, h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(12));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, S(9));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kBackground);
    ImGui::PushStyleColor(ImGuiCol_Border, kButtonRing);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, kButtonRing);
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, rgb(0x000000, 130));
    const bool open = ImGui::BeginPopupModal("##settingsdialog", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(4);
    if (!open) return;
    // 焦點在這個對話框上（沒有開著它裡面的選單）時：按到外面、或沒有在打字時按 Esc，就關掉
    if (ImGui::IsWindowFocused()) {
        const ImVec2 m = io.MousePos;
        const bool outside = m.x < corner.x || m.x > corner.x + w || m.y < corner.y || m.y > corner.y + h;
        if ((outside && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) ||
            (!recording_hotkey_ && ImGui::IsKeyPressed(ImGuiKey_Escape) && !ImGui::IsAnyItemActive()))
            show_settings = false;
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float left = origin.x + S(24), inner = w - S(48);
    float y = origin.y;

    // 標題列
    dl->AddRectFilled(ImVec2(origin.x, y), ImVec2(origin.x + w, y + S(44)), kBar, S(12), ImDrawFlags_RoundTop);
    dl->AddLine(ImVec2(origin.x, y + S(44)), ImVec2(origin.x + w, y + S(44)), kBarBorder);
    const std::string title = L("設定");
    text(dl, bold_, 13.5f, origin.x + (w - text_width(bold_, 13.5f, title)) / 2, y + S(13), kText, title);
    if (show_update_check) {
        const std::string check = L("檢查更新…");
        const float button_width = std::min(w * 0.40f, text_width(bold_, 13, check) + S(22));
        if (button("##checkupdates", {origin.x + S(10), y + S(7), button_width, S(30)}, check)) {
            want_update_check = true;
            show_settings = false;
        }
    }
    const Rect close{origin.x + w - S(40), y + S(8), S(28), S(28)};
    const std::string wizard_label = L("設定精靈");
    const float wizard_w = text_width(regular_, 12.5f, wizard_label) + S(22);
    const bool radio_idle = app_.tx_phase == App::TxPhase::idle && !app_.ptt_testing && !app_.cat_busy && !app_.schedule_armed && !app_.scheduled_run && !app_.ptt_warning;
    if (button("##setupwizard", Rect{close.x - S(8) - wizard_w, y + S(7), wizard_w, S(30)}, wizard_label, radio_idle)) {
        show_settings = false;
        open_setup_wizard();
    }
    note_hit("##closesettings", close);
    ImGui::SetCursorScreenPos(ImVec2(close.x, close.y));
    if (ImGui::InvisibleButton("##closesettings", ImVec2(close.w, close.h))) show_settings = false;
    const ImU32 cross = ImGui::IsItemHovered() ? kText : kSecondary;
    dl->AddLine(ImVec2(close.x + S(9), close.y + S(9)), ImVec2(close.right() - S(9), close.bottom() - S(9)), cross, S(1.6f));
    dl->AddLine(ImVec2(close.right() - S(9), close.y + S(9)), ImVec2(close.x + S(9), close.bottom() - S(9)), cross, S(1.6f));
    y += S(44) + S(18);

    const float row_h = S(54), field_y = (row_h - S(32)) / 2;
    const auto section = [&](const std::string& name) {
        text(dl, bold_, 12, left, y, kSecondary, name);
        y += S(24);
    };
    /// 一塊圓角的面板，裡面有 rows 列；回傳第一列的位置
    const auto card = [&](float height) {
        dl->AddRectFilled(ImVec2(left, y), ImVec2(left + inner, y + height), kPanel, S(10));
        return y;
    };
    const float field_w = std::min(S(230), inner * 0.45f), field_x = left + inner - S(14) - field_w;
    const auto labels = [&](float row_y, const std::string& name, const std::string& note, std::optional<float> control_x = std::nullopt) {
        const float label_x = left + S(14), label_w = control_x.value_or(field_x) - label_x - S(10);
        text(dl, bold_, 13, label_x, row_y + S(9), kText, fitted(bold_, 13, name, label_w));
        text(dl, regular_, 11.5f, label_x, row_y + S(29), kTertiary, fitted(regular_, 11.5f, note, label_w));
    };
    const auto divider = [&](float row_y) { dl->AddLine(ImVec2(left + S(14), row_y), ImVec2(left + inner, row_y), kSeparator); };
    /// 跳出來的選單（裝置、序列埠、速率）
    const auto menu = [&](const char* id, const Rect& anchor, const std::function<void()>& items, bool above = false) {
        ImGui::SetNextWindowPos(ImVec2(anchor.x, above ? anchor.y - S(4) : anchor.bottom() + S(4)), 0, ImVec2(0, above ? 1 : 0));
        ImGui::SetNextWindowSizeConstraints(ImVec2(anchor.w, 0), ImVec2(std::max(anchor.w, S(420)), S(360)));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(6), S(6)));
        ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(8));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(S(6), S(5)));
        ImGui::PushStyleColor(ImGuiCol_PopupBg, kMenu);
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, kMenuSelected);
        ImGui::PushStyleColor(ImGuiCol_Header, kMenuSelected);
        ImGui::PushStyleColor(ImGuiCol_Text, kText);
        if (ImGui::BeginPopup(id)) {
            close_popup_on_escape();
            ImGui::PushFont(regular_, 12.5f * scale_);
            items();
            ImGui::PopFont();
            ImGui::EndPopup();
        }
        ImGui::PopStyleColor(4);
        ImGui::PopStyleVar(3);
    };

    // ---- 電台
    section(L("電台"));
    {
        const bool reporter = voice::available();
        const bool expanded = reporter && (settings.reporter_enabled || settings.hamdv_enabled);
        const std::string notice = L("開啟語音時，在 qso.freedv.org 公開呼號、網格、頻率、收發狀態、收訊報告與自訂訊息。");
        const auto map_title = L("開啟 HamDV 地圖");
        const std::string map_notice = L("使用 RADE V1／V2、NORA V1／V2 或 Mondrian 純語音時，hamdv.rfcake.com 會公開本台呼號、網格、頻率、模式、收發狀態、訊雜比及解出的對方呼號，供回放約 24 小時。連線時也會傳送作業系統與 NBeeTV 版本。不傳語音或圖片。") +
            " " + L("兩項通報可分別啟用，共用本台呼號、網格與頻率。");
        const float notice_w = inner - S(28);
        const float notice_h = regular_->CalcTextSizeA(S(12), FLT_MAX, notice_w, notice.c_str()).y;
        const float reporter_h = reporter ? S(47) + notice_h : 0;
        const float map_h = reporter ? S(51) + paragraph_height(regular_, 12, map_notice, notice_w) : 0;
        const float status_h = settings.reporter_enabled && settings.hamdv_enabled ? S(57) : S(35);
        const float height = row_h + reporter_h + map_h + (expanded ? 2 * row_h + status_h : 0);
        const float top = card(height);
        labels(top, L("我的呼號"), L("寫進每張畫面的標頭，最多 9 個字元"));
        std::string call = settings.callsign;
        if (input_text("##callsign", Rect{field_x, top + field_y, field_w, S(32)}, call, "", true, true, NBTV_CALLSIGN_MAX)) settings.callsign = normalize_callsign(call);
        app_.reporter_editing |= ImGui::IsItemActive();
        if (reporter) {
            const float ry = top + row_h;
            divider(ry);
            if (checkbox("##reporter", left + S(14), ry + S(10), L("啟用 FreeDV Reporter"), settings.reporter_enabled))
                settings.reporter_enabled = !settings.reporter_enabled;
            dl->AddText(regular_, S(12), ImVec2(left + S(14), ry + S(36)), kSecondary, notice.c_str(), nullptr, notice_w);
            const float hy = ry + reporter_h;
            divider(hy);
            if (checkbox("##hamdv", left + S(14), hy + S(10), L("啟用 HamDV 地圖通報"), settings.hamdv_enabled))
                settings.hamdv_enabled = !settings.hamdv_enabled;
            const float link_w = text_width(regular_, 13, map_title) + S(24);
            if (button("##hamdvmap", {left + inner - S(14) - link_w, hy + S(6), link_w, S(28)}, map_title))
                App::open_external_url("https://hamdv.rfcake.com/");
            paragraph(dl, regular_, 12, left + S(14), hy + S(40), notice_w, kSecondary, map_notice);
            if (expanded) {
                const float grid_y = hy + map_h, freq_y = grid_y + row_h;
                divider(grid_y);
                labels(grid_y, L("網格（4 或 6 碼）"), "Maidenhead");
                input_text("##reportergrid", Rect{field_x, grid_y + field_y, field_w, S(32)}, settings.reporter_grid, "PL05", true, true, 6);
                app_.reporter_editing |= ImGui::IsItemActive();
                divider(freq_y);
                std::string frequency = app_.reporter_frequency();
                labels(freq_y, L("通報頻率（kHz）"), app_.reporter_uses_cat() ? "CAT · " + frequency + " kHz" :
                       settings.hamdv_enabled ? (settings.reporter_enabled ? "FreeDV · HamDV" : "hamdv.rfcake.com") : "qso.freedv.org");
                if (input_text("##reporterfrequency", Rect{field_x, freq_y + field_y, field_w, S(32)}, frequency, "7140", true, false, 16))
                    app_.set_reporter_frequency(std::move(frequency));
                app_.reporter_editing |= ImGui::IsItemActive();
                float status_y = freq_y + row_h + S(6);
                const auto show_status = [&](bool hamdv, int status) {
                    std::string message;
                    switch (status) {
                    case NBTV_REPORTER_CALLSIGN: message = L("請設定有效的電台呼號"); break;
                    case NBTV_REPORTER_GRID: message = L("請輸入有效的網格"); break;
                    case NBTV_REPORTER_FREQUENCY: message = L("請輸入通報頻率"); break;
                    case NBTV_REPORTER_CONNECTING: message = hamdv ? L("正在連線到 HamDV…") : L("正在連線到 FreeDV Reporter…"); break;
                    case NBTV_REPORTER_ONLINE:
                        if (hamdv) {
                            const auto mode = app_.hamdv_mode();
                            message = mode ? LF("HamDV 已連線 · %@", {nbtv_reporter_mode_label(*mode)}) : L("等待使用純語音模式");
                        } else message = LF("已連線，TX Mode 為 %@", {app_.reporter_mode_label()});
                        break;
                    case NBTV_REPORTER_RETRY: message = L("連線失敗，稍後重試"); break;
                    case NBTV_REPORTER_REFUSED: message = L("伺服器拒絕通報，請檢查呼號與網格"); break;
                    default: message = hamdv ? L("等待使用純語音模式") :
                        app_.reporter_mode() ? L("等待語音啟用") : L("此模式不支援 FreeDV Reporter"); break;
                    }
                    if (settings.hamdv_enabled && settings.reporter_enabled && status != NBTV_REPORTER_CONNECTING &&
                        !(hamdv && status == NBTV_REPORTER_ONLINE))
                        message = (hamdv ? "HamDV · " : "FreeDV · ") + message;
                    const auto color = status == NBTV_REPORTER_ONLINE ? kRx :
                        status == NBTV_REPORTER_OFF || status == NBTV_REPORTER_CONNECTING ? kSecondary : kTx;
                    text(dl, regular_, 12, left + S(14), status_y, color, fitted(regular_, 12, message, notice_w));
                    status_y += S(22);
                };
                if (settings.reporter_enabled) show_status(false, app_.reporter_status());
                if (settings.hamdv_enabled) show_status(true, app_.hamdv_status());
            }
        }
        y += height + S(16);
    }

    // ---- 音訊
    /// 選音訊裝置的一列：名稱與說明、右邊一個跳出選單的鈕。changed：選了之後要做的事
    const auto device_row = [&](float row_y, const char* id, const std::string& name, const std::string& note, std::string& chosen, const std::vector<AudioDevice>& devices,
                                const std::function<void()>& changed) {
        labels(row_y, name, note);
        const Rect anchor{field_x, row_y + field_y, field_w, S(32)};
        const std::string popup = std::string(id) + "menu";
        if (popup_button(id, anchor, chosen.empty() ? L("系統預設") : chosen)) ImGui::OpenPopup(popup.c_str());
        menu(popup.c_str(), anchor, [&] {
            if (ImGui::Selectable(L("系統預設").c_str(), chosen.empty())) {
                chosen.clear();
                changed();
            }
            for (const AudioDevice& device : devices) {
                if (ImGui::Selectable(device.name.c_str(), device.name == chosen)) {
                    chosen = device.name;
                    changed();
                }
            }
        });
    };
    section(L("音訊"));
    {
        const bool has_voice = voice::available();
        const float rows = has_voice ? 4 : 2;
        const float hint_width = inner - S(28);
        const bool warning = has_voice && app_.speaker_warning && app_.tx_phase == App::TxPhase::idle && !app_.decoding_recording();
        const std::string hint = warning ? *app_.speaker_warning : L("每一項可分別選擇裝置，或選「系統預設」使用電腦的設定。");
        const float hint_height = regular_->CalcTextSizeA(S(12), FLT_MAX, hint_width, hint.c_str()).y + S(16);
        const std::string pause_note = L("此設定只適用於短波分頻 RADE V2。NORA V2 暫停影像時維持原分頻。");
        const float pause_height = has_voice ? S(47) + regular_->CalcTextSizeA(S(12), FLT_MAX, hint_width, pause_note.c_str()).y : 0;
        const float height = rows * row_h + hint_height + pause_height;
        const float top = card(height);
        const std::function<void()> changed = [this] { app_.devices_changed(); };
        device_row(top, "##input", L("輸入裝置"), L("從電台收進來的聲音"), settings.input_device, app_.input_devices, changed);
        divider(top + row_h);
        device_row(top + row_h, "##output", L("輸出裝置"), L("送去電台發射的聲音"), settings.output_device, app_.output_devices, changed);
        if (has_voice) {
            divider(top + 2 * row_h);
            device_row(top + 2 * row_h, "##microphone", L("麥克風"), L("用來傳送你說的話"), settings.microphone, app_.input_devices, changed);
            divider(top + 3 * row_h);
            device_row(top + 3 * row_h, "##speaker", L("喇叭"), L("用來聆聽收到的語音"), settings.speaker, app_.output_devices, changed);
        }
        divider(top + rows * row_h);
        dl->AddText(regular_, S(12), ImVec2(left + S(14), top + rows * row_h + S(8)), warning ? kTx : kSecondary, hint.c_str(), nullptr, hint_width);
        if (has_voice) {
            const float py = top + rows * row_h + hint_height;
            divider(py);
            ImGui::BeginDisabled(app_.tx_phase != App::TxPhase::idle);
            const auto option = fitted(regular_, 12.5f, L("暫停影像時切換標準 RADE V2"), hint_width - S(23));
            if (checkbox("##standardv2onpause", left + S(14), py + S(10), option, settings.standard_v2_on_pause))
                settings.standard_v2_on_pause = !settings.standard_v2_on_pause;
            ImGui::EndDisabled();
            dl->AddText(regular_, S(12), ImVec2(left + S(14), py + S(36)), kSecondary, pause_note.c_str(), nullptr, hint_width);
        }
        y += height + S(16);
    }

    // ---- PTT 控制
    section(L("PTT 控制"));
    {
        const float radio_h = S(31);
        const bool cat = settings.uses_cat();
        const std::string pulse_hint = !app_.ptt_testing && (app_.tx_phase != App::TxPhase::idle || app_.schedule_armed)
            ? L("請先停止發射並關閉定時發射") : app_.ptt_test_status.value_or(L("按下 PTT 半秒後自動放開"));
        const float hint_w = field_x - left - S(24);
        const float pulse_h = std::max(row_h, regular_->CalcTextSizeA(S(12), FLT_MAX, hint_w, pulse_hint.c_str()).y + S(20));
        const float top = card(S(12) + radio_h * 4 + S(8) + row_h * 4 + (cat ? pulse_h : 0));
        float ry = top + S(12);
        ImGui::BeginDisabled(app_.ptt_testing || app_.cat_busy);
        const std::pair<PTTMode, std::string> choices[] = {{PTTMode::none, L("不控制，使用電台的 VOX")}, {PTTMode::serial, L("序列埠的 RTS 或 DTR")},
                                                           {PTTMode::cat, L("電台的 CAT 指令（經序列埠，由 Hamlib 翻譯）")}, {PTTMode::rigctld, L("Hamlib rigctld（TCP）")}};
        for (const auto& [mode, label] : choices) {
            note_hit("##pttmode/" + std::string(to_string(mode)), Rect{left + S(14), ry, inner - S(28), radio_h});
            ImGui::SetCursorScreenPos(ImVec2(left + S(14), ry));
            ImGui::PushID(static_cast<int>(mode));
            if (ImGui::InvisibleButton("##pttmode", ImVec2(inner - S(28), radio_h))) settings.ptt_mode = mode;
            ImGui::PopID();
            const float cx = left + S(14) + S(8), cy = ry + radio_h / 2;
            if (settings.ptt_mode == mode) {
                dl->AddCircleFilled(ImVec2(cx, cy), S(7.5f), kRx);
                dl->AddCircleFilled(ImVec2(cx, cy), S(3), rgb(0x0C1A1C));
            } else {
                dl->AddCircleFilled(ImVec2(cx, cy), S(7.5f), kWell);
                dl->AddCircle(ImVec2(cx, cy), S(7.5f), kButtonRing, 0, S(1.2f));
            }
            text(dl, regular_, 13, cx + S(18), cy - S(8.5f), kText, label);
            ry += radio_h;
        }
        ry += S(8);

        // 序列埠
        divider(ry);
        labels(ry, L("序列埠"), L("RTS／DTR、CAT 共用"));
        {
            const float line_w = S(112);
            const Rect anchor{field_x - line_w - S(8) + S(50), ry + field_y, field_w - S(50), S(32)};
            const bool have_ports = !app_.serial_ports.empty() || !settings.serial_port.empty();
            const std::string label = settings.serial_port.empty() ? (app_.serial_ports.empty() ? L("（沒有序列埠）") : L("尚未選擇")) : settings.serial_port;
            if (popup_button("##serial", anchor, label, have_ports)) ImGui::OpenPopup("##serialmenu");
            menu("##serialmenu", anchor, [&] {
                for (const std::string& port : app_.serial_ports) {
                    if (ImGui::Selectable(port.c_str(), port == settings.serial_port)) settings.serial_port = port;
                }
            });
            const int line = segmented("##line", Rect{left + inner - S(14) - line_w, ry + field_y, line_w, S(32)}, {"RTS", "DTR"}, settings.serial_line == SerialLine::rts ? 0 : 1);
            settings.serial_line = line == 0 ? SerialLine::rts : SerialLine::dtr;
        }
        ry += row_h;

        // 電台型號（Hamlib 的清單；每隔幾秒才重新找一次有沒有裝）
        divider(ry);
        labels(ry, L("電台型號"), L("用 CAT 指令時要選"));
        {
            if (!hamlib_checked_ || (!hamlib_installed_ && uptime_seconds() - hamlib_checked_at_ > 5)) {
                hamlib_checked_ = true;
                hamlib_checked_at_ = uptime_seconds();
                hamlib_installed_ = hamlib::installed();
                if (hamlib_installed_) rig_models_ = hamlib::models_by_manufacturer();
            }
            const Rect anchor{field_x, ry + field_y, field_w, S(32)};
            const std::string label = !hamlib_installed_ && settings.rig_model <= 0 ? L("（這台電腦沒有裝 Hamlib）") : settings.rig_model > 0 ? settings.rig_model_title() : L("尚未選擇");
            if (popup_button("##rig", anchor, label, hamlib_installed_ && !rig_models_.empty())) ImGui::OpenPopup("##rigmenu");
            if (!hamlib_installed_) tooltip(L("找不到 Hamlib，請先安裝"));
            menu("##rigmenu", anchor, [&] {
                for (const auto& [manufacturer, models] : rig_models_) {
                    if (ImGui::BeginMenu(manufacturer.empty() ? L("其他").c_str() : manufacturer.c_str())) {
                        for (const hamlib::Model& model : models) {
                            if (ImGui::MenuItem(model.name.c_str(), nullptr, model.id == settings.rig_model)) {
                                settings.rig_model = model.id;
                                settings.rig_model_name = model.title();
                            }
                        }
                        ImGui::EndMenu();
                    }
                }
            });
        }
        ry += row_h;

        // 序列速率
        divider(ry);
        labels(ry, L("序列速率"), L("要和電台裡設定的 CAT 速率相同"));
        {
            const Rect anchor{field_x, ry + field_y, field_w, S(32)};
            const std::string label = settings.serial_baud > 0 ? std::to_string(settings.serial_baud) + " bps" : L("依型號的預設");
            if (popup_button("##baud", anchor, label)) ImGui::OpenPopup("##baudmenu");
            menu("##baudmenu", anchor, [&] {
                if (ImGui::Selectable(L("依型號的預設").c_str(), settings.serial_baud == 0)) settings.serial_baud = 0;
                for (const int rate : hamlib::baud_rates()) {
                    if (ImGui::Selectable((std::to_string(rate) + " bps").c_str(), rate == settings.serial_baud)) settings.serial_baud = rate;
                }
            });
        }
        ry += row_h;

        // rigctld 位址
        divider(ry);
        labels(ry, L("rigctld 位址"), L("TCP 連線，本機或遠端都可以"));
        {
            const float port_w = S(74);
            input_text("##righost", Rect{field_x, ry + field_y, field_w - port_w - S(18), S(32)}, settings.rig_host, "127.0.0.1", true, false, 120);
            app_.reporter_editing |= ImGui::IsItemActive() && settings.ptt_mode == PTTMode::rigctld;
            text(dl, mono_, 13, left + inner - S(14) - port_w - S(12), ry + field_y + S(7), kSecondary, ":");
            input_text("##rigport", Rect{left + inner - S(14) - port_w, ry + field_y, port_w, S(32)}, settings.rig_port, "4532", true, false, 5);
            app_.reporter_editing |= ImGui::IsItemActive() && settings.ptt_mode == PTTMode::rigctld;
        }
        ry += row_h;
        ImGui::EndDisabled();
        if (cat) {
            divider(ry);
            dl->AddText(regular_, S(12), ImVec2(left + S(14), ry + S(10)), kSecondary, pulse_hint.c_str(), nullptr, hint_w);
            if (button("##testcatptt", Rect{field_x, ry + field_y, field_w, S(32)}, L("測試 CAT PTT"), app_.can_test_ptt()))
                app_.test_ptt();
            ry += pulse_h;
        }
        y = ry + S(16);
    }

    // ---- 顯示
    section(L("顯示"));
    {
        const float top = card(row_h * 2);
        const float checkbox_x = left + inner - S(14) - S(15);
        labels(top, L("在收到的畫面上標示訊雜比"), L("畫面與縮圖的左上角，標出每張的訊雜比與接收模型名稱"), checkbox_x);
        if (checkbox("##snr", checkbox_x, top + (row_h - S(18)) / 2, "", settings.show_frame_snr)) settings.show_frame_snr = !settings.show_frame_snr;
        divider(top + row_h);
        labels(top + row_h, L("介面的語言"), L("跟著系統，或自己指定"));
        const Rect anchor{field_x, top + row_h + field_y, field_w, S(32)};
        if (popup_button("##language", anchor, settings.language.empty() ? LF("跟著系統（%@）", {i18n::native_name(i18n::system_language())}) : std::string(i18n::native_name(settings.language)))) {
            ImGui::OpenPopup("##languagemenu");
        }
        menu("##languagemenu", anchor, [&] {
            if (ImGui::Selectable(L("跟著系統").c_str(), settings.language.empty())) settings.language.clear();
            for (const std::string& language : i18n::languages()) {
                if (ImGui::Selectable(i18n::native_name(language), language == settings.language)) settings.language = language;
            }
        });
        y += row_h * 2 + S(16);
    }

    // ---- 影像模型（新舊模型過渡期）
    if (Models::shared().has_clean_room_models()) {
        section(L("影像模型"));
        const std::string legacy_note = L("目前使用舊版模型（與現有版本相容）。舊版模型未來將會被新版模型取代並移除。");
        const std::string clean_note = L("目前使用新版無版權模型，畫質與弱訊號表現更佳；對手端須升級至支援新版模型的 NBeeTV。");
        const std::string& model_note = settings.model_generation == ModelGeneration::legacy ? legacy_note : clean_note;
        const float note_w = inner - S(28);
        const float note_h = std::max(paragraph_height(regular_, 12, legacy_note, note_w),
                                      paragraph_height(regular_, 12, clean_note, note_w)) + S(14);
        const float top = card(row_h + note_h);
        labels(top, L("發射模型版本"), L("接收端已同時支援新舊兩版模型"));
        const int cur_gen = settings.model_generation == ModelGeneration::clean_room ? 1 : 0;
        const int chosen_gen = segmented("##modelgeneration", Rect{field_x, top + field_y, field_w, S(32)},
                                         {L("舊版模型"), L("新版模型")}, cur_gen, app_.tx_phase == App::TxPhase::idle);
        if (chosen_gen != cur_gen) app_.set_model_generation(chosen_gen == 1 ? ModelGeneration::clean_room : ModelGeneration::legacy);
        divider(top + row_h);
        paragraph(dl, regular_, 12, left + S(14), top + row_h + S(7), note_w,
                  settings.model_generation == ModelGeneration::legacy ? kTx : kSecondary, model_note);
        y += row_h + note_h + S(16);
    }

    section(L("AI 串接小幫手"));
    {
        const float x = left + S(14), width = inner - S(28), half = (width - S(10)) / 2;
        const auto hint = L(nbtv_ai_guide_hint(ai_topic_));
        const auto help = L("選擇想做的事，複製後貼到自己的 AI 對話。提示詞不含密碼、權杖或配對碼。");
        const auto prompt = [&] {
            return ai_setup_prompt(ai_topic_, app_.mcp_claude_port(), app_.mcp_http_port(), settings.claude_days);
        };
        const auto preview = ai_preview_ ? prompt() : std::string{};
        const float hint_h = paragraph_height(regular_, 12, hint, width);
        const float help_h = paragraph_height(regular_, 12, help, width);
        const float preview_h = preview.empty() ? 0 : S(18) + paragraph_height(regular_, 12, preview, width);
        const float height = S(108) + hint_h + help_h + preview_h;
        const float top = card(height);
        const Rect anchor{x, top + S(12), width, S(30)};
        if (popup_button("##aigoal", anchor, L(nbtv_ai_guide_title(ai_topic_)))) ImGui::OpenPopup("##aigoals");
        menu("##aigoals", anchor, [&] {
            for (int i = 0; i < NBTV_AI_GUIDE_COUNT; ++i) {
                if (ImGui::Selectable(L(nbtv_ai_guide_title(i)).c_str(), i == ai_topic_)) {
                    ai_topic_ = i;
                    ai_feedback_until_ = 0;
                }
                const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                note_hit("##aigoal/" + std::to_string(i), {a.x, a.y, b.x - a.x, b.y - a.y});
            }
        }, anchor.bottom() + S(20 * NBTV_AI_GUIDE_COUNT + 20) > io.DisplaySize.y);
        paragraph(dl, regular_, 12, x, anchor.bottom() + S(7), width, kSecondary, hint);
        const float by = anchor.bottom() + S(16) + hint_h;
        if (button("##aicopy", {x, by, half, S(30)}, L("複製提示詞"))) {
            ai_copied_ = SDL_SetClipboardText(preview.empty() ? prompt().c_str() : preview.c_str());
            ai_feedback_until_ = uptime_seconds() + 3;
        }
        if (button("##aipreview", {x + half + S(10), by, half, S(30)}, ai_preview_ ? L("收起預覽") : L("預覽提示詞")))
            ai_preview_ = !ai_preview_;
        const bool feedback = uptime_seconds() < ai_feedback_until_;
        const auto note = !feedback ? help : ai_copied_ ? L("已複製，請貼到你的 AI 對話。") : L("無法複製到剪貼簿。");
        paragraph(dl, regular_, 12, x, by + S(38), width, !feedback ? kSecondary : ai_copied_ ? kRx : kTx, note);
        if (!preview.empty()) {
            divider(top + height - preview_h - S(3));
            paragraph(dl, regular_, 12, x, top + height - preview_h + S(6), width, kText, preview);
        }
        y += height + S(16);
    }

    section(L("Muse 主動通知"));
    {
        const auto& muse = app_.muse;
        const std::string summary = muse.failed() ? muse.notice() :
            muse.enabled() ? L("收到新圖時通知 Muse") :
            muse.paired() ? L("已配對。請勾選通知，再傳送 TEST。") :
            L("收到新圖時，可直接通知 Muse。通知預設關閉，首次使用前請先閱讀條款與資料使用說明。");
        const float bw = S(104), note_w = inner - S(40) - bw;
        const float note_h = paragraph_height(regular_, 12, summary, note_w);
        const float height = std::max(S(56), note_h + S(24));
        const float top = card(height);
        paragraph(dl, regular_, 12, left + S(14), top + (height - note_h) / 2, note_w,
                  muse.failed() ? kTx : muse.enabled() ? kRx : kSecondary, summary);
        if (button("##muse", {left + inner - S(14) - bw, top + (height - S(30)) / 2, bw, S(30)}, L("設定"), muse.available())) {
            app_.muse.inspect();
            muse_close_ = muse_terms_ = muse_remove_ = false;
            ImGui::OpenPopup("##musedialog");
        }
        if (ImGui::IsPopupOpen("##musedialog")) draw_muse();
        y += height + S(16);
    }

    // ---- 快捷鍵
    section(L("快捷鍵"));
    {
        const std::string rejected_msg = L("請搭配 Ctrl、Alt 或使用功能鍵（F1–F12），並避開系統快捷鍵。");
        const float note_w = inner - S(28);
        const float rejected_h = hotkey_rejected_ ? paragraph_height(regular_, 11.5f, rejected_msg, note_w) + S(12) : 0;
        const float top = card(row_h + rejected_h);
        const bool has_hotkey = settings.transmit_hotkey.has_value();
        const bool differs_default = settings.transmit_hotkey != KeyShortcut::default_transmit();
        const std::string clear_label = L("清除"), reset_label = L("恢復預設");
        const std::string record_label = recording_hotkey_ ? L("請按下快捷鍵…")
                                         : has_hotkey      ? settings.transmit_hotkey->display_text()
                                                           : L("未設定");
        const float clear_w = has_hotkey ? text_width(regular_, 12.5f, clear_label) + S(20) : 0;
        const float reset_w = differs_default ? text_width(regular_, 12.5f, reset_label) + S(20) : 0;
        const float record_w = std::max(S(116), text_width(recording_hotkey_ ? bold_ : mono_bold_, 12.5f, record_label) + S(24));
        float right_x = left + inner - S(14);
        Rect reset_rect{}, clear_rect{};
        if (differs_default) {
            reset_rect = Rect{right_x - reset_w, top + field_y, reset_w, S(32)};
            right_x = reset_rect.x - S(6);
        }
        if (has_hotkey) {
            clear_rect = Rect{right_x - clear_w, top + field_y, clear_w, S(32)};
            right_x = clear_rect.x - S(6);
        }
        const Rect record_rect{right_x - record_w, top + field_y, record_w, S(32)};
        labels(top, L("開始／停止發射"), L("點擊按鈕後按下組合鍵或功能鍵（F1–F12），按 Esc 取消"), record_rect.x);
        note_hit("##hotkeyrecord", record_rect);
        ImGui::SetCursorScreenPos(ImVec2(record_rect.x, record_rect.y));
        const bool clicked_record = ImGui::InvisibleButton("##hotkeyrecord", ImVec2(record_rect.w, record_rect.h));
        const bool hovered_record = ImGui::IsItemHovered();
        dl->AddRectFilled(ImVec2(record_rect.x, record_rect.y), ImVec2(record_rect.right(), record_rect.bottom()),
                          recording_hotkey_ ? kRxPill : hovered_record ? kButtonHover : kWell, S(6));
        dl->AddRect(ImVec2(record_rect.x + 0.5f, record_rect.y + 0.5f), ImVec2(record_rect.right() - 0.5f, record_rect.bottom() - 0.5f),
                    recording_hotkey_ ? kRx : kButtonRing, S(6));
        ImFont* rfont = recording_hotkey_ ? bold_ : has_hotkey ? mono_bold_ : regular_;
        const float rsize = recording_hotkey_ ? 12.0f : 12.5f;
        const ImU32 rink = recording_hotkey_ ? kRx : has_hotkey ? kText : kTertiary;
        text(dl, rfont, rsize, record_rect.x + (record_rect.w - text_width(rfont, rsize, record_label)) / 2,
             record_rect.y + (record_rect.h - S(rsize)) / 2 - S(1.5f), rink, record_label);
        if (clicked_record) {
            recording_hotkey_ = !recording_hotkey_;
            hotkey_rejected_ = false;
        }
        if (has_hotkey && button("##hotkeyclear", clear_rect, clear_label)) {
            recording_hotkey_ = false;
            hotkey_rejected_ = false;
            settings.transmit_hotkey.reset();
            settings.save();
        }
        if (differs_default && button("##hotkeyreset", reset_rect, reset_label)) {
            recording_hotkey_ = false;
            hotkey_rejected_ = false;
            settings.transmit_hotkey = KeyShortcut::default_transmit();
            settings.save();
        }
        if (hotkey_rejected_) {
            divider(top + row_h);
            paragraph(dl, regular_, 11.5f, left + S(14), top + row_h + S(6), note_w, kTx, rejected_msg);
        }
        y += row_h + rejected_h + S(16);
    }

    section(L("AI 代理（MCP）"));
    {
        const float x = left + S(14), wrap = inner - S(28);
        const bool expanded = settings.mcp_enabled;
        const bool active = app_.mcp_active();
        const std::string privacy = L("同一台電腦上使用相同帳號的程式可讀取即時接收資訊。AI 代理可能將獲准讀取的資料傳送到雲端。")
                                  + " " + L("本機 MCP 與一般 HTTP 只提供最近 10 分鐘的收圖。");
        const std::string help = active ? L("將複製的設定貼到支援 stdio 的代理，並保持 NBeeTV 開啟。")
                                        : L("無法啟用 MCP。請確認沒有其他實例正在使用，再重新啟用。");
        const float base_h = S(48) + paragraph_height(regular_, 12, privacy, wrap);
        const float step = S(28);
        const float extra_h = expanded ? S(69) + (active ? 4 : 3) * step + paragraph_height(regular_, 12, help, wrap) : 0;
        const float top = card(base_h + extra_h);
        const auto toggle = [&](const char* id, float row_y, const std::string& label, bool& value) {
            if (!checkbox(id, x, row_y, label, value)) return;
            value = !value;
            app_.update_mcp();
            settings.save();
            mcp_feedback_until_ = 0;
            if (!settings.mcp_enabled) {
                mcp_http_error_.clear();
                mcp_http_feedback_until_ = 0;
                claude_origin_.clear();
                claude_error_.clear();
                claude_feedback_until_ = 0;
            }
        };
        toggle("##mcp", top + S(10), L("啟用本機唯讀 MCP"), settings.mcp_enabled);
        paragraph(dl, regular_, 12, x, top + S(36), wrap, kSecondary, privacy);
        if (expanded && settings.mcp_enabled) {
            divider(top + base_h);
            float first = top + base_h + S(10);
            if (active) {
                const int clients = app_.mcp_clients();
                const std::string status = clients > 0 ? LF("連線 %d，訂閱 %d", {clients, app_.mcp_subscribers()}) : L("等待代理連線");
                const ImU32 ink = clients ? kRx : kSecondary;
                dl->AddCircleFilled({x + S(7), first + S(9)}, S(4), ink);
                text(dl, regular_, 12, x + S(23), first + S(3), ink, "stdio · " + status);
                first += step;
            }
            toggle("##mcpnotify", first, L("收到新圖時通知代理") + " (stdio)", settings.mcp_notify);
            toggle("##mcpimages", first + step, L("允許讀取圖片"), settings.mcp_images);
            toggle("##mcpcallsigns", first + 2 * step, L("允許讀取呼號"), settings.mcp_callsigns);
            const float by = first + 3 * step + S(2), bw = (wrap - S(10)) / 2;
            if (button("##mcpcopy", {x, by, bw, S(30)}, L("複製 MCP 設定"), active)) {
                mcp_feedback_ = copy_mcp_config() ? L("已複製 MCP 設定") : L("無法複製 MCP 設定");
                mcp_feedback_until_ = uptime_seconds() + 3;
            }
            if (button("##mcptest", {x + bw + S(10), by, bw, S(30)}, settings.mcp_notify ? L("送出測試通知") : L("建立 TEST 測試圖"), active)) {
                app_.test_mcp_notification();
                mcp_feedback_ = L("已建立測試圖，未發射訊號。");
                mcp_feedback_until_ = uptime_seconds() + 3;
            }
            paragraph(dl, regular_, 12, x, by + S(39), wrap, active ? kSecondary : kTx,
                      uptime_seconds() < mcp_feedback_until_ ? mcp_feedback_ : help);
        }
        y += base_h + extra_h;
        // HTTP 與 stdio 共用權限。是否啟用由目前的監聽埠決定，不隨設定存檔。
        if (active && settings.mcp_enabled) {
            const int port = app_.mcp_http_port();
            const bool running = port != 0;
            const bool error = !mcp_http_error_.empty();
            const std::string hint = error ? mcp_http_error_ : uptime_seconds() < mcp_http_feedback_until_ ? mcp_http_feedback_
                                        : L("僅限本機。關閉 HTTP 即撤銷權杖。") + " " + L("HTTP 由代理主動查詢收圖。");
            const float height = S(running ? 134 : 54) + paragraph_height(regular_, 12, hint, wrap);
            y += S(8);
            const float row = card(height) + S(10);
            const float port_x = x + wrap - S(78);
            const std::string port_label = L("連接埠");
            text(dl, regular_, 12, port_x - S(8) - text_width(regular_, 12, port_label), row + S(8), kSecondary, port_label);
            ImGui::BeginDisabled(running);
            if (input_text("##mcpport", {port_x, row, S(78), S(30)}, mcp_http_port_, "8765", true, false, std::string::npos))
                mcp_http_error_.clear();
            ImGui::EndDisabled();
            if (checkbox("##mcphttp", x, row + S(6), L("啟用 Streamable HTTP（僅限本次執行）"), running)) {
                mcp_http_feedback_until_ = 0;
                mcp_http_error_.clear();
                if (running) {
                    app_.stop_mcp_http();
                } else {
                    const auto requested = mcp_port_number(mcp_http_port_);
                    if (!requested) {
                        mcp_http_error_ = L("請輸入 1024 到 65535 的連接埠。");
                    } else if (!app_.start_mcp_http(requested)) {
                        mcp_http_error_ = L("無法啟用 HTTP，請改用其他連接埠再試。");
                    } else {
                        mcp_http_port_ = std::to_string(requested);
                    }
                }
            }
            if (running && app_.mcp_http_port()) {
                const auto feedback = [&](bool copied, const std::string& message) {
                    mcp_http_feedback_ = copied ? message : L("無法複製到剪貼簿。");
                    mcp_http_feedback_until_ = uptime_seconds() + 4;
                };
                const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/mcp";
                const float bw = (wrap - S(10)) / 2;
                dl->AddCircleFilled({x + S(7), row + S(55)}, S(4), kRx);
                text(dl, mono_, 12, x + S(23), row + S(48), kRx, url);
                if (button("##mcpurl", {x + bw + S(10), row + S(40), bw, S(30)}, L("複製網址")))
                    feedback(SDL_SetClipboardText(url.c_str()), L("已複製本機網址"));
                if (button("##mcptoken", {x, row + S(80), bw, S(30)}, L("複製 Bearer Token")))
                    feedback(app_.copy_mcp_http_token(), L("已複製權杖，60 秒後自動從剪貼簿清除。"));
                if (button("##mcprotate", {x + bw + S(10), row + S(80), bw, S(30)}, L("更換權杖"))) {
                    if (app_.rotate_mcp_http_token()) {
                        feedback(true, L("已更換權杖，請更新代理設定。"));
                    } else {
                        mcp_http_error_ = L("無法更換權杖，HTTP 已關閉。");
                    }
                }
            }
            paragraph(dl, regular_, 12, x, row + S(running ? 118 : 38), wrap, error ? kTx : kSecondary, hint);
            y += height;
            y += S(8);
            y += draw_claude_connector(left, y, inner);
        }
        y += S(24);
    }

    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy(ImVec2(w - S(12), y - origin.y));
    if (!show_settings) {
        forget_muse_token();
        app_.muse.cancel_pairing();
        recording_hotkey_ = false;
        hotkey_rejected_ = false;
        app_.cancel_ptt_test();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// ---------------------------------------------------------------- 開檔、存檔

void UI::choose_video_file() {
    if (window_ == nullptr) return;
    static const SDL_DialogFileFilter filters[] = {
        {"Video / image", "mp4;mov;m4v;mkv;avi;webm;mpg;mpeg;wmv;flv;ts;jpg;jpeg;png;bmp;gif"},
        {"All files", "*"},
    };
    auto* request = new DialogRequest{[this](const std::string& path) { app_.open_video(path, true); }, {}};
    SDL_ShowOpenFileDialog(dialog_callback, request, window_, filters, 2, nullptr, false);
}

/// 圖片序列：選圖片檔，可以一次選很多張。順序照檔名，和選的先後無關（見 ImageSequence::files）。
void UI::choose_images() {
    if (window_ == nullptr) return;
    // 篩選的清單在對話框開著的這段時間要一直都在：只做一次，之後不再動它
    static const std::string pattern = [] {
        std::string joined;
        for (const std::string& extension : ImageSequence::extensions()) joined += (joined.empty() ? "" : ";") + extension;
        return joined;
    }();
    static const SDL_DialogFileFilter filters[] = {{"Images", pattern.c_str()}, {"All files", "*"}};
    auto* request = new DialogRequest{{}, [this](const std::vector<std::string>& paths) { app_.open_images(paths, true); }};
    SDL_ShowOpenFileDialog(dialog_callback, request, window_, filters, 2, nullptr, true);
}

/// 圖片序列：選一個資料夾，裡面的圖片全部加入（只看那一層）。
void UI::choose_image_folder() {
    if (window_ == nullptr) return;
    auto* request = new DialogRequest{{}, [this](const std::vector<std::string>& paths) { app_.open_images(paths, true); }};
    SDL_ShowOpenFolderDialog(dialog_callback, request, window_, nullptr, false);
}

/// 解錄音檔：選錄下來的訊號，可以一次選好幾個（照檔名的順序一個一個解，見 App::decode_recordings）。
void UI::choose_recordings() {
    if (window_ == nullptr) return;
    // 篩選的清單在對話框開著的這段時間要一直都在：只做一次，之後不再動它
    static const std::string pattern = [] {
        std::string joined;
        for (const std::string& extension : RecordingReader::extensions()) joined += (joined.empty() ? "" : ";") + extension;
        return joined;
    }();
    static const SDL_DialogFileFilter filters[] = {{"Audio", pattern.c_str()}, {"All files", "*"}};
    auto* request = new DialogRequest{{}, [this](const std::vector<std::string>& paths) { app_.decode_recordings(paths); }};
    SDL_ShowOpenFileDialog(dialog_callback, request, window_, filters, 2, nullptr, true);
}

void UI::choose_signal_file(bool transmit) {
    if (!window_) return;
    static const SDL_DialogFileFilter filters[] = {{"WAV", "wav"}};
    auto* request = new DialogRequest{[this, transmit](const std::string& chosen) {
        std::string path = chosen;
        if (path.size() < 4 || SDL_strcasecmp(path.c_str() + path.size() - 4, ".wav") != 0) path += ".wav";
        app_.start_signal_recording(transmit, path);
    }, {}};
    SDL_ShowSaveFileDialog(dialog_callback, request, window_, filters, 1, transmit ? "NBeeTV-TX.wav" : "NBeeTV-RX.wav");
}

void UI::save_recording_voice() {
    if (window_ == nullptr || !app_.recording_decode || app_.recording_decode->running()) return;
    const App::RecordingDecode& decode = *app_.recording_decode;
    if (decode.voices() == 1) {
        static const SDL_DialogFileFilter filters[] = {{"WAV", "wav"}};
        static std::string suggested;
        for (const App::RecordingResult& result : decode.results) {
            if (result.voice) suggested = App::recording_voice_file_name(result.name);
        }
        auto* request = new DialogRequest{[this](const std::string& chosen) {
            std::string path = chosen;
            std::string tail = path.size() >= 4 ? path.substr(path.size() - 4) : std::string();
            for (char& c : tail) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
            if (tail != ".wav") path += ".wav";
            app_.save_recording_voice(path);
        }, {}};
        SDL_ShowSaveFileDialog(dialog_callback, request, window_, filters, 1, suggested.c_str());
    } else if (decode.voices() > 1) {
        // 好幾個錄音檔有語音：選一個資料夾，每個錄音檔存成一個 WAV（檔名是錄音檔的名字加上 -voice）
        auto* request = new DialogRequest{[this](const std::string& folder) { app_.save_recording_voice(folder); }, {}};
        SDL_ShowOpenFolderDialog(dialog_callback, request, window_, nullptr, false);
    }
}

void UI::save_image() {
    const App::ReceivedFrame* frame = app_.displayed_frame();
    if (window_ == nullptr || frame == nullptr) return;
    static const SDL_DialogFileFilter filters[] = {{"PNG", "png"}};
    static std::string suggested;
    suggested = App::export_file_name(*frame);
    auto* request = new DialogRequest{[this](const std::string& chosen) {
        std::string path = chosen;
        if (path.size() < 4 || path.compare(path.size() - 4, 4, ".png") != 0) path += ".png";
        app_.save_displayed_frame(path);
    }, {}};
    SDL_ShowSaveFileDialog(dialog_callback, request, window_, filters, 1, suggested.c_str());
}

void UI::save_video() {
    const auto frames = pending_video_frames_;
    const bool selected_only = pending_video_selection_;
    if (window_ == nullptr || frames.empty()) return;
    static const SDL_DialogFileFilter filters[] = {{"MP4", "mp4"}};
    static std::string suggested;
    suggested = App::video_file_name(frames);
    auto* request = new DialogRequest{[this, frames, selected_only](const std::string& chosen) {
        std::string path = chosen;
        if (path.size() < 4 || path.compare(path.size() - 4, 4, ".mp4") != 0) path += ".mp4";
        app_.export_sequence(frames, path, {}, selected_only);
    }, {}};
    SDL_ShowSaveFileDialog(dialog_callback, request, window_, filters, 1, suggested.c_str());
}

}  // namespace nbtvgui
