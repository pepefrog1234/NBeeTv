// MCP 在主程式只接收即時收圖事件。代理透過 --mcp 或另行啟用的本機 HTTP 連線。
import AppKit
import CNBTV
import Combine
import Foundation

/// 與 AppModel 一樣只在主執行緒使用。服務在背景處理代理請求，並在取圖時才編碼 PNG。
final class ReceiveMCP: ObservableObject {
    static func testInstance(_ id: UUID) -> String {
        "test" + id.uuidString.replacingOccurrences(of: "-", with: "").prefix(12).lowercased()
    }

    static var instance: String {
        // 讓自測程式和它另外啟動的 --mcp 共用隔離的端點，不接到正在收圖的 App。
        if let value = ProcessInfo.processInfo.environment["NBTV_MCP_TEST_ID"], let id = UUID(uuidString: value) {
            return testInstance(id)
        }
        return AppIdentity.instance == nil ? "mac" : "mac2"
    }

    static var configuration: String {
        guard let command = Bundle.main.executableURL?.path else { return "" }
        let name = AppIdentity.instance == nil ? "nbeetv" : "nbeetv2"
        let server: [String: Any] = ["command": command, "args": ["--mcp"]]
        guard let data = try? JSONSerialization.data(withJSONObject: ["mcpServers": [name: server]],
                                                      options: [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]) else { return "" }
        return String(decoding: data, as: UTF8.self)
    }

    private var service: OpaquePointer?
    private var observer: AnyCancellable?
    private var grantObserver: AnyCancellable?
    private var cacheObserver: AnyCancellable?
    var running: Bool { service != nil }
    var clients: Int { service.map { Int(nbtv_mcp_clients($0)) } ?? 0 }
    var subscribers: Int { service.map { Int(nbtv_mcp_subscribers($0)) } ?? 0 }

    // HTTP 只在這次執行期間有效。設定視窗可關閉再打開，不保存權杖或啟用狀態。
    static var defaultHTTPPort: Int { AppIdentity.instance == nil ? 8765 : 8766 }
    static let httpPortRange = 1024...65535
    @Published private(set) var httpPort = 0
    var httpURL: String? { httpPort == 0 ? nil : "http://127.0.0.1:\(httpPort)/mcp" }
    var httpToken: String? {
        guard httpPort != 0, let service, let token = nbtv_mcp_http_token(service), token.pointee != 0 else { return nil }
        return String(cString: token)
    }

    @discardableResult
    func startHTTP(port: Int) -> Bool {
        stopHTTP()
        guard let service, Self.httpPortRange.contains(port), nbtv_mcp_http_start(service, Int32(port)) == 1 else { return false }
        httpPort = Int(nbtv_mcp_http_port(service))
        return httpPort != 0
    }

    func stopHTTP() {
        clearCopiedToken()
        guard httpPort != 0 else { return }
        if let service { nbtv_mcp_http_stop(service) }
        httpPort = 0
    }

    @discardableResult
    func rotateHTTPToken() -> Bool {
        clearCopiedToken()
        guard httpPort != 0, let service else { return false }
        let rotated = nbtv_mcp_http_rotate(service) == 1
        httpPort = Int(nbtv_mcp_http_port(service))
        return rotated
    }

    // Claude 的公開入口另用一個 loopback 監聽器，不共用本機 HTTP 的權杖。
    static var defaultClaudePort: Int { AppIdentity.instance == nil ? 8767 : 8768 }
    @Published private(set) var claudePort = 0
    @Published private(set) var claudeURL: String?
    @Published private(set) var claudeOpeningTunnel = false
    @Published private(set) var claudeError = ""
    @Published private(set) var claudeCheck = ClaudeEndpointCheck.untested
    private var checkTask: Task<Void, Never>?
    private var claudeTunnel: Process?
    private var fixedStore: ClaudeFixedStore?
    @Published private(set) var rememberClaude = false
    @Published private(set) var claudeRestored = false
    var hasCloudflared: Bool { ClaudeQuickTunnel.executable != nil }

    var fixedRoute: ClaudeFixedStore.Route? {
        guard fixedStore != nil, claudeTunnel == nil, let endpoint = claudeURL else { return nil }
        return ClaudeFixedStore.Route(endpoint: endpoint, port: claudePort)
    }

    func setRememberClaude(_ on: Bool) {
        guard let fixedStore, let route = fixedRoute else { return }
        if on { fixedStore.remember(route) } else { fixedStore.forget() }
        rememberClaude = on
        claudeRestored = false
    }

    private func restoreClaude() {
        guard let service, let fixedStore, let route = fixedStore.route else { return }
        let result = fixedStore.restore(service, route: route)
        if result == .authorized {
            claudePort = route.port
            claudeURL = route.origin + "/mcp"
            claudeRestored = true
        } else {
            startClaude(port: route.port)
            publishClaude(origin: route.origin)
            guard claudeURL != nil else {
                stopClaude()
                claudeError = L("無法恢復固定網址，請確認連接埠可用，再重新啟用連接器。")
                return
            }
            claudeError = result == .storageError
                ? L("無法存取鑰匙圈，請重新授權。固定網址仍可使用。")
                : L("固定網址已恢復，請在 Claude 按「連接」重新授權。")
        }
        rememberClaude = true
    }

    var claudeCode: String? {
        guard let service, claudeURL != nil, let code = nbtv_mcp_claude_code(service), code.pointee != 0 else { return nil }
        return String(cString: code)
    }

    var claudeConnected: Bool {
        guard let service, claudeURL != nil else { return false }
        return nbtv_mcp_claude_connected(service) == 1
    }

    var claudeExpiration: Date? {
        guard let service, claudeURL != nil else { return nil }
        let seconds = nbtv_mcp_claude_remaining_seconds(service)
        return seconds > 0 ? Date(timeIntervalSinceNow: TimeInterval(seconds)) : nil
    }

    var claudeWaiting: Bool {
        guard let service, claudeURL != nil else { return false }
        return nbtv_mcp_claude_waiting(service) == 1
    }

    var claudeLastResponse: Int {
        guard let service, claudeURL != nil else { return 0 }
        return Int(nbtv_mcp_claude_last_response(service))
    }

    func checkClaude(starting: Bool = false) {
        guard let endpoint = claudeURL, checkTask == nil else { return }
        claudeCheck = .checking
        checkTask = Task { @MainActor [weak self] in
            let result = await ClaudeEndpointCheck.run(endpoint, starting: starting)
            guard !Task.isCancelled, let self, self.claudeURL == endpoint else { return }
            self.claudeCheck = result
            self.checkTask = nil
        }
    }

    func startClaude(port: Int) {
        guard claudePort == 0 else { return }
        claudeError = ""
        guard Self.httpPortRange.contains(port) else {
            claudeError = L("請輸入 1024 到 65535 的連接埠。")
            return
        }
        guard let service, nbtv_mcp_claude_start(service, Int32(port)) == 1 else {
            claudeError = L("無法啟用 Claude 連接器，請改用其他連接埠再試。")
            return
        }
        claudePort = port
    }

    func publishClaude(origin: String) {
        guard let service, claudePort != 0, claudeURL == nil else { return }
        let address = origin.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !address.utf8.contains(0), nbtv_mcp_claude_publish(service, address) == 1,
              let url = nbtv_mcp_claude_url(service) else {
            claudeError = L("請輸入完整的公開 HTTPS 網址，不含帳號、密碼或查詢參數。")
            return
        }
        claudeURL = String(cString: url)
        claudeError = ""
        claudeOpeningTunnel = false
    }

    func renewClaude() {
        guard let service, claudeURL != nil else { return }
        claudeRestored = false
        claudeError = ""
        if nbtv_mcp_claude_renew(service) != 1 {
            stopClaude()
            claudeError = L("無法產生新授權碼，已關閉 Claude 連接器。")
        }
    }

    func stopClaude() {
        fixedStore?.forget()
        rememberClaude = false
        claudeRestored = false
        checkTask?.cancel()
        checkTask = nil
        claudeCheck = .untested
        let tunnel = claudeTunnel
        claudeTunnel = nil
        // Keep our own port bound until cloudflared has stopped forwarding to it.
        if let tunnel { ClaudeQuickTunnel.stop(tunnel) }
        if let service, claudePort != 0 { nbtv_mcp_claude_stop(service) }
        claudePort = 0
        claudeOpeningTunnel = false
        claudeURL = nil
        claudeError = ""
    }

    // 僅由確認對話框啟動。停止後抵達的舊行程訊息不可變更下一次連線。
    func startClaudeTunnel() {
        guard claudePort != 0, claudeTunnel == nil, claudeURL == nil else { return }
        claudeError = ""
        claudeOpeningTunnel = true
        do {
            let child = try ClaudeQuickTunnel.start(port: claudePort) { [weak self] process, origin in
                guard let self, self.claudeTunnel === process else { return }
                guard let origin, process.isRunning else { return self.tunnelFailed() }
                self.publishClaude(origin: origin)
                guard self.claudeURL != nil else { return self.tunnelFailed() }
                self.checkClaude(starting: true)
            }
            claudeTunnel = child
            DispatchQueue.main.asyncAfter(deadline: .now() + 45) { [weak self, weak child] in
                guard let self, let child, self.claudeTunnel === child, self.claudeOpeningTunnel else { return }
                self.tunnelFailed()
            }
        } catch { tunnelFailed() }
    }

    private func tunnelFailed() {
        stopClaude()
        claudeError = L("Cloudflare 通道無法使用，已關閉 Claude 連接器。請檢查 cloudflared 和網路後再試。")
    }

    // 只記錄寫入時剪貼簿的版本，不把權杖留在 SwiftUI 狀態或計時器裡。
    private var copiedToken: (board: NSPasteboard, change: Int)?

    func copyHTTPToken(to board: NSPasteboard = .general) -> Bool {
        let item = NSPasteboardItem()
        guard let token = httpToken,
              item.setData(Data(), forType: .init("org.nspasteboard.TransientType")),
              item.setData(Data(), forType: .init("org.nspasteboard.ConcealedType")),
              item.setString(token, forType: .string) else { return false }
        clearCopiedToken()
        let change = board.prepareForNewContents(with: .currentHostOnly)
        guard board.writeObjects([item]) else { return false }
        copiedToken = (board, change)
        DispatchQueue.main.asyncAfter(deadline: .now() + 60) { [weak self] in
            guard self?.copiedToken?.board === board, self?.copiedToken?.change == change else { return }
            self?.clearCopiedToken()
        }
        return true
    }

    private func clearCopiedToken() {
        if let (board, change) = copiedToken, board.changeCount == change { board.clearContents() }
        copiedToken = nil
    }

    /// 僅在正常啟動時由 AppModel.start 安裝。使用發布的值，以便取消權限立即生效。
    func start(settings: AppSettings, instance: String = ReceiveMCP.instance, fixed: ClaudeFixedStore? = nil) {
        stop()
        fixedStore = fixed
        // Changing the next grant must not invalidate an in-flight image response.
        grantObserver = settings.$mcpClaudeDays.dropFirst().sink { [weak self] days in
            guard let service = self?.service else { return }
            nbtv_mcp_claude_set_days(service, Int32(days))
        }
        cacheObserver = settings.$mcpClaudeCacheMinutes.removeDuplicates().dropFirst().sink { [weak self] minutes in
            guard let service = self?.service else { return }
            nbtv_mcp_claude_set_cache_minutes(service, Int32(minutes))
        }
        observer = Publishers.CombineLatest4(settings.$mcpEnabled, settings.$mcpImages, settings.$mcpCallsigns, settings.$mcpNotify)
            .sink { [weak self] enabled, images, callsigns, notify in
                guard let self else { return }
                if !enabled {
                    self.close()
                } else if let service = self.service {
                    nbtv_mcp_permissions(service, images ? 1 : 0, callsigns ? 1 : 0, notify ? 1 : 0)
                } else {
                    self.service = nbtv_mcp_start(instance, images ? 1 : 0, callsigns ? 1 : 0, notify ? 1 : 0)
                    nbtv_mcp_claude_set_days(self.service, Int32(settings.mcpClaudeDays))
                    nbtv_mcp_claude_set_cache_minutes(self.service, Int32(settings.mcpClaudeCacheMinutes))
                    self.restoreClaude()
                }
            }
    }

    private func close() {
        stopClaude()
        stopHTTP()
        if let service { nbtv_mcp_stop(service) }
        service = nil
    }

    func stop(quitting: Bool = false) {
        observer = nil
        grantObserver = nil
        cacheObserver = nil
        if quitting {
            if rememberClaude, let route = fixedRoute, let service {
                fixedStore?.saveOnQuit(service, route: route)
            }
            fixedStore = nil
        }
        close()
        fixedStore = nil
    }

    deinit { stop() }

    func status(synced: Bool, mode: Int = -1, snr: Double = .nan) {
        guard let service else { return }
        nbtv_mcp_status(service, synced ? 1 : 0, Int32(mode), snr)
    }

    func forget(_ id: UUID) {
        guard let service else { return }
        nbtv_mcp_forget(service, id.uuidString)
    }

    func receive(_ frame: AppModel.ReceivedFrame, rgb: Data) {
        guard let service else { return }
        rgb.withUnsafeBytes { bytes in
            nbtv_mcp_receive(service, frame.id.uuidString, Int32(frame.modeID), frame.time.timeIntervalSince1970, frame.snrDb,
                             frame.callsign, Int32(frame.hqGroups), Int32(frame.hqReceived), Int32(frame.image.width),
                             Int32(frame.image.height), bytes.bindMemory(to: UInt8.self).baseAddress, bytes.count)
        }
    }

    /// 只讓 MCP 看見測試色條，畫面中央標示 TEST，不經過收發機或「最近收到」。
    func sendTest() {
        guard let service else { return }
        let rgb = Demo.notificationTestBars()
        nbtv_mcp_receive(service, "test-" + UUID().uuidString, 2, Date().timeIntervalSince1970, .nan,
                         "", 1, 1, 192, 144, rgb, rgb.count)
    }
}

// 僅允許已安裝的 cloudflared。用獨立 HOME 和空白設定，不傳入繼承的環境變數或憑證。
// 公開 HTTPS 網址只從這個子行程的輸出讀取，不寫日誌，也不會存入偏好設定。
private enum ClaudeQuickTunnel {
    static var executable: URL? {
        let fm = FileManager.default
        for path in ["/opt/homebrew/bin/cloudflared", "/usr/local/bin/cloudflared"] {
            let url = URL(fileURLWithPath: path).resolvingSymlinksInPath()
            guard fm.isExecutableFile(atPath: url.path),
                  let attrs = try? fm.attributesOfItem(atPath: url.path),
                  attrs[.type] as? FileAttributeType == .typeRegular,
                  let owner = attrs[.ownerAccountID] as? NSNumber, owner.uint32Value == 0 || owner.uint32Value == geteuid(),
                  let mode = attrs[.posixPermissions] as? NSNumber, mode.intValue & 0o002 == 0 else { continue }
            return url
        }
        return nil
    }

    // cloudflared 的成功訊息有一行「| https://…trycloudflare.com |」。
    // 只接受單一完整 DNS 標籤，拒絕尾隨路徑、參數、使用者資訊或其他網域。
    static func origin(in line: String) -> String? {
        let parts = line.split(separator: "|", omittingEmptySubsequences: false)
        guard parts.count == 3, parts.last?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty == true else { return nil }
        let url = parts[1].trimmingCharacters(in: .whitespaces)
        let prefix = "https://", suffix = ".trycloudflare.com"
        guard url.hasPrefix(prefix), url.hasSuffix(suffix) else { return nil }
        let label = url.dropFirst(prefix.count).dropLast(suffix.count)
        guard (1...63).contains(label.utf8.count), label.first != "-", label.last != "-",
              label.utf8.allSatisfy({ (97...122).contains($0) || (48...57).contains($0) || $0 == 45 }) else { return nil }
        return url
    }

    static func start(port: Int, report: @escaping (Process, String?) -> Void) throws -> Process {
        guard let executable else { throw CocoaError(.fileNoSuchFile) }
        let fm = FileManager.default
        let scratch = fm.temporaryDirectory.appendingPathComponent("nbtv-claude-" + UUID().uuidString)
        try fm.createDirectory(at: scratch, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
        let child = Process(), pipe = Pipe()
        do {
            let config = scratch.appendingPathComponent("config.yml")
            try Data("{}\n".utf8).write(to: config)
            child.executableURL = executable
            child.currentDirectoryURL = scratch
            child.environment = ["HOME": scratch.path, "TMPDIR": scratch.path, "PATH": "/usr/bin:/bin"]
            child.arguments = ["tunnel", "--config", config.path, "--no-autoupdate", "--metrics", "127.0.0.1:0",
                               "--grace-period", "0s", "--no-chunked-encoding", "--url", "http://127.0.0.1:\(port)"]
            child.standardInput = FileHandle.nullDevice
            child.standardOutput = pipe
            child.standardError = pipe
            child.terminationHandler = { process in
                try? fm.removeItem(at: scratch)
                DispatchQueue.main.async { report(process, nil) }
            }
            try child.run()
        } catch {
            try? fm.removeItem(at: scratch)
            throw error
        }
        DispatchQueue.global(qos: .utility).async {
            let input = pipe.fileHandleForReading
            var line = Data(), reported = false
            while true {
                // read(upToCount:) 在管線上可能等到填滿才返回，不能讓短訊息卡到逾時。
                let data = input.availableData
                if data.isEmpty { break }
                // 取得網址後仍要排空管線，避免子行程卡在寫入。
                if reported { continue }
                for byte in data {
                    if byte == 10 {
                        if line.count <= 4096, let url = origin(in: String(decoding: line, as: UTF8.self)) {
                            reported = true
                            DispatchQueue.main.async { report(child, url) }
                            break
                        }
                        line.removeAll(keepingCapacity: true)
                    } else if line.count <= 4096 {
                        line.append(byte)
                    }
                }
            }
        }
        return child
    }

    static func stop(_ child: Process) {
        guard child.isRunning else { return }
        child.terminate()
        // 關閉 App 時也要回收尚未連上的通道，不能依賴主執行緒稍後再處理。
        for _ in 0..<20 {
            if !child.isRunning { return }
            usleep(10_000)
        }
        if child.isRunning { kill(child.processIdentifier, SIGKILL) }
    }
}
