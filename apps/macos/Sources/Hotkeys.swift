// 可自訂快捷鍵：儲存、格式化、鍵盤錄製與應用程式內快捷鍵監聽。
import AppKit
import SwiftUI

struct KeyShortcut: Equatable, Codable {
    let keyCode: UInt16
    let modifiers: UInt
    let keyLabel: String

    static let allowedModifiers: NSEvent.ModifierFlags = [.control, .option, .shift, .command]

    /// 預設開始／停止發射快捷鍵：⇧⌘T（避開 ⌘O、⌘,、⌘Q、⌘W、⌘H、⌘M 等系統／App 快捷鍵）。
    static let defaultTransmit = KeyShortcut(
        keyCode: 17,
        modifiers: NSEvent.ModifierFlags([.command, .shift]).rawValue,
        keyLabel: "T"
    )

    var modifierFlags: NSEvent.ModifierFlags {
        NSEvent.ModifierFlags(rawValue: modifiers).intersection(Self.allowedModifiers)
    }

    var displayText: String {
        let flags = modifierFlags
        var parts = ""
        if flags.contains(.control) { parts += "⌃" }
        if flags.contains(.option) { parts += "⌥" }
        if flags.contains(.shift) { parts += "⇧" }
        if flags.contains(.command) { parts += "⌘" }
        return parts + keyLabel
    }

    var encodedString: String {
        guard let data = try? JSONEncoder().encode(self),
              let text = String(data: data, encoding: .utf8) else { return "" }
        return text
    }

    static func decode(_ text: String?) -> KeyShortcut? {
        guard let text, !text.isEmpty, let data = text.data(using: .utf8) else { return nil }
        guard let decoded = try? JSONDecoder().decode(KeyShortcut.self, from: data),
              !decoded.keyLabel.isEmpty else { return nil }
        let normalized = KeyShortcut(keyCode: decoded.keyCode,
                                     modifiers: decoded.modifierFlags.rawValue,
                                     keyLabel: decoded.keyLabel)
        return normalized.isAllowed ? normalized : nil
    }

    /// 單獨按下時不需搭配修飾鍵的功能鍵（F1–F19）。
    static func isFunctionKey(_ keyCode: UInt16) -> Bool {
        functionKeyNames[keyCode] != nil
    }

    /// 是否允許設定為快捷鍵：必須是功能鍵，或至少含 ⌘／⌃／⌥ 其中之一，且不能與關鍵系統快捷鍵衝突。
    var isAllowed: Bool {
        let flags = modifierFlags
        let hasPrimaryModifier = !flags.intersection([.command, .control, .option]).isEmpty
        guard Self.isFunctionKey(keyCode) || hasPrimaryModifier else { return false }
        if flags == .command {
            // 保留系統與 App 既有的單一 ⌘ 快捷鍵
            let reserved: Set<String> = ["Q", "W", "H", "M", "O", ",", "C", "V", "X", "A", "Z"]
            if reserved.contains(keyLabel.uppercased()) { return false }
        }
        return true
    }

    func matches(_ event: NSEvent) -> Bool {
        event.keyCode == keyCode && event.modifierFlags.intersection(Self.allowedModifiers) == modifierFlags
    }

    enum ParseResult: Equatable {
        case shortcut(KeyShortcut)
        case cancel
        case clear
        case rejected
    }

    static func parse(event: NSEvent) -> ParseResult {
        let flags = event.modifierFlags.intersection(allowedModifiers)
        let code = event.keyCode
        // 單獨按 Esc 取消錄製；單獨按 Backspace／Forward Delete 清除快捷鍵
        if flags.isEmpty && code == 53 { return .cancel }
        if flags.isEmpty && (code == 51 || code == 117) { return .clear }
        // 忽略純修飾鍵
        if modifierKeyCodes.contains(code) { return .rejected }
        guard let label = label(for: code, characters: event.charactersIgnoringModifiers) else { return .rejected }
        let candidate = KeyShortcut(keyCode: code, modifiers: flags.rawValue, keyLabel: label)
        return candidate.isAllowed ? .shortcut(candidate) : .rejected
    }

    static func label(for keyCode: UInt16, characters: String?) -> String? {
        if let name = functionKeyNames[keyCode] { return name }
        if let name = specialKeyNames[keyCode] { return name }
        guard let raw = characters?.trimmingCharacters(in: .whitespacesAndNewlines), !raw.isEmpty else { return nil }
        guard let scalar = raw.unicodeScalars.first, scalar.value >= 0x21, scalar.value < 0xF700 else { return nil }
        return String(scalar).uppercased()
    }

    private static let modifierKeyCodes: Set<UInt16> = [54, 55, 56, 57, 58, 59, 60, 61, 62, 63]

    private static let functionKeyNames: [UInt16: String] = [
        122: "F1", 120: "F2", 99: "F3", 118: "F4", 96: "F5", 97: "F6",
        98: "F7", 100: "F8", 101: "F9", 109: "F10", 103: "F11", 111: "F12",
        105: "F13", 107: "F14", 113: "F15", 106: "F16", 64: "F17", 79: "F18", 80: "F19"
    ]

    private static let specialKeyNames: [UInt16: String] = [
        49: "Space", 36: "↩", 76: "⌤", 48: "⇥",
        123: "←", 124: "→", 125: "↓", 126: "↑",
        115: "↖", 119: "↘", 116: "⇞", 121: "⇟"
    ]
}

/// 監聽 App 內部的自訂快捷鍵。錄製新快捷鍵時會暫停觸發，避免衝突。
final class HotkeyMonitor {
    static let shared = HotkeyMonitor()
    private var monitor: Any?
    var isRecording = false

    func install(handler: @escaping (NSEvent) -> Bool) {
        uninstall()
        monitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            guard let self, !self.isRecording, !event.isARepeat else { return event }
            return handler(event) ? nil : event
        }
    }

    func uninstall() {
        if let monitor {
            NSEvent.removeMonitor(monitor)
            self.monitor = nil
        }
    }
}

/// 設定頁使用的自訂快捷鍵錄製按鈕：點擊後按下組合鍵即儲存，按 Esc 取消，按 Delete 清除。
struct HotkeyRecorderButton: View {
    @Binding var shortcut: KeyShortcut?
    var defaultShortcut: KeyShortcut?
    @State private var recording = false
    @State private var monitor: Any?
    @State private var rejectedHint = false

    var body: some View {
        VStack(alignment: .trailing, spacing: 4) {
            HStack(spacing: 6) {
                Button {
                    if recording { stopRecording() } else { startRecording() }
                } label: {
                    Text(recording ? L("請按下快捷鍵…") : (shortcut?.displayText ?? L("未設定")))
                        .font(recording ? Theme.ui(12, .semibold) : Theme.mono(13, .semibold))
                        .foregroundColor(recording ? Theme.rx : (shortcut == nil ? Theme.tertiary : Theme.text))
                        .padding(.horizontal, 12)
                        .frame(minWidth: 112, minHeight: 28)
                        .background(RoundedRectangle(cornerRadius: 6).fill(recording ? Theme.rxPill : Theme.well))
                        .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(recording ? Theme.rx : Theme.buttonRing, lineWidth: 1))
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .accessibilityLabel(L("開始／停止發射快捷鍵"))
                .accessibilityValue(shortcut?.displayText ?? L("未設定"))

                if shortcut != nil {
                    Button(L("清除")) {
                        stopRecording()
                        rejectedHint = false
                        shortcut = nil
                    }
                    .buttonStyle(SmallButtonStyle())
                }
                if let defaultShortcut, shortcut != defaultShortcut {
                    Button(L("恢復預設")) {
                        stopRecording()
                        rejectedHint = false
                        shortcut = defaultShortcut
                    }
                    .buttonStyle(SmallButtonStyle())
                }
            }
            if rejectedHint {
                Text(L("請搭配 ⌘、⌥、⌃ 或使用功能鍵（F1–F12），並避開系統快捷鍵。"))
                    .font(Theme.ui(11))
                    .foregroundColor(Theme.tx)
            }
        }
        .onDisappear { stopRecording() }
    }

    private func startRecording() {
        stopRecording()
        rejectedHint = false
        recording = true
        HotkeyMonitor.shared.isRecording = true
        monitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { event in
            switch KeyShortcut.parse(event: event) {
            case .shortcut(let captured):
                shortcut = captured
                rejectedHint = false
                stopRecording()
            case .clear:
                shortcut = nil
                rejectedHint = false
                stopRecording()
            case .cancel:
                rejectedHint = false
                stopRecording()
            case .rejected:
                rejectedHint = true
            }
            return nil
        }
    }

    private func stopRecording() {
        if let monitor {
            NSEvent.removeMonitor(monitor)
            self.monitor = nil
        }
        recording = false
        HotkeyMonitor.shared.isRecording = false
    }
}
