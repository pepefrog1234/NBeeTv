// 使用者設定，存在 UserDefaults。
import Combine
import Foundation

enum SetupNetworkKind: String { case icom, rigctld }
enum SetupNetworkPTT { case keep, enable, disableMatching }

final class AppSettings: ObservableObject {
    private let store: UserDefaults?

    /// 測試或示範使用記憶體設定時不顯示邀請；舊版本的使用者可從設定重新開啟。
    private(set) var shouldOfferSetup: Bool
    var setupOtherRigID: Int { didSet { store?.set(setupOtherRigID, forKey: "setupOtherRigID") } }
    var setupOtherRigName: String { didSet { store?.set(setupOtherRigName, forKey: "setupOtherRigName") } }
    var setupOtherWiring: String { didSet { store?.set(setupOtherWiring, forKey: "setupOtherWiring") } }
    var setupViaNetwork: Bool { didSet { store?.set(setupViaNetwork, forKey: "setupViaNetwork") } }
    var setupNetworkKindModel: Int { didSet { store?.set(setupNetworkKindModel, forKey: "setupNetworkKindModel") } }
    var setupNetworkKind: SetupNetworkKind? { didSet { store?.set(setupNetworkKind?.rawValue, forKey: "setupNetworkKind") } }
    var setupIcomModel: Int { didSet { store?.set(setupIcomModel, forKey: "setupIcomModel") } }
    var setupIcomHost: String { didSet { store?.set(setupIcomHost, forKey: "setupIcomHost") } }
    var setupIcomPort: String { didSet { store?.set(setupIcomPort, forKey: "setupIcomPort") } }
    var setupIcomUser: String { didSet { store?.set(setupIcomUser, forKey: "setupIcomUser") } }
    // 精靈上次驗證的網路服務可以和真正控制 PTT 的服務不同。
    var setupNetworkHost: String { didSet { store?.set(setupNetworkHost, forKey: "setupNetworkHost") } }
    var setupNetworkPort: String { didSet { store?.set(setupNetworkPort, forKey: "setupNetworkPort") } }
    var setupObservedPort: String { didSet { store?.set(setupObservedPort, forKey: "setupObservedPort") } }
    var setupProfile: String { didSet { store?.set(setupProfile, forKey: "setupProfile") } }

    func acknowledgeSetup() {
        shouldOfferSetup = false
        store?.set(true, forKey: "setupInvitationSeen")
    }

    /// 我的呼號（寫進每張畫面的標頭）
    @Published var callsign: String { didSet { store?.set(callsign, forKey: "callsign") } }
    /// 公開通報須另行開啟。只儲存使用者輸入的頻率，不保留上次開機時電台的讀值。
    @Published var reporterEnabled: Bool { didSet { store?.set(reporterEnabled, forKey: "reporterEnabled") } }
    @Published var hamDVEnabled: Bool { didSet { store?.set(hamDVEnabled, forKey: "hamDVEnabled") } }
    @Published var reporterGrid: String { didSet { store?.set(reporterGrid, forKey: "reporterGrid") } }
    @Published var reporterKHz: String { didSet { store?.set(reporterKHz, forKey: "reporterKHz") } }
    /// 本機的 AI 代理。圖片與呼號分開授權，預設只在啟用服務後通知收圖。
    @Published var mcpEnabled: Bool { didSet { store?.set(mcpEnabled, forKey: "mcpEnabled") } }
    @Published var mcpImages: Bool { didSet { store?.set(mcpImages, forKey: "mcpImages") } }
    @Published var mcpCallsigns: Bool { didSet { store?.set(mcpCallsigns, forKey: "mcpCallsigns") } }
    @Published var mcpNotify: Bool { didSet { store?.set(mcpNotify, forKey: "mcpNotify") } }
    static let claudeDayOptions = [7, 30, 90, 365]
    @Published var mcpClaudeDays: Int { didSet { store?.set(mcpClaudeDays, forKey: "mcpClaudeDays") } }
    /// 只調整 Claude 可讀的收圖時間，與 OAuth 授權期限及其他 MCP 連線分開。
    static let claudeCacheMinuteOptions = [10, 30, 60, 360, 720, 1440]
    @Published var mcpClaudeCacheMinutes: Int { didSet { store?.set(mcpClaudeCacheMinutes, forKey: "mcpClaudeCacheMinutes") } }
    /// 音訊裝置的 UID；空字串表示用系統預設
    @Published var inputDeviceUID: String { didSet { store?.set(inputDeviceUID, forKey: "inputDeviceUID") } }
    @Published var outputDeviceUID: String { didSet { store?.set(outputDeviceUID, forKey: "outputDeviceUID") } }
    /// 輸出音量（dB，−40…0）
    @Published var outputLevelDb: Double { didSet { store?.set(outputLevelDb, forKey: "outputLevelDb") } }
    @Published var pttMode: PTTMode { didSet { store?.set(pttMode.rawValue, forKey: "pttMode") } }
    @Published var serialPort: String { didSet { store?.set(serialPort, forKey: "serialPort") } }
    @Published var serialLine: SerialLine { didSet { store?.set(serialLine.rawValue, forKey: "serialLine") } }
    @Published var rigHost: String { didSet { store?.set(rigHost, forKey: "rigHost") } }
    @Published var rigPort: String { didSet { store?.set(rigPort, forKey: "rigPort") } }
    /// 用電台的 CAT 指令控制 PTT 時的電台型號：Hamlib 的型號編號（0：還沒選）與選的時候看到的名稱（「Icom IC-7300」）。
    /// 名稱另外存一份，沒有裝 Hamlib 的時候畫面上才寫得出選的是哪一部
    @Published var rigModel: Int { didSet { store?.set(rigModel, forKey: "rigModel") } }
    @Published var rigModelName: String { didSet { store?.set(rigModelName, forKey: "rigModelName") } }
    /// CAT 的序列速率（bps）；0：用 Hamlib 替那個型號定的預設
    @Published var serialBaud: Int { didSet { store?.set(serialBaud, forKey: "serialBaud") } }
    /// 發射模式的編號，同時決定接收端搜尋短波或 FM
    @Published var txModeID: Int { didSet { store?.set(txModeID, forKey: "txModeID") } }
    @Published var hqGroups: Int { didSet { store?.set(hqGroups, forKey: "hqGroups") } }
    /// 短波分頻使用單組模型的模式，各自記憶發射選擇。
    @Published var hfSplitSingleModes: Set<Int> {
        didSet { store?.set(hfSplitSingleModes.sorted(), forKey: "hfSplitSingleModes") }
    }
    @Published var sourceKind: SourceKind { didSet { store?.set(sourceKind.rawValue, forKey: "sourceKind") } }
    @Published var scaleMode: ScaleMode { didSet { store?.set(scaleMode.rawValue, forKey: "scaleMode") } }
    @Published var cameraID: String { didSet { store?.set(cameraID, forKey: "cameraID") } }
    @Published var loopVideo: Bool { didSet { store?.set(loopVideo, forKey: "loopVideo") } }
    /// 上次選的影片檔的路徑（空字串：沒有）。下次啟動時自動開啟；定時發射播的就是這個影片
    @Published var videoPath: String { didSet { store?.set(videoPath, forKey: "videoPath") } }
    /// 圖片序列：送完最後一張要不要從第一張再來。沒有勾（預設）就是每張送一次，送完自動停止發射
    @Published var loopImages: Bool { didSet { store?.set(loopImages, forKey: "loopImages") } }
    /// 圖片序列：上次選的那一批圖片的路徑，照發射的順序。下次啟動時自動帶回來（畫面上不直接用到，所以不是 @Published）
    var imagePaths: [String] { didSet { store?.set(imagePaths, forKey: "imagePaths") } }
    /// 定時發射：每隔幾分鐘一次，對齊整點（15 就是每小時的 00、15、30、45 分）。
    /// 開關本身不存在這裡：每次開 app 都是關的，要自己再打開（見 AppModel.scheduleArmed）
    @Published var scheduleIntervalMinutes: Int { didSet { store?.set(scheduleIntervalMinutes, forKey: "scheduleIntervalMinutes") } }
    /// 定時發射：到了時間正在收別人的畫面時，那一次不發射
    @Published var scheduleSkipWhenBusy: Bool { didSet { store?.set(scheduleSkipWhenBusy, forKey: "scheduleSkipWhenBusy") } }
    /// 在收到的畫面與縮圖的左上角標出那一張的訊雜比
    @Published var showFrameSNR: Bool { didSet { store?.set(showFrameSNR, forKey: "showFrameSNR") } }
    /// 把一段畫面存成影片時，在每一張的左上角印上收到它當下的訊雜比（存檔對話框裡的選項，勾了會記住）
    @Published var stampVideoSNR: Bool { didSet { store?.set(stampVideoSNR, forKey: "stampVideoSNR") } }
    /// 畫布：送出去的每一張畫面上要不要印字、印什麼、印在上面還是下面（見 Canvas.swift）
    @Published var canvasEnabled: Bool { didSet { store?.set(canvasEnabled, forKey: "canvasEnabled") } }
    @Published var canvasText: String { didSet { store?.set(canvasText, forKey: "canvasText") } }
    @Published var canvasPosition: CanvasPosition { didSet { store?.set(canvasPosition.rawValue, forKey: "canvasPosition") } }
    /// 舊版的純語音偏好只沿用到發射。首次啟動與無法辨認的值一律自動接收。
    @Published var receiveMode: ReceiveMode { didSet { store?.set(receiveMode.rawValue, forKey: "receiveMode") } }
    /// 發射用的純語音與影像疊加分開記憶。切換時不改影像的版面、語音來源或組數。
    @Published var voiceOnly: Bool { didSet { store?.set(voiceOnly, forKey: "voiceOnly") } }
    @Published var voiceOnlyLayout: VoiceLayout { didSet { store?.set(voiceOnlyLayout.rawValue, forKey: "voiceOnlyLayout") } }
    /// 影像發射時疊加語音，預設關閉。
    @Published var voiceEnabled: Bool { didSet { store?.set(voiceEnabled, forKey: "voiceEnabled") } }
    /// 和語音一起送時的版面：FM 分頻（標準或窄），或短波分頻 V2。舊設定的短波疊加讀成短波分頻 V2（VoiceLayout.stored）。
    private(set) var fmNarrow: Bool
    @Published var voiceLayout: VoiceLayout {
        didSet {
            store?.set(voiceLayout.rawValue, forKey: "voiceLayout")
            // 切到短波更換編解碼器時保留先前選的 FM 影像頻寬。
            if voiceLayout.receiveFamily == .fm {
                fmNarrow = voiceLayout.fmNarrow
                store?.set(fmNarrow, forKey: "voiceFMNarrow")
            }
        }
    }
    @Published var voiceSource: VoiceSource { didSet { store?.set(voiceSource.rawValue, forKey: "voiceSource") } }
    @Published var standardV2OnPause: Bool { didSet { store?.set(standardV2OnPause, forKey: "standardV2OnPause") } }
    /// 發射使用的影像模型世代：過渡期預設舊版（相容現有軟體），可切換新版無版權模型。
    @Published var modelGeneration: ModelGeneration { didSet { store?.set(modelGeneration.rawValue, forKey: "modelGeneration") } }
    /// 是否已經顯示過「舊版模型未來將會被取代」的一次性說明。
    @Published var legacyModelNoticeSeen: Bool { didSet { store?.set(legacyModelNoticeSeen, forKey: "legacyModelNoticeSeen") } }
    /// 開始／停止發射快捷鍵（可自訂，nil 表示停用）。
    @Published var transmitHotkey: KeyShortcut? {
        didSet {
            if let transmitHotkey {
                store?.set(transmitHotkey.encodedString, forKey: "transmitHotkey")
            } else {
                store?.set("", forKey: "transmitHotkey")
            }
        }
    }
    /// 語音用的麥克風與喇叭的 UID；空字串表示用系統預設
    @Published var microphoneUID: String { didSet { store?.set(microphoneUID, forKey: "microphoneUID") } }
    @Published var speakerUID: String { didSet { store?.set(speakerUID, forKey: "speakerUID") } }
    /// 測試用：不是 nil 時，發射用它給的 PTT 驅動，不看 pttMode（自我測試用來確認 PTT 有按下、有放開）。
    var debugPTTDriver: (() -> PTTDriver)?

    /// store 傳 nil 時只存在記憶體裡（示範與測試用）。
    init(store: UserDefaults? = .standard) {
        self.store = store
        setupOtherRigID = store?.integer(forKey: "setupOtherRigID") ?? 0
        setupOtherRigName = store?.string(forKey: "setupOtherRigName") ?? ""
        let legacyWiring = (store?.object(forKey: "setupOtherBuiltin") as? Bool).map { $0 ? "builtin" : "external" }
        setupOtherWiring = store?.string(forKey: "setupOtherWiring") ?? legacyWiring ?? "unsure"
        setupViaNetwork = (store?.object(forKey: "setupViaNetwork") as? Bool) ?? (store?.string(forKey: "pttMode") == PTTMode.rigctld.rawValue)
        setupNetworkKindModel = store?.integer(forKey: "setupNetworkKindModel") ?? 0
        setupNetworkKind = SetupNetworkKind(rawValue: store?.string(forKey: "setupNetworkKind") ?? "")
        setupIcomModel = store?.integer(forKey: "setupIcomModel") ?? 0
        setupIcomHost = store?.string(forKey: "setupIcomHost") ?? ""
        setupIcomPort = store?.string(forKey: "setupIcomPort") ?? "50001"
        setupIcomUser = store?.string(forKey: "setupIcomUser") ?? ""
        setupNetworkHost = store?.string(forKey: "setupNetworkHost") ?? ""
        setupNetworkPort = store?.string(forKey: "setupNetworkPort") ?? "4532"
        setupObservedPort = store?.string(forKey: "setupObservedPort") ?? ""
        setupProfile = store?.string(forKey: "setupProfile") ?? ""
        // 這個 App 的偏好鍵用小寫字母開頭。排除系統自己在 domain 寫的 NS…、Apple… 視窗偏好。
        let domain = Bundle.main.bundleIdentifier.flatMap { store?.persistentDomain(forName: $0) }
        let existingSettings = domain?.keys.contains { $0.first?.isLowercase == true } ?? false
        shouldOfferSetup = store != nil && store?.bool(forKey: "setupInvitationSeen") != true && !existingSettings
        callsign = store?.string(forKey: "callsign") ?? ""
        reporterEnabled = store?.bool(forKey: "reporterEnabled") ?? false
        hamDVEnabled = store?.bool(forKey: "hamDVEnabled") ?? false
        reporterGrid = store?.string(forKey: "reporterGrid") ?? ""
        reporterKHz = store?.string(forKey: "reporterKHz") ?? ""
        mcpEnabled = store?.bool(forKey: "mcpEnabled") ?? false
        mcpImages = store?.bool(forKey: "mcpImages") ?? false
        mcpCallsigns = store?.bool(forKey: "mcpCallsigns") ?? false
        mcpNotify = (store?.object(forKey: "mcpNotify") as? Bool) ?? true
        let days = store?.integer(forKey: "mcpClaudeDays") ?? 0
        mcpClaudeDays = Self.claudeDayOptions.contains(days) ? days : 90
        let minutes = store?.integer(forKey: "mcpClaudeCacheMinutes") ?? 0
        mcpClaudeCacheMinutes = Self.claudeCacheMinuteOptions.contains(minutes) ? minutes : 10
        inputDeviceUID = store?.string(forKey: "inputDeviceUID") ?? ""
        outputDeviceUID = store?.string(forKey: "outputDeviceUID") ?? ""
        // 存著的值不在滑桿的範圍裡（被別的程式或 defaults 指令改過）：夾回範圍；不是數字的不用。
        // 不夾的話，正的值會讓送進電台的訊號削波，nan 會讓每一個取樣都是 nan
        let level = (store?.object(forKey: "outputLevelDb") as? Double) ?? -6
        outputLevelDb = level.isFinite ? min(0, max(-40, level)) : -6
        pttMode = PTTMode(rawValue: store?.string(forKey: "pttMode") ?? "") ?? .none
        serialPort = store?.string(forKey: "serialPort") ?? ""
        serialLine = SerialLine(rawValue: store?.string(forKey: "serialLine") ?? "") ?? .rts
        rigHost = store?.string(forKey: "rigHost") ?? "127.0.0.1"
        rigPort = store?.string(forKey: "rigPort") ?? "4532"
        rigModel = (store?.object(forKey: "rigModel") as? Int) ?? 0
        rigModelName = store?.string(forKey: "rigModelName") ?? ""
        let baud = (store?.object(forKey: "serialBaud") as? Int) ?? 0
        serialBaud = Hamlib.baudRates.contains(baud) ? baud : 0
        let mode = (store?.object(forKey: "txModeID") as? Int) ?? Modes.defaultID
        txModeID = Modes.find(mode) != nil ? mode : Modes.defaultID
        hqGroups = min(11, max(4, (store?.object(forKey: "hqGroups") as? Int) ?? 11))
        if let saved = store?.array(forKey: "hfSplitSingleModes") as? [Int] {
            hfSplitSingleModes = Set(saved).intersection(LearnedModel.singleGroupNames.keys)
        } else {
            hfSplitSingleModes = store?.integer(forKey: "hfSplitGroups") == 1 ? [8] : []
        }
        let initialSourceKind = SourceKind(rawValue: store?.string(forKey: "sourceKind") ?? "") ?? .camera
        sourceKind = initialSourceKind
        scaleMode = ScaleMode(rawValue: store?.string(forKey: "scaleMode") ?? "") ?? .fill
        cameraID = store?.string(forKey: "cameraID") ?? ""
        loopVideo = (store?.object(forKey: "loopVideo") as? Bool) ?? true
        videoPath = store?.string(forKey: "videoPath") ?? ""
        loopImages = (store?.object(forKey: "loopImages") as? Bool) ?? false
        imagePaths = store?.stringArray(forKey: "imagePaths") ?? []
        let interval = (store?.object(forKey: "scheduleIntervalMinutes") as? Int) ?? TransmitSchedule.defaultInterval
        scheduleIntervalMinutes = TransmitSchedule.intervals.contains(interval) ? interval : TransmitSchedule.defaultInterval
        scheduleSkipWhenBusy = (store?.object(forKey: "scheduleSkipWhenBusy") as? Bool) ?? true
        showFrameSNR = (store?.object(forKey: "showFrameSNR") as? Bool) ?? false
        stampVideoSNR = (store?.object(forKey: "stampVideoSNR") as? Bool) ?? false
        canvasEnabled = (store?.object(forKey: "canvasEnabled") as? Bool) ?? false
        canvasText = store?.string(forKey: "canvasText") ?? ""
        canvasPosition = CanvasPosition(rawValue: store?.string(forKey: "canvasPosition") ?? "") ?? .top
        receiveMode = ReceiveMode(rawValue: store?.string(forKey: "receiveMode") ?? "") ?? .automatic
        let enabled = store?.bool(forKey: "voiceEnabled") ?? false
        let layout = VoiceLayout.stored(store?.string(forKey: "voiceLayout")) ?? .standard
        fmNarrow = layout.receiveFamily == .fm ? layout.fmNarrow : (store?.bool(forKey: "voiceFMNarrow") ?? false)
        if layout.voiceOnly {
            // 舊版把純語音存在疊加選單。沒有先前的疊加設定可還原，回到影像時先只送畫面。
            voiceOnly = enabled
            voiceOnlyLayout = layout
            voiceEnabled = false
            voiceLayout = .standard
            store?.set(enabled, forKey: "voiceOnly")
            store?.set(layout.rawValue, forKey: "voiceOnlyLayout")
            store?.set(false, forKey: "voiceEnabled")
            store?.set(VoiceLayout.standard.rawValue, forKey: "voiceLayout")
        } else {
            voiceOnly = store?.bool(forKey: "voiceOnly") ?? false
            let pureLayout = VoiceLayout.stored(store?.string(forKey: "voiceOnlyLayout")) ?? .voiceOnlyV2
            voiceOnlyLayout = pureLayout.voiceOnly ? pureLayout : .voiceOnlyV2
            voiceEnabled = enabled
            voiceLayout = layout
        }
        let loadedVoiceSource = VoiceSource(rawValue: store?.string(forKey: "voiceSource") ?? "") ?? .microphone
        // 鏡頭模式沒有影片音軌，啟動載入時直接鎖定為麥克風。
        voiceSource = initialSourceKind == .camera ? .microphone : loadedVoiceSource
        standardV2OnPause = store?.object(forKey: "standardV2OnPause") as? Bool ?? true
        let storedGen = ModelGeneration(rawValue: store?.string(forKey: "modelGeneration") ?? "") ?? .legacy
        modelGeneration = storedGen == .cleanRoom && !LearnedModel.hasCleanRoomModels ? .legacy : storedGen
        legacyModelNoticeSeen = store?.bool(forKey: "legacyModelNoticeSeen") ?? false
        if let rawHotkey = store?.string(forKey: "transmitHotkey") {
            transmitHotkey = rawHotkey.isEmpty ? nil : KeyShortcut.decode(rawHotkey)
        } else {
            transmitHotkey = KeyShortcut.defaultTransmit
        }
        microphoneUID = store?.string(forKey: "microphoneUID") ?? ""
        speakerUID = store?.string(forKey: "speakerUID") ?? ""
    }

    func preferredNetworkKind(for model: Int?) -> SetupNetworkKind {
        guard SetupRadio.supportsIcomLAN(modelID: model) else { return .rigctld }
        let saved = SetupRadioModel(rawValue: setupProfile)
        let savedID = saved == .other ? setupOtherRigID : saved?.hamlibID
        if let setupNetworkKind, setupNetworkKindModel == model { return setupNetworkKind }
        // 已使用舊版網路精靈或手動設定 rigctld 的使用者可以繼續使用原本的控制服務。
        if setupNetworkKind == nil && savedID == model && (setupViaNetwork || pttMode == .rigctld) { return .rigctld }
        if saved == nil && pttMode == .rigctld && (rigModel == 0 || rigModel == model) { return .rigctld }
        return .icom
    }

    func saveVerifiedIcom(_ link: SetupIcomLANLink, username: String) {
        setupIcomModel = link.modelID
        setupIcomHost = link.host
        setupIcomPort = String(link.port)
        setupIcomUser = username
    }

    func networkPTTMatches(host: String, port: Int) -> Bool {
        func canonical(_ text: String) -> String {
            text.trimmingCharacters(in: .whitespacesAndNewlines).trimmingCharacters(in: CharacterSet(charactersIn: "[]")).lowercased()
        }
        return pttMode == .rigctld && canonical(rigHost) == canonical(host) && Int(rigPort) == port
    }

    /// 精靈已經讀回頻率，且使用者按下儲存。原先用另一個 rigctld 的 PTT 時，勾選後才切到新服務。
    func saveVerifiedNetwork(host: String, port: Int, ptt: SetupNetworkPTT) {
        setupNetworkHost = host
        setupNetworkPort = String(port)
        let matching = networkPTTMatches(host: host, port: port)
        if pttMode != .rigctld || ptt == .enable || matching {
            rigHost = host
            rigPort = String(port)
        }
        if ptt == .enable { pttMode = .rigctld }
        if ptt == .disableMatching && matching { pttMode = .none }
    }

    /// 底列與設定視窗顯示的 PTT 說明
    var pttSummary: String {
        switch pttMode {
        case .none: return L("不控制（VOX）")
        case .serial: return L("序列埠 %@", serialLine.title)
        case .cat: return rigModel > 0 ? "CAT \(rigModelTitle)" : L("CAT（還沒選電台型號）")
        case .rigctld: return "rigctld \(rigHost):\(rigPort)"
        }
    }

    /// 選的電台型號的名稱；還沒選的時候是空的
    var rigModelTitle: String {
        guard rigModel > 0 else { return "" }
        return rigModelName.isEmpty ? L("型號 %d", rigModel) : rigModelName
    }

    /// 畫布目前的內容；沒有打開（或沒有字）的時候是 nil
    var canvasStyle: CanvasStyle? {
        let text = canvasText.trimmingCharacters(in: .whitespacesAndNewlines)
        return canvasEnabled && !text.isEmpty ? CanvasStyle(text: text, position: canvasPosition) : nil
    }

    func makePTTDriver() -> PTTDriver {
        if let debugPTTDriver { return debugPTTDriver() }
        switch pttMode {
        case .none: return NoPTT()
        case .serial: return SerialPTT(path: serialPort, line: serialLine)
        case .cat: return HamlibPTT(model: rigModel, port: serialPort, baud: serialBaud)
        case .rigctld: return RigctldPTT(host: rigHost, port: rigPort)
        }
    }

    var outputGain: Float { Float(pow(10.0, outputLevelDb / 20.0)) }
}
