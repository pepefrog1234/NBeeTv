import AppKit
import SwiftUI

@MainActor
final class AppUpdater: NSObject, ObservableObject, NSWindowDelegate {
    private enum Phase { case idle, checking, offered, downloading, ready, message }
    @Published private var phase: Phase = .idle
    @Published private(set) var detail = ""
    private var release: MacRelease.Item?
    private var staged: StagedMacUpdate?
    private var location: UpdateLocation?
    private var heldPipe: FileHandle?
    private weak var model: AppModel?
    private var timer: Timer?
    private var panel: NSPanel?
    private var nextCheck = Date.distantPast
    private var postponed: String?
    private var manual = false
    private var waitingForIdle = false

    var offersInstall: Bool { phase == .offered }
    var inProgress: Bool { phase == .downloading || phase == .checking }
    var heading: String {
        if let release, phase == .offered { return L("可更新至 %@", release.version) }
        return L("軟體更新")
    }

    func start(_ model: AppModel) {
        guard timer == nil else { return }
        self.model = model
        // GUI 自動化有自己的期限，不應被正式服務的回覆打斷。
        if ProcessInfo.processInfo.environment.keys.contains(where: { $0.hasPrefix("NBTV_DEBUG_") }) {
            nextCheck = .distantFuture
        }
        if CommandLine.arguments.contains("--update-restored") {
            message(L("新版無法啟動，已重新開啟原有版本。"))
        }
        let timer = Timer(timeInterval: 3, repeats: true) { [weak self] _ in
            Task { @MainActor in self?.tick() }
        }
        RunLoop.main.add(timer, forMode: .common)
        self.timer = timer
    }

    private func tick() {
        guard let model else { return }
        if phase == .ready {
            if !model.busyForUpdate { apply() }
            else if model.scheduleArmed { detail = L("更新已就緒。關閉定時發射後會繼續安裝。") }
            else { detail = L("更新已就緒，收發工作結束後會自動重新開啟 App。") }
            return
        }
        if phase == .offered, waitingForIdle, !model.radioBusyForUpdate {
            waitingForIdle = false
            present()
        }
        if (phase == .idle || phase == .message), Date() >= nextCheck { check(userInitiated: false) }
    }

    func check(userInitiated: Bool) {
        if userInitiated { manual = true }
        if phase == .offered || phase == .downloading || phase == .ready || phase == .checking {
            if userInitiated { present() }
            return
        }
        nextCheck = Date().addingTimeInterval(24 * 3600)
        guard Bundle.main.bundleIdentifier == MacRelease.identifier else {
            if userInitiated { message(L("這個 App 副本使用獨立識別碼。請從發佈頁取得主 App。")) }
            return
        }
        let current = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? ""
        phase = .checking
        detail = L("正在檢查最新正式版本…")
        if userInitiated { present() }
        Task {
            do {
                guard let item = try await MacRelease.check(current) else {
                    if manual { message(L("目前已是最新正式版本。")) } else { phase = .idle }
                    manual = false
                    return
                }
                guard manual || postponed != item.version else { phase = .idle; return }
                let source = Bundle.main.bundleURL
                let location = try await Task.detached(priority: .utility) {
                    try UpdateLocation.choose(for: source, version: item.version)
                }.value
                self.location = location
                release = item
                phase = .offered
                detail = L("同意後會下載、驗證並重新開啟 App。收發或 PTT 測試進行時，會等到結束再安裝。")
                if location.relocated { detail += "\n" + L("目前的位置無法直接更新。將安裝至 %@。", (location.target.path as NSString).abbreviatingWithTildeInPath) }
                waitingForIdle = !manual && (model?.radioBusyForUpdate ?? true)
                if !waitingForIdle { present() }
            } catch {
                if manual { message(error.localizedDescription) } else { phase = .idle }
            }
            manual = false
        }
    }

    func windowWillClose(_ notification: Notification) {
        if phase == .offered { dismiss() }
    }

    func dismiss() {
        if phase == .offered {
            postponed = release?.version
            release = nil
            waitingForIdle = false
            phase = .idle
        }
        panel?.orderOut(nil)
    }

    func accept() {
        guard phase == .offered, let item = release, let location else { return }
        phase = .downloading
        waitingForIdle = false
        detail = L("正在下載並驗證 %@…", item.version)
        let target = Bundle.main.bundleURL
        Task {
            do {
                let stage = try await Task.detached(priority: .utility) {
                    let stage = try StagedMacUpdate(location: location, source: target, version: item.version)
                    do {
                        try await stage.download(item)
                        return stage
                    } catch { stage.discard(); throw error }
                }.value
                staged = stage
                phase = .ready
                detail = L("更新已就緒，收發工作結束後會自動重新開啟 App。")
                if model?.busyForUpdate == false { apply() }
            } catch { message(error.localizedDescription) }
        }
    }

    private func apply() {
        guard let staged, let model, !model.busyForUpdate, heldPipe == nil else { return }
        let target = staged.target.resolvingSymlinksInPath().standardizedFileURL
        let other = NSRunningApplication.runningApplications(withBundleIdentifier: MacRelease.identifier).contains {
            $0.processIdentifier != ProcessInfo.processInfo.processIdentifier &&
            $0.bundleURL?.resolvingSymlinksInPath().standardizedFileURL == target
        }
        if other {
            detail = L("另一個程序也在使用這個 App。關閉該副本後會繼續更新。")
            return
        }
        do {
            // 主執行緒上重查閒置後直接交換，沒有可讓按鈕或定時發射插入的非同步間隔。
            heldPipe = try staged.install()
            panel?.orderOut(nil)
            NSApp.terminate(nil)
        } catch {
            staged.discard()
            self.staged = nil
            message(error.localizedDescription)
        }
    }

    private func message(_ text: String) {
        phase = .message
        detail = text
        present()
    }

    private func present() {
        if panel == nil {
            let panel = NSPanel(contentRect: CGRect(x: 0, y: 0, width: 420, height: 180),
                                styleMask: [.titled, .closable], backing: .buffered, defer: false)
            panel.title = L("軟體更新")
            panel.isReleasedWhenClosed = false
            panel.delegate = self
            panel.contentViewController = NSHostingController(rootView: UpdatePanel(updater: self))
            panel.center()
            self.panel = panel
        }
        panel?.orderFront(nil)
    }
}

private struct UpdatePanel: View {
    @ObservedObject var updater: AppUpdater
    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(updater.heading).font(.headline)
            HStack(spacing: 10) {
                if updater.inProgress { ProgressView().controlSize(.small) }
                Text(updater.detail).fixedSize(horizontal: false, vertical: true)
            }
            HStack {
                Link(L("發佈頁"), destination: MacRelease.page)
                Spacer()
                Button(updater.offersInstall ? L("稍後") : L("關閉")) { updater.dismiss() }
                if updater.offersInstall {
                    Button(L("下載並更新")) { updater.accept() }.keyboardShortcut(.defaultAction)
                }
            }
        }
        .padding(20)
        .frame(width: 420, alignment: .leading)
    }
}
