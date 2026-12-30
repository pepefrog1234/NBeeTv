// The guide only accepts public, numeric settings. In particular it never
// reads agent configuration JSON, the Keychain, the public hostname or RX data.
import AppKit
import CNBTV
import SwiftUI

struct AISetupPrompt {
    let claudePort: Int
    let httpPort: Int
    let days: Int

    static let topics = 0..<Int32(NBTV_AI_GUIDE_COUNT)

    static func title(_ topic: Int32) -> String {
        guard let key = nbtv_ai_guide_title(topic) else { return "" }
        return L(String(cString: key))
    }

    static func hint(_ topic: Int32) -> String {
        guard let key = nbtv_ai_guide_hint(topic) else { return "" }
        return L(String(cString: key))
    }

    func text(_ topic: Int32) -> String {
        let http = ReceiveMCP.httpPortRange.contains(httpPort) ? httpPort : ReceiveMCP.defaultHTTPPort
        let claude = ReceiveMCP.httpPortRange.contains(claudePort) ? claudePort : ReceiveMCP.defaultClaudePort
        let duration = AppSettings.claudeDayOptions.contains(days) ? days : 90
        var lines: [String] = []
        while let key = nbtv_ai_guide_line(topic, Int32(lines.count)) {
            lines.append(L(String(cString: key)))
        }
        return lines.joined(separator: "\n")
            .replacingOccurrences(of: "{OS}", with: "macOS")
            .replacingOccurrences(of: "{CLAUDE_PORT}", with: String(claude))
            .replacingOccurrences(of: "{HTTP_PORT}", with: String(http))
            .replacingOccurrences(of: "{DAYS}", with: String(duration))
    }

    static func copy(_ text: String, to board: NSPasteboard = .general) -> Bool {
        guard !text.isEmpty else { return false }
        board.clearContents()
        return board.setString(text, forType: .string)
    }
}

struct AISetupGuide: View {
    @ObservedObject var service: ReceiveMCP
    @ObservedObject var settings: AppSettings
    @State private var topic: Int32 = 0
    @State private var preview = false
    @State private var copied: Bool?

    var body: some View {
        let text = AISetupPrompt(claudePort: service.claudePort, httpPort: service.httpPort,
                                 days: settings.mcpClaudeDays).text(topic)
        VStack(alignment: .leading, spacing: 9) {
            Text(L("選擇想做的事，複製後貼到自己的 AI 對話。提示詞不含密碼、權杖或配對碼。"))
                .foregroundColor(Theme.secondary)
            Button {
                showPopupMenu(AISetupPrompt.topics.map { option in
                    PopupItem(title: AISetupPrompt.title(option), selected: option == topic) {
                        topic = option
                    }
                })
            } label: {
                PopupButtonLabel(title: AISetupPrompt.title(topic))
            }
            .buttonStyle(.plain)
            .accessibilityLabel(L("我想做什麼？"))
            .accessibilityValue(AISetupPrompt.title(topic))
            Text(AISetupPrompt.hint(topic)).foregroundColor(Theme.text)
            HStack(spacing: 14) {
                Button { copied = AISetupPrompt.copy(text) } label: {
                    Label(L("複製提示詞"), systemImage: "doc.on.doc")
                }
                .buttonStyle(SmallButtonStyle())
                Button {
                    preview.toggle()
                } label: {
                    Label(preview ? L("收起預覽") : L("預覽提示詞"), systemImage: preview ? "chevron.up" : "chevron.down")
                        .foregroundColor(Theme.rx)
                }
                .buttonStyle(.plain)
            }
            if let copied {
                Text(copied ? L("已複製，請貼到你的 AI 對話。") : L("無法複製到剪貼簿。"))
                    .foregroundColor(copied ? Theme.rx : Theme.tx)
            }
            if preview {
                Text(verbatim: text).lineSpacing(3).textSelection(.enabled)
                    .fixedSize(horizontal: false, vertical: true)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(10)
                    .background(RoundedRectangle(cornerRadius: 6).fill(Theme.well))
            }
        }
        .font(Theme.ui(12))
        .fixedSize(horizontal: false, vertical: true)
        .padding(.horizontal, 14).padding(.vertical, 12)
        .onChange(of: text) { _, _ in copied = nil }
        .task(id: copied) {
            guard copied != nil else { return }
            try? await Task.sleep(for: .seconds(4))
            if !Task.isCancelled { copied = nil }
        }
    }
}
