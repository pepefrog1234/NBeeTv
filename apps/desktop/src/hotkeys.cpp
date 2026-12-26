#include "hotkeys.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

namespace nbtvgui {

namespace {

std::string upper_ascii(std::string text) {
    for (char& c : text) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return text;
}

std::string trim_ascii(const std::string& text) {
    std::size_t first = 0, last = text.size();
    while (first < last && std::isspace(static_cast<unsigned char>(text[first]))) ++first;
    while (last > first && std::isspace(static_cast<unsigned char>(text[last - 1]))) --last;
    return text.substr(first, last - first);
}

struct NamedKey {
    SDL_Keycode code;
    const char* name;
};

constexpr NamedKey kNamedKeys[] = {
    {SDLK_F1, "F1"},         {SDLK_F2, "F2"},         {SDLK_F3, "F3"},         {SDLK_F4, "F4"},
    {SDLK_F5, "F5"},         {SDLK_F6, "F6"},         {SDLK_F7, "F7"},         {SDLK_F8, "F8"},
    {SDLK_F9, "F9"},         {SDLK_F10, "F10"},       {SDLK_F11, "F11"},       {SDLK_F12, "F12"},
    {SDLK_F13, "F13"},       {SDLK_F14, "F14"},       {SDLK_F15, "F15"},       {SDLK_F16, "F16"},
    {SDLK_F17, "F17"},       {SDLK_F18, "F18"},       {SDLK_F19, "F19"},       {SDLK_F20, "F20"},
    {SDLK_F21, "F21"},       {SDLK_F22, "F22"},       {SDLK_F23, "F23"},       {SDLK_F24, "F24"},
    {SDLK_SPACE, "Space"},   {SDLK_RETURN, "Enter"},  {SDLK_TAB, "Tab"},       {SDLK_LEFT, "Left"},
    {SDLK_RIGHT, "Right"},   {SDLK_UP, "Up"},         {SDLK_DOWN, "Down"},     {SDLK_HOME, "Home"},
    {SDLK_END, "End"},       {SDLK_PAGEUP, "PageUp"}, {SDLK_PAGEDOWN, "PageDown"},
};

std::string key_label(SDL_Keycode code) {
    code = KeyShortcut::canonical_key(code);
    for (const NamedKey& entry : kNamedKeys) {
        if (entry.code == code) return entry.name;
    }
    if (code >= 0x21 && code <= 0x7E) {
        char ch = static_cast<char>(code);
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        return std::string(1, ch);
    }
    return {};
}

SDL_Keycode key_from_label(const std::string& token) {
    const std::string upper = upper_ascii(token);
    for (const NamedKey& entry : kNamedKeys) {
        if (upper == upper_ascii(entry.name)) return entry.code;
    }
    if (token.size() == 1) {
        const unsigned char c = static_cast<unsigned char>(token[0]);
        if (c >= 0x21 && c <= 0x7E) return KeyShortcut::canonical_key(static_cast<SDL_Keycode>(c));
    }
    return SDLK_UNKNOWN;
}

}  // namespace

KeyShortcut KeyShortcut::default_transmit() {
#if defined(__APPLE__)
    return KeyShortcut{SDLK_T, static_cast<SDL_Keymod>(SDL_KMOD_GUI | SDL_KMOD_SHIFT)};
#else
    return KeyShortcut{SDLK_T, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT)};
#endif
}

SDL_Keymod KeyShortcut::normalize_mods(SDL_Keymod mod) {
    SDL_Keymod out = SDL_KMOD_NONE;
    if (mod & SDL_KMOD_CTRL) out = static_cast<SDL_Keymod>(out | SDL_KMOD_CTRL);
    if (mod & SDL_KMOD_ALT) out = static_cast<SDL_Keymod>(out | SDL_KMOD_ALT);
    if (mod & SDL_KMOD_SHIFT) out = static_cast<SDL_Keymod>(out | SDL_KMOD_SHIFT);
    if (mod & SDL_KMOD_GUI) out = static_cast<SDL_Keymod>(out | SDL_KMOD_GUI);
    return out;
}

SDL_Keycode KeyShortcut::canonical_key(SDL_Keycode code) {
    if (code == SDLK_KP_ENTER) return SDLK_RETURN;
    if (code >= 'A' && code <= 'Z') return static_cast<SDL_Keycode>(code - 'A' + 'a');
    return code;
}

bool KeyShortcut::is_function_key(SDL_Keycode code) {
    return (code >= SDLK_F1 && code <= SDLK_F12) || (code >= SDLK_F13 && code <= SDLK_F24);
}

bool KeyShortcut::is_modifier_key(SDL_Keycode code) {
    switch (code) {
    case SDLK_LCTRL:
    case SDLK_RCTRL:
    case SDLK_LSHIFT:
    case SDLK_RSHIFT:
    case SDLK_LALT:
    case SDLK_RALT:
    case SDLK_LGUI:
    case SDLK_RGUI:
    case SDLK_CAPSLOCK:
    case SDLK_NUMLOCKCLEAR:
    case SDLK_SCROLLLOCK:
    case SDLK_MODE:
        return true;
    default:
        return false;
    }
}

bool KeyShortcut::is_allowed() const {
    const SDL_Keycode k = canonical_key(key);
    const SDL_Keymod m = normalize_mods(mods);
    if (k == SDLK_UNKNOWN || is_modifier_key(k) || k == SDLK_ESCAPE || k == SDLK_BACKSPACE || k == SDLK_DELETE) return false;
    if (key_label(k).empty()) return false;
    const bool has_primary = (m & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) != 0;
    if (!is_function_key(k) && !has_primary) return false;
    // 避開視窗關閉與常用編輯／系統快捷鍵
    if (m == SDL_KMOD_ALT && k == SDLK_F4) return false;
    if (m == SDL_KMOD_CTRL) {
        switch (k) {
        case SDLK_C:
        case SDLK_V:
        case SDLK_X:
        case SDLK_A:
        case SDLK_Z:
        case SDLK_Y:
        case SDLK_Q:
        case SDLK_W:
            return false;
        default:
            break;
        }
    }
    if (m == SDL_KMOD_GUI) {
        switch (k) {
        case SDLK_Q:
        case SDLK_W:
        case SDLK_H:
        case SDLK_M:
        case SDLK_O:
        case SDLK_COMMA:
        case SDLK_C:
        case SDLK_V:
        case SDLK_X:
        case SDLK_A:
        case SDLK_Z:
            return false;
        default:
            break;
        }
    }
    return true;
}

std::string KeyShortcut::display_text() const {
    const std::string label = key_label(key);
    if (label.empty()) return {};
    const SDL_Keymod m = normalize_mods(mods);
    std::string out;
    if (m & SDL_KMOD_CTRL) out += "Ctrl+";
    if (m & SDL_KMOD_ALT) out += "Alt+";
    if (m & SDL_KMOD_SHIFT) out += "Shift+";
#if defined(__APPLE__)
    if (m & SDL_KMOD_GUI) out += "Cmd+";
#else
    if (m & SDL_KMOD_GUI) out += "Super+";
#endif
    out += label;
    return out;
}

std::string KeyShortcut::encode() const {
    const std::string label = key_label(key);
    if (label.empty()) return {};
    const SDL_Keymod m = normalize_mods(mods);
    std::string out;
    if (m & SDL_KMOD_CTRL) out += "Ctrl+";
    if (m & SDL_KMOD_ALT) out += "Alt+";
    if (m & SDL_KMOD_SHIFT) out += "Shift+";
    if (m & SDL_KMOD_GUI) out += "Gui+";
    out += label;
    return out;
}

std::optional<KeyShortcut> KeyShortcut::decode(const std::string& raw) {
    const std::string text = trim_ascii(raw);
    if (text.empty()) return std::nullopt;
    const std::string lowered = upper_ascii(text);
    if (lowered == "NONE" || lowered == "OFF") return std::nullopt;
    // 以 '+' 切開，但最後一格可以是單一 '+' 鍵本身（例如 "Ctrl++"）
    std::vector<std::string> parts;
    std::size_t pos = 0;
    while (pos < text.size()) {
        if (pos + 1 == text.size() && text[pos] == '+') {
            parts.emplace_back("+");
            break;
        }
        const std::size_t plus = text.find('+', pos);
        if (plus == std::string::npos) {
            parts.push_back(trim_ascii(text.substr(pos)));
            break;
        }
        if (plus == pos && plus + 1 == text.size()) {
            parts.emplace_back("+");
            break;
        }
        parts.push_back(trim_ascii(text.substr(pos, plus - pos)));
        pos = plus + 1;
    }
    if (parts.empty()) return std::nullopt;
    SDL_Keymod mods = SDL_KMOD_NONE;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        const std::string p = upper_ascii(parts[i]);
        if (p == "CTRL" || p == "CONTROL") mods = static_cast<SDL_Keymod>(mods | SDL_KMOD_CTRL);
        else if (p == "ALT" || p == "OPTION" || p == "OPT") mods = static_cast<SDL_Keymod>(mods | SDL_KMOD_ALT);
        else if (p == "SHIFT") mods = static_cast<SDL_Keymod>(mods | SDL_KMOD_SHIFT);
        else if (p == "GUI" || p == "CMD" || p == "COMMAND" || p == "SUPER" || p == "WIN" || p == "META") mods = static_cast<SDL_Keymod>(mods | SDL_KMOD_GUI);
        else return std::nullopt;
    }
    const SDL_Keycode key = key_from_label(parts.back());
    if (key == SDLK_UNKNOWN) return std::nullopt;
    KeyShortcut candidate{key, mods};
    return candidate.is_allowed() ? std::optional<KeyShortcut>(candidate) : std::nullopt;
}

bool KeyShortcut::matches(SDL_Keycode event_key, SDL_Keymod event_mods) const {
    return canonical_key(event_key) == canonical_key(key) && normalize_mods(event_mods) == normalize_mods(mods);
}

KeyShortcut::ParseResult KeyShortcut::parse_key(SDL_Keycode event_key, SDL_Keymod event_mods) {
    const SDL_Keymod m = normalize_mods(event_mods);
    const SDL_Keycode k = canonical_key(event_key);
    if (m == SDL_KMOD_NONE && k == SDLK_ESCAPE) return {ParseAction::cancel, std::nullopt};
    if (m == SDL_KMOD_NONE && (k == SDLK_BACKSPACE || k == SDLK_DELETE)) return {ParseAction::clear, std::nullopt};
    if (is_modifier_key(k)) return {ParseAction::modifier_only, std::nullopt};
    KeyShortcut candidate{k, m};
    if (!candidate.is_allowed()) return {ParseAction::rejected, std::nullopt};
    return {ParseAction::shortcut, candidate};
}

}  // namespace nbtvgui
