// 可自訂快捷鍵（SDL3 跨平台）：儲存、格式化、合法性驗證與按鍵事件比對。
#pragma once

#include <SDL3/SDL.h>

#include <optional>
#include <string>

namespace nbtvgui {

struct KeyShortcut {
    SDL_Keycode key = SDLK_UNKNOWN;
    SDL_Keymod mods = SDL_KMOD_NONE;

    bool operator==(const KeyShortcut& other) const {
        return canonical_key(key) == canonical_key(other.key) && normalize_mods(mods) == normalize_mods(other.mods);
    }
    bool operator!=(const KeyShortcut& other) const { return !(*this == other); }

    /// 預設開始／停止發射快捷鍵（Windows／Linux 為 Ctrl+Shift+T，macOS 為 Cmd+Shift+T）。
    static KeyShortcut default_transmit();

    static SDL_Keymod normalize_mods(SDL_Keymod mod);
    static SDL_Keycode canonical_key(SDL_Keycode code);
    static bool is_function_key(SDL_Keycode code);
    static bool is_modifier_key(SDL_Keycode code);

    /// 是否允許作為快捷鍵：必須是功能鍵（F1–F24）或搭配 Ctrl／Alt／Super，且避開關鍵系統快捷鍵。
    bool is_allowed() const;
    /// 顯示用文字，例如「Ctrl+Shift+T」「F8」。
    std::string display_text() const;
    /// 寫進設定檔的字串（與 display_text 相容、跨平台固定格式）。
    std::string encode() const;
    /// 解析設定檔裡的字串；空字串、無效或不被允許的快捷鍵回傳 std::nullopt。
    static std::optional<KeyShortcut> decode(const std::string& text);

    bool matches(SDL_Keycode event_key, SDL_Keymod event_mods) const;

    enum class ParseAction { shortcut, cancel, clear, modifier_only, rejected };
    struct ParseResult;
    static ParseResult parse_key(SDL_Keycode event_key, SDL_Keymod event_mods);
};

struct KeyShortcut::ParseResult {
    KeyShortcut::ParseAction action = KeyShortcut::ParseAction::rejected;
    std::optional<KeyShortcut> shortcut;
};

}  // namespace nbtvgui
