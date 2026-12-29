import AppKit
import Foundation

/// Exercised through the actual AppModel receive path. No real account, network,
/// Bluetooth hardware or Keychain is used in these tests.
enum MuseSelfTest {
    private struct Failure: Error, CustomStringConvertible { let description: String }
    private static func check(_ condition: Bool, _ message: String) throws {
        if !condition { throw Failure(description: message) }
    }

    private final class Stub: MuseVault {
        var saved: MuseCredentials? = MuseCredentials(accessToken: "access", refreshToken: "hatch_refresh:refresh",
            deviceID: "gadget-000001", apiURL: "", noiseHost: "", preferredVMID: "picked", savedAt: 0, sdkToken: "fake")
        var paths = [String]()
        var messages = [(text: String, image: Data?)]()
        var expire = false
        var wake = false
        var uncertain = false
        var disclosure: String?
        var reads = 0
        var failConsent = false

        func pairingInfo() throws -> MusePairingInfo? {
            saved.map { MusePairingInfo(deviceID: $0.deviceID, disclosure: disclosure) }
        }
        func recordConsent() throws {
            guard !failConsent, saved != nil else { throw MuseError.storage }
            disclosure = MusePairingInfo.currentDisclosure
        }
        func load() throws -> MuseCredentials {
            reads += 1
            guard let saved else { throw MuseError.storage }
            return saved
        }
        func store(_ credentials: MuseCredentials, new: Bool) throws { saved = credentials }
        func remove() throws { saved = nil; disclosure = nil }
        func request(_ req: URLRequest) throws -> (Int, Data) {
            guard req.url?.host == "api.muse.ai", let path = req.url?.path else { throw MuseError.server }
            paths.append(path)
            switch path {
            case "/fetch_vms":
                if expire { return (401, Data()) }
                return (200, Data(#"{"vm_list":[{"vm_id":"other","default":true,"vm_auth_token":"a"},{"vm_id":"picked","vm_auth_token":"b"}]}"#.utf8))
            case "/device_token/refresh":
                guard req.value(forHTTPHeaderField: "Authorization") == "Bearer hatch_refresh:refresh",
                      saved?.refreshHoldUntil ?? 0 > 0 else { throw MuseError.credentials }
                expire = false
                return (200, Data(#"{"payload":{"access_token":"new","refresh_token":"new-refresh"}}"#.utf8))
            case "/vm/wake":
                wake = false
                return (200, Data())
            default: throw MuseError.server
            }
        }

        func send(_ vm: String, _ auth: String, _ device: String, _ chat: String, _ text: String, _ image: Data?) throws {
            guard vm == "picked", auth == "b", device == saved?.deviceID, chat == saved?.sessionID else {
                throw MuseError.rejected
            }
            if wake { throw MuseError.sleeping }
            messages.append((text, image))
            if uncertain { throw MuseError.uncertain }
        }
    }

    static func run(_ coffee: Data) throws -> String {
        try MusePairing.selfTest()
        try MuseLink.selfTest()
        let service = Stub()
        let api = MuseAccount(request: { request in try await MainActor.run { try service.request(request) } },
                              send: { vm, auth, device, chat, text, png in
                                  try await MainActor.run { try service.send(vm, auth, device, chat, text, png) }
                              }, wakeDelay: 1_000_000)
        let model = AppModel(settings: AppSettings(store: nil), live: false)
        let muse = model.muse
        muse.start(vault: service, account: api)
        defer { muse.stop() }
        func wait(_ seconds: Double) { RunLoop.main.run(until: Date().addingTimeInterval(seconds)) }
        func finish(_ expected: Int) throws {
            let limit = Date().addingTimeInterval(4)
            while (muse.busy || service.messages.count < expected) && Date() < limit { wait(0.025) }
            try check(!muse.busy && service.messages.count == expected, "通知次數不符，應為 \(expected)，實際 \(service.messages.count)　\(muse.notice)")
        }
        let ordinary = DecodedFrame(modeID: 11, decoded: true, modelMissing: false, headerOK: true,
                                    callsign: "N0CALL", sequence: 1, snrDb: 4.5, offsetHz: 0, rgb: coffee)
        func emit(_ frame: DecodedFrame, replay: Bool = false) {
            model.apply(RxUpdate(frames: [frame], recording: replay))
        }
        try check(muse.paired && !muse.hasAcceptedTerms && !muse.enabled && !muse.shareImages &&
                  !muse.includeCallsign && muse.waitForHQ && muse.interval == 30, "預設值")
        muse.enabled = true
        muse.sendTest()
        emit(ordinary)
        try check(!muse.enabled && service.reads == 0 && !muse.busy, "尚未同意就讀取憑證或傳送")
        service.failConsent = true
        muse.acceptTerms()
        try check(!muse.hasAcceptedTerms && muse.failed, "無法記錄同意仍開放功能")
        service.failConsent = false
        muse.acceptTerms()
        try check(muse.hasAcceptedTerms && !muse.enabled && service.reads == 0, "同意後應保持關閉")
        muse.stop()
        muse.start(vault: service, account: api)
        try check(muse.hasAcceptedTerms && !muse.enabled && !muse.shareImages && service.reads == 0,
                  "同一配對只需同意一次，重啟後通知仍須關閉")
        emit(ordinary)
        muse.enabled = true
        emit(ordinary, replay: true)
        let invalid = DecodedFrame(modeID: 11, decoded: false, modelMissing: false, headerOK: false,
                                  callsign: "", sequence: -1, snrDb: .nan, offsetHz: 0, rgb: nil)
        emit(invalid)
        let idle = CommandLine.arguments.contains("--muse-idle-test") ? 65.0 : 0.15
        wait(idle)
        try check(service.paths.isEmpty && service.messages.isEmpty, "閒置、回放或解碼失敗時發生連線")
        print("[selftest] Muse 模擬配對後閒置 \(idle) 秒，API 0 次，聊天 0 次")
        muse.interval = 0
        emit(ordinary)
        try finish(1)
        try check(service.messages[0].image == nil && !service.messages[0].text.contains("N0CALL") &&
                  service.messages[0].text.contains("4.5 dB"), "未授權傳圖或呼號")
        let tx = CoreTransmitter()
        tx.setCallsign("N0CALL")
        guard tx.setMode(10), tx.setHQGroups(4), let mode = Modes.find(10),
              let rgb = Demo.enlarge(coffee, to: mode.pictureSize), let encoded = tx.encode(rgb: rgb) else {
            throw Failure(description: "無法建立 HQ 測試訊號")
        }
        let samples = Demo.silence(seconds: 0.3) + encoded.samples + tx.finish() + Demo.silence(seconds: 0.5)
        var hq = Demo.receive(samples).flatMap(\.frames)
        try check(hq.count == 4 && hq.allSatisfy(\.decoded), "HQ 解碼失敗")
        let session = UUID()
        for index in hq.indices { hq[index].rxSession = session }
        muse.shareImages = true
        muse.includeCallsign = true
        for frame in hq.dropLast() { emit(frame) }
        try check(!muse.busy && service.messages.count == 1, "HQ 太早傳送")
        emit(hq[3])
        emit(hq[3])
        try finish(2)
        let attached = service.messages[1]
        let image = attached.image.flatMap { NSBitmapImageRep(data: $0) }
        try check(image?.pixelsWide == 288 && image?.pixelsHigh == 216 &&
                  attached.text.contains("N0CALL"), "HQ 圖片或呼號")
        muse.waitForHQ = false
        let other = UUID()
        for i in hq.indices { hq[i].rxSession = other; emit(hq[i]) }
        try finish(3)
        muse.interval = 1
        emit(ordinary)
        emit(ordinary)
        emit(ordinary)
        try finish(4)
        try check(service.messages.last?.text.contains("×3") == true, "連續新圖沒有合併")
        emit(ordinary)
        model.clearRecent(Set(model.history.map(\.id)))
        muse.interval = 0
        try check(!muse.busy && service.messages.count == 4, "清除後仍傳圖")
        service.saved?.preferredVMID = "no-longer-available"
        muse.sendTest()
        try finish(4)
        try check(muse.failed, "指定的 Muse 不存在時不可改送其他對話")
        service.saved?.preferredVMID = "picked"
        service.expire = true
        service.wake = true
        muse.sendTest()
        try finish(5)
        let test = service.messages[4]
        try check(test.text.contains("TEST") && test.image.flatMap { NSBitmapImageRep(data: $0) }?.pixelsWide == 192 &&
                  service.saved?.accessToken == "new" && service.saved?.refreshHoldUntil == 0 &&
                  service.paths.suffix(5) == ["/fetch_vms","/device_token/refresh","/fetch_vms","/vm/wake","/fetch_vms"],
                  "權杖更新或喚醒流程")
        service.uncertain = true
        emit(ordinary)
        try finish(6)
        wait(0.1)
        try check(muse.failed && service.messages.count == 6, "未確認的訊息不得重送")
        service.uncertain = false
        for _ in 0..<4 { emit(ordinary) }
        muse.interval = 1
        try finish(8)
        try check(service.messages.last?.text.contains("×3") == true, "修改通知間隔沒有合併待傳圖片")
        muse.interval = 30
        emit(ordinary)
        muse.suspend()
        try check(!muse.enabled && !muse.shareImages && !muse.includeCallsign, "切換使用者仍在分享")
        muse.interval = 0
        emit(ordinary)
        service.disclosure = "earlier"
        muse.stop()
        muse.start(vault: service, account: api)
        try check(muse.paired && !muse.hasAcceptedTerms, "說明變更後應再次詢問")
        muse.unpair()
        wait(0.1)
        try check(!muse.paired && !muse.enabled && service.saved == nil && service.messages.count == 8,
                  "停用或解除配對後傳送")
        let before = service.paths
        muse.pair(sdkToken: "invalid")
        try check(!muse.hasAcceptedTerms && !muse.failed && !muse.pairing && service.disclosure == nil,
                  "解除配對未清除同意紀錄，或未經同意已開始驗證權杖")
        muse.acceptTerms()
        muse.pair(sdkToken: "invalid")
        try check(muse.failed && !muse.pairing && !muse.paired && service.paths == before, "無效權杖仍啟動配對")
        muse.stop()
        muse.start(vault: service, account: api)
        try check(!muse.hasAcceptedTerms && !muse.paired, "配對未完成仍保留同意紀錄")
        return "首次使用同意、重啟和解除配對、藍牙交替廣播、離線配對協定、訊息回執、閒置零請求、錄音隔離、HQ 去重、分享權限、合併、取圖、更新憑證及休眠喚醒模擬"
    }
}
