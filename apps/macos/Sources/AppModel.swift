// 介面的狀態與收發流程。這個物件只在主執行緒上使用；
// 花時間的事（影像編碼、PTT、縮圖）丟到各自的背景佇列，做完再回主執行緒。
import CNBTV
import AppKit
import AVFoundation
import Combine
import CoreAudio
import CoreGraphics
import Foundation
import UniformTypeIdentifiers

/// 給其他執行緒（鏡頭的回呼）放最新一格畫面用的盒子。
final class LatestFrameBox {
    private let lock = NSLock()
    private var buffer: CVPixelBuffer?
    private var turns = 0
    private var counter = 0
    private var cameraEnabled = false

    /// 換來源時呼叫：清掉舊的畫面，並決定之後收不收鏡頭的畫面
    /// （停止擷取之後，鏡頭的回呼還可能再來幾格，不能讓它蓋掉新來源的畫面）。
    func reset(acceptCamera: Bool) {
        lock.lock()
        buffer = nil
        turns = 0
        counter += 1
        cameraEnabled = acceptCamera
        lock.unlock()
    }

    /// 鏡頭的回呼用（在鏡頭的佇列上）。
    func setFromCamera(_ newBuffer: CVPixelBuffer) {
        lock.lock()
        if cameraEnabled {
            buffer = newBuffer
            turns = 0
            counter += 1
        }
        lock.unlock()
    }

    /// turns：這一格要順時針轉幾個 90 度才是正的（影片檔才會不是 0）。
    func set(_ newBuffer: CVPixelBuffer?, turns newTurns: Int = 0) {
        lock.lock()
        buffer = newBuffer
        turns = newTurns
        counter += 1
        lock.unlock()
    }

    func get() -> (buffer: CVPixelBuffer?, turns: Int, version: Int) {
        lock.lock()
        defer { lock.unlock() }
        return (buffer, turns, counter)
    }
}

/// 存影片的對話框下方的選項（NSSavePanel 的 accessoryView）：一個核取方塊「在每一張的左上角印上訊雜比」。
/// 勾不勾當下就記進設定，下一次存影片時沿用；存檔時照設定決定要不要印（見 AppModel.exportSequence）。
/// 用系統自己的核取方塊：它是放在系統畫的對話框裡的，外觀跟著對話框。
final class VideoSaveOptions: NSObject {
    let view: NSView
    let stampBox: NSButton
    private let settings: AppSettings

    init(settings: AppSettings) {
        self.settings = settings
        stampBox = NSButton(checkboxWithTitle: L("在影片左上角標示日期、影像 SNR、模型與語音 SNR"), target: nil, action: nil)
        stampBox.state = settings.stampVideoSNR ? .on : .off
        stampBox.sizeToFit()
        let fitting = stampBox.fittingSize
        let size = NSSize(width: ceil(max(stampBox.frame.width, fitting.width)),
                          height: ceil(max(stampBox.frame.height, fitting.height)))
        stampBox.setFrameSize(size)
        view = NSView(frame: NSRect(x: 0, y: 0, width: size.width + 40, height: size.height + 20))
        stampBox.setFrameOrigin(NSPoint(x: 20, y: 10))
        view.addSubview(stampBox)
        super.init()
        stampBox.target = self
        stampBox.action = #selector(toggled)
    }

    @objc private func toggled() {
        settings.stampVideoSNR = stampBox.state == .on
    }
}

final class AppModel: ObservableObject {
    enum LastResult { case none, ok, failed, modelMissing }
    enum TxPhase { case idle, starting, transmitting, stopping }

    /// 收到的一張畫面。
    struct ReceivedFrame: Identifiable {
        var id = UUID()
        let image: CGImage
        let modeID: Int
        let callsign: String
        var contactTag: ContactTag?
        let sequence: Int    // 幀序號；不知道時是 -1
        var hqGroups = 0
        var hqReceived = 0
        var hqReceptionID: UInt64? = nil
        var airtimeFactor = 1.0
        var decodedModelID: UInt32 = 0
        var airStart: Date?
        var rxSession: UUID?
        var receivedSpeech: ReceivedSpeechWindow?
        let time: Date
        let snrDb: Double    // 收到這一張時接收機量到的訊雜比（3 kHz 雜訊頻寬）
        var radeV2SnrDb: Double?
        var noraV2SnrDb: Double?

        /// 實收畫面使用核心回報的解碼權重。示範資料未記錄識別碼時，沿用該模式的預設。
        var modelName: String {
            if decodedModelID != 0 { return LearnedModel.namesByID[decodedModelID] ?? String(format: "%08X", decodedModelID) }
            if hqGroups == 1, let name = LearnedModel.singleGroupNames[modeID] { return name }
            return Modes.find(modeID)?.modelName ?? ""
        }
        var pictureSeconds: Double {
            (Modes.find(modeID)?.pictureSeconds(groups: hqGroups) ?? 1) * airtimeFactor
        }
        var snrStamp: String {
            let snr = "SNR " + AppModel.snrText(snrDb)
            return modelName.isEmpty ? snr : snr + " · " + modelName
        }
        private static let videoDateFormatter: DateFormatter = {
            let formatter = DateFormatter()
            formatter.locale = Locale(identifier: "en_US_POSIX")
            formatter.timeZone = .autoupdatingCurrent
            formatter.dateFormat = "yyyy-MM-dd"
            return formatter
        }()

        var videoSNRStamp: String {
            let label = Self.videoDateFormatter.string(from: time) + " · " + snrStamp
            if let noraV2SnrDb, noraV2SnrDb.isFinite { return label + " · NORA V2 SNR " + AppModel.snrText(noraV2SnrDb) }
            guard let radeV2SnrDb, radeV2SnrDb.isFinite else { return label }
            return label + " · RADE V2 SNR " + AppModel.snrText(radeV2SnrDb)
        }
    }

    @Published var setupWizardOpen = false
    var canOpenSetup: Bool {
        !setupWizardOpen && txPhase == .idle && !pttTesting && !catBusy && !scheduleArmed && !scheduledRun && pttWarning == nil
    }

    let settings: AppSettings
    /// false 時不碰任何裝置（算示範圖用）。
    let live: Bool
    private let allowReporting: Bool
    let mcp = ReceiveMCP()
    let muse = MuseNotifier()
    private var reporter: OpaquePointer?
    private var hamDVReporter: OpaquePointer?
    @Published private var hamDVStatus = NBTV_REPORTER_OFF
    @Published private var hamDVLayout: VoiceLayout?
    // 自動接收時只保留模式，不保存呼號或重送舊收訊。nil 版面代表正在收影像或分頻語音。
    private var hamDVRecent: (layout: VoiceLayout?, until: DispatchTime, hz: Int64, preset: VoiceLayout?)?
    // 已排入解碼或介面佇列的舊音訊，不可在換頻或剛啟用時當成新收訊。
    private var hamDVSince = DispatchTime.now()
    private var reporterSleeping = false
    var reporterEditing = false
    @Published private var reporterStatus = NBTV_REPORTER_OFF
    @Published private(set) var reporterPublicMessage = String(cString: nbtv_reporter_default_message())
    @Published private var reporterCAT: (target: CATTarget, hz: Int64)?
    /// 由 CAT 偵測到的電台目前模式（NBTV_CAT_*）；切換 CAT 目標或停用 CAT 時歸零。
    @Published var catRigMode: Int = 0
    /// 偵測到電台為 LSB／LSB-D 時，於主畫面下方顯示提醒。
    var lsbWarningText: String? {
        guard settings.pttMode.usesCAT, CATTarget.isLSB(catRigMode) else { return nil }
        return catRigMode == NBTV_CAT_PKTLSB
            ? L("偵測到電台目前為 LSB-D 模式，NBeeTV 短波請切換為 USB／USB-D。")
            : L("偵測到電台目前為 LSB 模式，NBeeTV 短波請切換為 USB／USB-D。")
    }
    /// 新舊模型過渡期：首次使用舊版模型時顯示的一次性取代預告（非阻塞橫幅）。
    @Published var showLegacyModelNotice = false
    /// 鏡頭模式固定鎖定語音來源為麥克風。
    var voiceSourceLockedToMicrophone: Bool { settings.sourceKind == .camera }
    var reporterSettingsOpen = false
    var openSpotSources: Set<SpotSource> = []
    var spotsOpen: Bool { !openSpotSources.isEmpty }
    var reporterFrequencyFocused = false
    private var reporterRead: Progress?
    private var reporterTarget: CATTarget?
    private var reporterVoice = false
    private var reporterNeedsRead = false
    private var reporterReadAfter = 0.0
    private var catModeRead: Progress?
    private var catModeReadAfter = 0.0
    private var catModeNeedsRead = false
    private var catModeTarget: CATTarget?

    // 接收
    @Published var synced = false
    @Published var syncCallsign = ""
    @Published var snrDb: Double?
    @Published var offsetHz: Double?
    @Published var rxModeID: Int?
    @Published var lastResult: LastResult = .none
    @Published var inputLevelDb = -120.0
    @Published var history: [ReceivedFrame] = []
    @Published var selectedID: UUID?
    @Published private(set) var choosingFrames = false
    @Published private(set) var chosenFrameIDs: Set<UUID> = []
    @Published var waterfall: CGImage?
    /// 正在把一段畫面存成影片檔（見 saveDisplayedSequence）
    @Published private(set) var exportingVideo = false

    enum TransmitMode: Equatable {
        case picture, voice(VoiceLayout)
        static let voiceV1 = Self.voice(.voiceOnlyV1)
        static let voiceV2 = Self.voice(.voiceOnlyV2)
    }

    // 發射
    @Published var txPhase: TxPhase = .idle
    @Published private(set) var txContactTag: ContactTag?

    func toggleContactTag(_ tag: ContactTag) {
        guard txPhase != .stopping else { return }
        txContactTag = txContactTag == tag ? nil : tag
    }
    @Published var txModeID = Modes.defaultID
    @Published var txElapsed = 0.0
    @Published var txFramesSent = 0
    @Published var txFrameNumber = 0
    @Published var txFrameProgress = 0.0
    @Published var txPreview: CGImage?
    @Published private(set) var txWaveform: [TxWaveformBin] = []
    private var txWaveformVersion: UInt64 = 0
    private enum PictureTransmission { case sending, draining, switchingVoice, voiceOnly }
    @Published private var pictureTransmission = PictureTransmission.sending
    private var txHasPictureSession = false
    private var txPictureVoiceLayout: VoiceLayout?
    private var txPictureVoiceSource: VoiceSource = .microphone
    private var txHasHotSwitched = false
    private var hotSwitchTarget: TransmitMode?
    private var hotSwitchTransmitterReady = true
    private var txCameraWarmupAttempts = 0
    var switchingPauseVoice: Bool { pictureTransmission == .switchingVoice }
    var picturePausePending: Bool { pictureTransmission == .draining || switchingPauseVoice }
    var picturePaused: Bool { pictureTransmission == .voiceOnly && txHasPictureSession }
    private(set) var usesStandardPauseVoice = false
    private var voiceSwitchEnd: Int64 = 0
    var canPausePicture: Bool {
        txPhase == .transmitting && !scheduledRun && txHasPictureSession &&
            (txPictureVoiceLayout?.hfSplit == true || txPictureVoiceLayout?.splitNora == true) &&
            txPictureVoiceSource == .microphone && txVoiceActive && !txVoiceFinished && !picturePausePending
    }
    var canHotSwitch: Bool {
        Voice.available && txPhase == .transmitting && !scheduledRun &&
            (pictureTransmission == .sending || pictureTransmission == .voiceOnly)
    }
    var canEditPictureOverlay: Bool {
        if txPhase == .idle { return canSwitchVoice && !pureVoiceSelected }
        return canHotSwitch && activeTransmitMode == .picture
    }
    var isReconfiguringPictureOverlay: Bool {
        txPhase == .transmitting && pictureTransmission == .draining && hotSwitchTarget == .picture
    }
    var canHotSwitchToPicture: Bool {
        guard Modes.find(txHasPictureSession ? txModeID : settings.txModeID) != nil else { return false }
        if !live || txHasPictureSession || lastSourceRGB != nil || latestFrame.get().buffer != nil { return true }
        switch settings.sourceKind {
        case .camera: return !cameras.isEmpty
        case .video: return videoName != nil
        case .images: return !imageFiles.isEmpty
        }
    }
    var activeTransmitMode: TransmitMode {
        if txPhase == .idle {
            guard pureVoiceSelected else { return .picture }
            return .voice(settings.voiceOnlyLayout)
        }
        if pictureTransmission == .voiceOnly {
            if let layout = txVoiceLayout, layout.voiceOnly { return .voice(layout) }
            return .voice(txPictureVoiceLayout?.splitVoice ?? .voiceOnlyV2)
        }
        return .picture
    }

    // 發射來源
    @Published var sourcePreview: CGImage?
    @Published var sourceSize: CGSize?
    @Published var sourceMessage: String?
    @Published var cameras: [CameraInfo] = []
    @Published var videoName: String?
    @Published var videoDuration = 0.0
    @Published var videoPosition = 0.0
    @Published var videoPlaying = false
    /// 圖片序列：要送的圖片檔，照發射的順序。空的就是還沒選
    @Published private(set) var imageFiles: [URL] = []
    /// 圖片序列：下一張要送的是第幾張（0 起算）。右側欄的預覽就是這一張
    @Published private(set) var imageIndex = 0

    // 定時發射（流程見後面「定時發射」那一段）
    /// 開關。不存進設定：每次開 app 都是關的，要自己再打開，重開 app 之後才不會在沒有人注意的時候自己發射。
    @Published private(set) var scheduleArmed = false
    /// 下一次的時刻；沒開的時候是 nil
    @Published private(set) var scheduleNextFire: Date?
    /// 離下一次還有幾秒。只在最後一分鐘裡有值（畫面上倒數用）
    @Published private(set) var scheduleCountdown: Int?
    /// 最近一次到時間的結果：「12:00 送出 37 張」「12:15 沒有發射：正在發射」。開關關掉之後也留著
    @Published private(set) var scheduleLastEvent: String?
    /// 目前這一次發射是定時發射開始的
    @Published private(set) var scheduledRun = false
    /// 定時發射的面板是否開著
    @Published var showScheduleMenu = false

    // 裝置
    @Published var inputDevices: [AudioDevice] = []
    @Published var outputDevices: [AudioDevice] = []
    @Published var serialPorts: [String] = []
    @Published var inputDeviceName = "—"
    @Published var outputDeviceName = "—"
    // 同時送語音（見 Voice.swift）
    @Published var microphoneName = "—"
    @Published var speakerName = "—"
    @Published private(set) var speakerWarning: String?
    private var missedVoice = false
    private var voiceStatusExpiry: DispatchTime?
    @Published var voiceRxSynced = false     // 收到的訊號裡有語音，而且同步到了
    @Published var voiceRxSnrDb: Double?     // 那時候語音的訊雜比
    @Published private(set) var voiceRxTuning: VoiceTuning?
    @Published private(set) var detectedPureVoice: VoiceLayout?
    @Published var voiceTxOn = false         // 這一次發射正在送語音（麥克風那一條路開起來了）
    @Published var voiceTxLevelDb: Double?   // 麥克風輸入均方根或影片進編碼器的峰值（dBFS）
    /// 要讓使用者看到的訊息（裝置或 PTT 出錯等），顯示在底列。
    @Published private(set) var signalFiles: [Bool: URL] = [:]
    @Published var notice: String?
    /// PTT 的指令沒有成功、電台可能還按著發射時的警告（主視窗疊一條顯示，要使用者自己按掉，見 PTTWarningBanner）；平常是 nil。
    @Published var pttWarning: String?
    @Published private(set) var pttTesting = false
    @Published private(set) var catBusy = false
    @Published private var pendingPTTReleases = 0
    var hasPendingPTTReleases: Bool { pendingPTTReleases > 0 }
    @Published private(set) var pttTestStatus: String?
    private var pttTestCancel: DispatchSemaphore?
    /// 發射模式的選單是否開著
    @Published var showModeMenu = false

    /// 開發用：重要的流程轉折會經由它印出來（見 NBTVApp.swift 的 DebugOptions）。
    static var trace: ((String) -> Void)?

    let waterfallStore = WaterfallStore()
    private let engine: RadioEngine?
    private let camera = CameraSource()
    private let video = VideoFileSource()
    private let images = ImageSequenceSource()   // 只在 previewQueue 上使用
    /// 圖片序列的預覽是照什麼算出來的：哪一張、哪一種縮放方式、哪一版的畫布。和現在該有的不同就重算（見 refreshImagePreview）
    private struct ImagePreviewKey: Equatable {
        let url: URL
        let scale: ScaleMode
        let canvas: Int
        let size: PictureSize   // 送出的畫面大小（跟著發射模式）
    }
    private var imagePreviewKey: ImagePreviewKey?
    private var imagePreviewLoading = false
    private let latestFrame = LatestFrameBox()
    private var previewVersion = -1
    private var previewScale: ScaleMode?
    private var previewPicture: PictureSize?   // 預覽是照多大的畫面算的：換到畫面大小不同的模式時要重算
    // 畫布（印在送出畫面上的字）：圖層照設定與畫面的大小算好留著，改了才重算（見 currentCanvas）
    private var canvasLayer: CanvasLayer?
    private var canvasBuilt: CanvasStyle?
    private var canvasBuiltPicture: PictureSize?
    private var canvasVersion = 0
    private var previewCanvasVersion = 0
    private var previewTime = Date.distantPast
    private var sourceEpoch = 0   // 每換一次來源加一；換來源之前開始算的預覽晚到時靠它認出來

    // 畫面每 0.1 秒更新一次（uiTick）。其他佇列與計時器的結果先放在這裡，到時候一起反映到 @Published 的屬性上：
    // 每改一次，整個視窗就要重排一次，一秒重排幾十次很浪費。
    private var queuedUpdates: [RxUpdate] = []
    private var queuedMonitorRows: [[Float]] = []
    /// 解錄音檔的進度與結果（見「解錄音檔」）。沒有在解、也沒有結果要顯示時是 nil
    @Published private(set) var recordingDecode: RecordingDecode?
    private let recordingQueue = DispatchQueue(label: "nbtv.recording", qos: .userInitiated)
    private var recordingStop: RecordingStopFlag?
    /// 正在解的那一個錄音檔：這一次接收的編號（RadioEngine.beginRecording）與收到的畫面帶的 rxSession。
    /// 還在開檔（見 startNextRecording）的時候是 nil
    private var recordingSession: (generation: Int, session: UUID)?
    /// 第幾次開錄音檔。開檔在背景做；回來時對不上，就是這段時間已經按了停止，那一次不算
    private var recordingOpenGeneration = 0
    private static let recordingOpenQueue = DispatchQueue(label: "nbtv.recording.open", qos: .userInitiated, attributes: .concurrent)
    private var pendingPreview: (image: CGImage?, size: CGSize)?
    private struct TransmitDisplay {
        let tag: ContactTag?
        let number: Int
        let preview: CGImage?
        let progress: Double
        let sent: Int
        var elapsed: Double
    }
    private var txDisplay: TransmitDisplay?
    var onAirContactTag: ContactTag? { txDisplay?.tag }
    private var lastSourceRGB: Data?
    private var scrubbing = false
    private let previewQueue = DispatchQueue(label: "nbtv.preview", qos: .userInitiated)
    private let exportQueue = DispatchQueue(label: "nbtv.export", qos: .userInitiated)
    private var uiTimer: Timer?
    private var deviceTimer: Timer?
    private var cancellables = Set<AnyCancellable>()
    private var receiveWanted = false           // 已經取得麥克風權限，應該要在接收
    private var activeInputID: AudioDeviceID?   // 目前收音的裝置；沒有開成功時是 nil
    private var activeInputRate = 0.0           // 開始接收時那個裝置的取樣率
    private var activeSpeakerID: AudioDeviceID?
    private var activeSpeakerRate = 0.0

    // 發射流程
    private struct OnAirFrame {
        let tag: ContactTag?
        let start: Int64
        var end: Int64
        let samples: [Float]
        var preview: CGImage?   // 預覽另外解的模式（ModeInfo.previewApart）排進來時還沒有，解好了才補上
        let number: Int
        let image: URL?   // 來源是圖片序列時，這一張是哪一個圖片檔
    }
    /// 取來源的一格的結果（見 captureSourceFrame）。
    private struct SourceCapture {
        var rgb: Data?         // 縮成送出的大小的畫面，還沒有印上畫布的字；來源沒有畫面時是 nil
        var last = false       // 來源到此為止：只播一次的影片播完了（這是它的最後一格），或圖片序列已經沒有圖片可以送（這時 rgb 是 nil）
        var image: URL? = nil  // 圖片序列：這一格是哪一個圖片檔
    }
    private let transmitter = CoreTransmitter()  // 只在 txQueue 上使用
    private let txQueue = DispatchQueue(label: "nbtv.tx", qos: .userInitiated)
    // 預覽另外解的模式（ModeInfo.previewApart；現在是模式 4）：「對方看到的畫面」在這條佇列上解，不擋住編碼的那一條。
    // 一次只解一張。上一張還沒解完又排進新的一張，等著的那一張就換成新的（電腦慢的時候預覽跳著更新，發射不受影響）。
    private let txPreviewQueue = DispatchQueue(label: "nbtv.txpreview", qos: .userInitiated)
    private var txPreviewBusy = false
    private var txPreviewActiveNumber: Int? // 撤回預排的圖片時清掉，以免把舊預覽套到取代它的同號圖片
    private var txPreviewWaiting: (values: [Float], modeID: Int, generation: ModelGeneration, number: Int, session: Int)?
    private var txModelGeneration: ModelGeneration = .legacy
    private let pttQueue = DispatchQueue(label: "nbtv.ptt", qos: .userInitiated)
    private var pttDriver: PTTDriver?
    private var onAir: [OnAirFrame] = []
    private let voicePath = VoiceTransmitPath()
    private(set) var txVoiceSource: VoiceSource = .microphone
    @Published private(set) var txVoiceLayout: VoiceLayout?   // 這一次發射是和語音一起送的話，用的是哪一種版面；不是的話是 nil
    private var txVoiceActive = false         // 語音那一條路真的開起來了（麥克風開不了的話畫面照送，只是沒有語音）
    private var txVoiceFinished = false       // 這一次發射的語音已經收尾了
    private var txSession = 0           // 每次開始或結束發射就加一；晚到的非同步結果靠它認出自己已經過期
    private var txLead: Int64 = 0       // 開頭的靜音（等電台切到發射）
    private var txEnd: Int64 = 0        // 已排進輸出佇列的最後位置
    private var txMonitored: Int64 = 0  // 已交給頻譜分析的位置
    private var txNextNumber = 1
    private var txPreparing = false
    private var txTailState = 0         // 0：還沒排尾巴，1：正在取，2：已排入
    private var txShortenedPicture = false
    private var resumeVideoAfterPause = false
    private var pictureGeneration = 0   // 暫停前仍在讀圖的工作，不可在恢復後排入舊圖
    private var txLastRGB: Data?        // 這次發射最近送出的那一格；來源一時沒有畫面時重送它
    private var txPendingImage: URL?    // 圖片序列：已經取走、正在編碼，還沒排進輸出佇列的那一張（見 putBackImage）
    private var txLastImageQueued = false  // 圖片序列最後一張排好了，輪到它播時自動收尾
    private var imageSelectionRevision = 0  // 使用者更換位置或檔案時更新；自動前進不算
    private var txImageStyle: (scale: ScaleMode, canvas: Int)?  // 預排圖片的縮放與畫布版本，清空可取消還在編的圖片
    private var txTimer: Timer?
    private var txTap: DebugTap.Stream?        // 除錯用：排進輸出佇列的取樣原樣記到檔案（見 DebugTap）
    private var txTapLogged = Date.distantPast

    // 定時發射
    /// 現在幾點。測試時換成假的時鐘，不必真的等到整點。
    var clock: () -> Date = { Date() }
    private var scheduleLabel = ""                   // 這一次定時發射的時刻（「12:15」）
    private var scheduleRestoreSource: SourceKind?   // 定時發射結束後要換回去的來源；不必換時是 nil
    private var scheduleLimit: Double?               // 這一次定時發射最多送幾秒；超過就自動停止（見 fireSchedule）
    private var scheduleCutShort = false             // 這一次是超過上限、自動停下來的
    private var scheduleActivity: NSObjectProtocol?  // 開著的時候握著：不讓電腦因為閒置而睡眠
    private var lastSignalTime = Date.distantPast    // 接收機最近一次同步著（或交出畫面）是什麼時候，見 receivingSomeone
    /// 到了時間卻晚了這麼久才輪到（電腦剛從睡眠醒來、時鐘被往前調）：那一次不發射
    static let scheduleLateLimit = 5.0
    /// 定時發射最多送「影片的長度＋兩張＋這麼多秒」。正常是影片播完再送一到兩張就結束；影片卡住、
    /// 或中途被換成別的來源時，旁邊沒有人按停止，靠這個上限收尾。（測試時改小）
    static var scheduleMarginSeconds = 5.0

    static let pttLeadSeconds = 0.3      // 按下 PTT 後等多久才開始送音訊
    /// 輸出裝置超過這麼多秒沒有來取取樣，就當成它壞了（被拔掉、沒有回應）：立刻停止發射、放開 PTT。
    /// 發射的每一步都是照「已經播到哪裡」在走的，裝置不來取就永遠等不到，PTT 會一直按著。（測試時改小）
    static var outputStallSeconds = 3.0
    /// 發射中下一張一直準備不出來（讀圖卡在沒有回應的網路磁碟、雲端的檔案下載不下來），輸出佇列已經播完，
    /// 電台按著 PTT 卻沒有東西可送：空了這麼多秒就停止發射、放開 PTT。和語音一起送的時候不算（語音還在送）。（測試時改小）
    static var deadAirSeconds = 10.0
    /// 按了停止之後，還在準備的那一張（本來就不會送了）最多再等這麼久；到了就直接收尾。
    /// 不然準備的那一步卡住的時候，按一次停止永遠結束不了，只能再按一次「立刻停止」。
    static let stopGraceSeconds = 1.0
    /// 排進輸出佇列的都播完了、後面沒有東西接上，是從什麼時候開始的（系統開機後的秒數）；沒有這個情形時是負的
    private var txVoicePlayed: Int64 = 0
    private var txVoiceProgressAt = 0.0
    private var txDrySince = -1.0
    /// 「結束發射中」要過這麼久，再按一次發射鈕才算「立刻停止」（免得連按兩下就把最後一張切掉）
    static let abortGuardSeconds = 0.5
    private var txPulledFrames: Int64 = -1   // 最近一次看到輸出裝置總共取了幾格
    private var txPulledAt = 0.0             // 那個數字從什麼時候起沒再變（系統開機後的秒數，不受時鐘調整影響）
    private var txStoppingAt = 0.0           // 什麼時候進到「結束發射中」
    static let prepareLeadSeconds = 0.6  // 目前這張剩多久時開始準備下一張（至少）
    /// 最近準備一張（取畫面＋編碼）花了多久；偶爾特別慢的一次會讓它維持高一陣子。
    private var txPrepareSeconds = 0.0
    /// 目前這張剩多久時開始準備下一張。大型網路的編碼加預覽在慢的機器上可能要大半秒，
    /// 所以照實際花的時間提早，下一張才趕得及在目前這張播完之前排進去。
    private var prepareLead: Double { max(AppModel.prepareLeadSeconds, txPrepareSeconds * 1.5 + 0.25) }
    /// 「最近收到」最多留幾張（都在記憶體裡，一張約 23 KB）；超過就丟掉最舊的。
    static let historyLimit = 5000

    init(settings: AppSettings, live: Bool, allowReporting: Bool = false) {
        self.settings = settings
        self.live = live
        self.allowReporting = live && allowReporting
        engine = live ? RadioEngine() : nil
        txModeID = settings.txModeID
        // 設定改了，用到設定的畫面也要重畫
        settings.objectWillChange.sink { [weak self] in self?.objectWillChange.send() }.store(in: &cancellables)
        // 定時發射開著的時候改了間隔：下一次的時刻重新算
        settings.$scheduleIntervalMinutes.dropFirst().sink { [weak self] value in self?.rescheduleNext(interval: value) }.store(in: &cancellables)
        guard live, let engine else { return }

        settings.$hamDVEnabled.removeDuplicates().dropFirst().sink { [weak self] enabled in
            self?.invalidateHamDVReception()
            if !enabled { self?.disconnectHamDV() }
        }.store(in: &cancellables)
        settings.$receiveMode.removeDuplicates().sink { [weak self] mode in
            engine.setReceiveMode(Voice.available ? mode : .image)
            self?.clearSyncState()
            self?.clearVoiceState()
            if mode.fixedVoice != nil { self?.selectedID = nil }
        }.store(in: &cancellables)
        engine.onRxUpdate = { [weak self] update in self?.queuedUpdates.append(update) }
        engine.onMonitorRows = { [weak self] rows in self?.queuedMonitorRows += rows }
        camera.onFrame = { [latestFrame] buffer in latestFrame.setFromCamera(buffer) }
        camera.onInterrupted = { [weak self] message in
            DispatchQueue.main.async {
                // 鏡頭沒了：不再顯示（也不再發射）它留下的最後一格
                guard let self, self.settings.sourceKind == .camera else { return }
                self.clearSourceFrame()
                self.sourceMessage = message
            }
        }

        // 電腦要睡眠了（蓋上筆電、選「睡眠」）：見 systemWillSleep
        NSWorkspace.shared.notificationCenter.publisher(for: NSWorkspace.sessionDidResignActiveNotification)
            .sink { [weak self] _ in self?.muse.suspend() }.store(in: &cancellables)
        NSWorkspace.shared.notificationCenter.publisher(for: NSWorkspace.willSleepNotification)
            .sink { [weak self] _ in self?.systemWillSleep() }.store(in: &cancellables)
        NSWorkspace.shared.notificationCenter.publisher(for: NSWorkspace.didWakeNotification)
            .sink { [weak self] _ in self?.reporterSleeping = false }.store(in: &cancellables)

        // 換了輸入裝置：refreshDevices 發現該用的裝置和正在用的不同，會改從新的裝置接收
        settings.$inputDeviceUID.dropFirst().sink { [weak self] _ in
            DispatchQueue.main.async { self?.refreshDevices() }
        }.store(in: &cancellables)
        settings.$outputDeviceUID.dropFirst().sink { [weak self] _ in
            DispatchQueue.main.async { self?.refreshDevices() }
        }.store(in: &cancellables)
        settings.$outputLevelDb.sink { [weak self] value in
            self?.engine?.output.gain = Float(pow(10.0, value / 20.0))
        }.store(in: &cancellables)
        settings.$speakerUID.dropFirst().sink { [weak self] _ in
            DispatchQueue.main.async { self?.refreshDevices() }
        }.store(in: &cancellables)
        settings.$microphoneUID.dropFirst().sink { [weak self] _ in
            DispatchQueue.main.async { self?.refreshDevices() }
        }.store(in: &cancellables)
        settings.$loopVideo.sink { [weak self] value in
            guard let self else { return }
            self.video.loop = value && !self.scheduledRun   // 定時發射中一律只播一次
        }.store(in: &cancellables)
        settings.$txModeID.sink { [weak self] value in
            guard let self, self.txPhase == .idle else { return }
            self.txModeID = value
        }.store(in: &cancellables)
    }

    // MARK: - 啟動與結束

    /// 開始接收、打開發射來源。app 啟動後呼叫一次。
    func start() {
        guard live else { return }
        if allowReporting { mcp.start(settings: settings, fixed: ClaudeFixedStore()) }
        if allowReporting { muse.start() }
        refreshDevices()
        DebugTap.log("啟動：輸入「\(inputDeviceName)」、輸出「\(outputDeviceName)」、來源 \(settings.sourceKind.rawValue)、模式 \(settings.txModeID)、PTT \(settings.pttMode.rawValue)、輸出音量 \(settings.outputLevelDb) dB")
        reopenLastImages()   // 先帶回來：下面打開來源時，圖片序列才有東西
        if ProcessInfo.processInfo.environment["NBTV_NO_DEVICES"] == nil {
            requestAudioAccessAndReceive()
            restartSource()
        }
        reopenLastVideo()
        checkLegacyModelNotice()
        let timer = Timer(timeInterval: 0.1, repeats: true) { [weak self] _ in self?.uiTick() }
        RunLoop.main.add(timer, forMode: .common)
        uiTimer = timer
        let slow = Timer(timeInterval: 5, repeats: true) { [weak self] _ in self?.refreshDevices() }
        RunLoop.main.add(slow, forMode: .common)
        deviceTimer = slow
    }

    /// app 結束前呼叫：停止輸出並放開 PTT（同步做完才回來）。
    func shutdown() {
        uiTimer?.invalidate()
        uiTimer = nil
        muse.stop()
        cancelReporterRead()
        cancelCATModeRead()
        disconnectReporter()
        disconnectHamDV()
        finishPTTTestBeforeExit()
        txSession += 1
        txTimer?.invalidate()
        voicePath.stop()
        engine?.output.stop()
        if let driver = pttDriver {
            pttQueue.sync { try? driver.key(false) }
            pttDriver = nil
        } else {
            // 剛結束的那一次發射，「放開」可能還排在佇列上沒做（行程一結束，佇列裡剩下的就不會再執行了）：等它做完
            pttQueue.sync {}
        }
        recordingStop?.set()   // 正在解錄音檔：讀檔的那條佇列不再交（接收機下面就停了）
        recordingOpenGeneration += 1   // 還在開檔的那一個：晚一點回來也不接手
        engine?.stopReceiving()
        // 固定網址的授權會寫入鑰匙圈，先確保 PTT 已放開。
        mcp.stop(quitting: true)
        if let reporter {
            nbtv_reporter_destroy(reporter)
            self.reporter = nil
        }
        if let hamDVReporter {
            nbtv_reporter_destroy(hamDVReporter)
            self.hamDVReporter = nil
        }
        if let engine {
            nbtv_signal_finish(engine.rxSignalRecording.handle)
            nbtv_signal_finish(engine.output.signalRecording.handle)
        }
        camera.stop()
        video.close()
        if let activity = scheduleActivity {
            ProcessInfo.processInfo.endActivity(activity)
            scheduleActivity = nil
        }
    }

    /// 電腦即將睡眠。睡著之後音訊就停了，但用指令按下的 PTT（電台的 CAT 指令、rigctld）不會自己放開，
    /// 電台會空著發射到電腦醒來為止：所以正在發射的話立刻停止，而且等 PTT 真的放開了才回來
    /// （系統會等這個通知處理完才睡）。
    func systemWillSleep() {
        muse.discardPending()
        reporterSleeping = true
        cancelReporterRead()
        disconnectReporter()
        disconnectHamDV()
        finishPTTTestBeforeExit()
        guard txPhase != .idle else { return }
        failTransmit(L("電腦進入睡眠，已停止發射並放開 PTT"))
        pttQueue.sync {}   // 放開 PTT 排在這條佇列上，等它做完
    }

    /// PTT 的指令沒有成功，電台可能還按著：記下來並在主視窗上顯示警告（底列的一行字太容易沒看到，而且下一次發射就被清掉）。
    private func warnPTTMayBeKeyed(_ reason: String) {
        DebugTap.log("警告：PTT 可能還按著（\(reason)）")
        AppModel.trace?("警告：PTT 可能還按著（\(reason)）")
        pttWarning = L("PTT 的指令沒有成功（%@），電台可能還在發射。請看一下電台；還在發射的話，直接用電台上的按鍵或開關停下來。", reason)
    }

    // 與 PTT 共用序列佇列。上次放開 PTT 的結果回來前不接受調頻，避免先前的發射還沒結束。
    var canControlCAT: Bool { live && settings.pttMode.usesCAT && canOpenSetup && pendingPTTReleases == 0 }
    var canTuneSpot: Bool { canControlCAT && !reporterSleeping && !reporterEditing && !decodingRecording }

    func runCAT(_ target: CATTarget, previous: nbtv_cat_state? = nil, hz: Int64 = 0, mode: Int = 0,
                completion: @escaping (CATReply) -> Void) {
        guard canControlCAT, CATTarget(settings) == target else { return }
        let writing = hz != 0 || mode != 0
        if writing {
            guard let previous, Int(previous.status) == NBTV_CAT_OK, previous.model > 0,
                  (hz > 0 && mode == 0 && previous.can_set_freq != 0) ||
                  (hz == 0 && CATTarget.modes.contains(mode) && Int(previous.modes) & mode != 0) else { return }
        }
        cancelReporterRead()
        catBusy = true
        pttQueue.async {
            let reply = target.perform(previous: previous, hz: hz, mode: mode)
            DispatchQueue.main.async {
                self.catBusy = false
                guard CATTarget(self.settings) == target else { return }
                self.updateReporterCAT(target, reply: reply)
                if writing { self.notice = reply.message }
                completion(reply)
            }
        }
    }

    var canTestPTT: Bool {
        live && settings.pttMode.usesCAT
            && txPhase == .idle && !scheduleArmed && !pttTesting && !setupWizardOpen && !catBusy
    }

    func testPTT() {
        guard canTestPTT else { return }
        let driver = settings.makePTTDriver()
        let externalDaemon = settings.pttMode == .rigctld
        let cancel = DispatchSemaphore(value: 0)
        pttTestCancel = cancel
        cancelReporterRead()
        pttTesting = true
        pttTestStatus = L("正在測試 CAT PTT…")
        pttQueue.async {
            var failure: String?
            var warning: String?
            var cancelled = cancel.wait(timeout: .now()) == .success
            if !cancelled {
                do {
                    try driver.key(true)
                    cancelled = cancel.wait(timeout: .now() + .milliseconds(500)) == .success
                } catch {
                    failure = L("PTT 失敗：%@", error.localizedDescription)
                    if (error as? PTTError)?.mayBeKeyed == true { warning = error.localizedDescription }
                }
                // 即使按下的回覆丟失，也要向同一台電台送放開。
                do {
                    // 自己啟動的 Hamlib 已在 driver 重試；外部 rigctld 則重新連線補送一次。
                    do { try driver.key(false) } catch where externalDaemon { try driver.key(false) }
                } catch {
                    failure = L("放開 PTT 失敗：%@", error.localizedDescription)
                    warning = error.localizedDescription
                }
            }
            let result = failure ?? (cancelled ? L("測試已取消") : L("CAT PTT 測試成功，已放開"))
            let releaseWarning = warning
            DispatchQueue.main.async {
                self.pttTestStatus = result
                self.notice = result
                if let releaseWarning { self.warnPTTMayBeKeyed(releaseWarning) }
                self.pttTestCancel = nil
                self.pttTesting = false
            }
        }
    }

    func cancelPTTTest() { pttTestCancel?.signal() }

    private func finishPTTTestBeforeExit() {
        guard pttTesting else { return }
        cancelPTTTest()
        pttQueue.sync {}
    }

    // MARK: - 裝置

    /// 重新列出系統上的裝置（啟動時、每 5 秒，以及打開裝置選單之前）。
    func refreshDevices() {
        inputDevices = AudioDevices.inputs()
        outputDevices = AudioDevices.outputs()
        serialPorts = SerialPTT.availablePorts()
        cameras = CameraSource.devices()
        let input = AudioDevices.resolve(uid: settings.inputDeviceUID, input: true)
        inputDeviceName = input?.name ?? L("沒有輸入裝置")
        let outputs = resolvedOutputs(from: outputDevices)
        outputDeviceName = outputs.radio?.name ?? L("沒有輸出裝置")
        microphoneName = AudioDevices.resolve(uid: settings.microphoneUID, input: true)?.name ?? L("沒有輸入裝置")
        speakerName = outputs.speaker?.name ?? L("沒有輸出裝置")

        // 該用的輸入裝置和正在用的不一樣了（改了設定、裝置被拔掉或插回來、系統預設換了、取樣率改了，
        // 或是先前沒開成功）：改從現在該用的那一個接收。正在解錄音檔時不動（解完會重新開始接收）。
        guard receiveWanted, txPhase == .idle, !decodingRecording else { return }
        let rate = input.map { AudioDevices.sampleRate($0.id) } ?? 0
        if input?.id != activeInputID || (activeInputID != nil && rate != activeInputRate) {
            AppModel.trace?("輸入裝置改變，重新開始接收")
            engine?.stopReceiving()
            startReceiving()
        } else if engine?.isReceiving == true {
            refreshSpeaker(outputs)
        }
    }

    private func requestAudioAccessAndReceive() {
        let denied = L("沒有麥克風權限，無法接收（系統設定 → 隱私權與安全性 → 麥克風）")
        switch AVCaptureDevice.authorizationStatus(for: .audio) {
        case .authorized:
            receiveWanted = true
            startReceiving()
        case .notDetermined:
            AVCaptureDevice.requestAccess(for: .audio) { [weak self] granted in
                DispatchQueue.main.async {
                    guard let self else { return }
                    if granted {
                        self.receiveWanted = true
                        self.startReceiving()
                    } else {
                        self.notice = denied
                    }
                }
            }
        default:
            notice = denied
        }
    }

    /// 從設定的輸入裝置開始接收（接收機會清成初始狀態）。發射中、正在解錄音檔或還沒有麥克風權限時不做事。
    private func startReceiving() {
        guard let engine, receiveWanted, txPhase == .idle, !decodingRecording else { return }
        activeInputID = nil
        activeSpeakerID = nil
        speakerWarning = nil
        clearSyncState()
        clearVoiceState()
        guard let device = AudioDevices.resolve(uid: settings.inputDeviceUID, input: true) else {
            notice = L("找不到音訊輸入裝置")
            return
        }
        do {
            try engine.startReceiving(deviceID: device.id)
            activeInputID = device.id
            activeInputRate = AudioDevices.sampleRate(device.id)
            inputDeviceName = device.name
            DebugTap.log("開始接收：輸入「\(device.name)」，裝置取樣率 \(Int(activeInputRate)) Hz")
        } catch {
            DebugTap.log("開始接收失敗：\(error.localizedDescription)")
            notice = L("無法開啟輸入裝置「%@」：%@", device.name, error.localizedDescription)
            return
        }
        refreshSpeaker(resolvedOutputs(from: AudioDevices.outputs()))
    }

    // MARK: - 同時送語音

    var canSwitchVoice: Bool { Voice.available && txPhase == .idle && !scheduledRun }
    var pureVoiceSelected: Bool { Voice.available && settings.voiceOnly }

    var canSelectReceiveMode: Bool { Voice.available && txPhase == .idle && !decodingRecording }

    func selectReceiveMode(_ mode: ReceiveMode) {
        guard canSelectReceiveMode, settings.receiveMode != mode else { return }
        settings.receiveMode = mode
    }

    /// 接收畫面只看接收選擇與實際選路，和右側的發射預選無關。
    var receivedPureVoice: VoiceLayout? {
        guard Voice.available else { return nil }
        return settings.receiveMode == .automatic ? detectedPureVoice : settings.receiveMode.fixedVoice
    }

    /// 只切換發射方式，不按 PTT。切回影像時保留影片位置，等使用者播放或發射。
    func setVoiceOnly(_ enabled: Bool) {
        guard canSwitchVoice, enabled != settings.voiceOnly else { return }
        showModeMenu = false
        if enabled, settings.sourceKind == .video {
            video.pause()
            videoPlaying = false
            if !scrubbing { videoPosition = video.position }
        }
        settings.voiceOnly = enabled
        if settings.sourceKind == .camera, uiTimer != nil { restartSource() }
    }

    func setVoiceOnlyLayout(_ layout: VoiceLayout) {
        guard canSwitchVoice, layout.voiceOnly, layout != settings.voiceOnlyLayout else { return }
        settings.voiceOnlyLayout = layout
    }

    /// 一步切換到指定的純語音模式，不按 PTT；保留影像端的所有設定。
    func selectPureVoice(_ layout: VoiceLayout) {
        guard canSwitchVoice, layout.voiceOnly else { return }
        if settings.voiceOnlyLayout != layout { settings.voiceOnlyLayout = layout }
        if !settings.voiceOnly { setVoiceOnly(true) }
    }

    func setPictureVoiceEnabled(_ enabled: Bool) {
        guard canEditPictureOverlay else { return }
        if enabled { settings.voiceLayout = compatiblePictureVoiceLayout() }
        settings.voiceEnabled = enabled
        if txPhase == .transmitting { hotSwitchPictureOverlay() }
    }

    func setPictureVoiceLayout(_ layout: VoiceLayout) {
        let mode = txPhase == .idle ? Modes.find(settings.txModeID) : txMode
        guard canEditPictureOverlay, !layout.voiceOnly, layout.supports(mode) else { return }
        settings.voiceLayout = layout
        if txPhase == .transmitting, settings.voiceEnabled { hotSwitchPictureOverlay() }
    }

    /// 頂部發射快切入口：待機時預選發射方式，發射中則不斷開 PTT 熱切換。
    func selectTransmitMode(_ mode: TransmitMode) {
        if txPhase == .idle {
            switch mode {
            case .picture: setVoiceOnly(false)
            case .voice(let layout): selectPureVoice(layout)
            }
            return
        }
        hotSwitchTransmit(to: mode, syncSettings: true)
    }

    /// 短波固定使用窄版面。切換 FM 和短波時，沿用所選的語音編解碼器。
    func compatiblePictureVoiceLayout(for mode: ModeInfo? = nil) -> VoiceLayout {
        let target = mode ?? Modes.find(settings.txModeID)
        return .picture(fm: target?.receiveFamily == .fm, narrow: settings.fmNarrow,
                        nora: settings.voiceLayout.splitNora)
    }

    /// 現在按下發射的話會不會和語音一起送：開關開著，而且選的模式配得上選的版面。
    /// 定時發射一律不送語音：沒有人在的時候不開麥克風。
    var requestedTransmitVoiceLayout: VoiceLayout? {
        guard Voice.available, !scheduledRun else { return nil }
        if pureVoiceSelected { return settings.voiceOnlyLayout }
        guard settings.voiceEnabled, movieVoiceProblem == nil else { return nil }
        let mode = Modes.find(settings.txModeID)
        let layout = compatiblePictureVoiceLayout(for: mode)
        return layout.supports(mode) ? layout : nil
    }
    var displayedTransmitVoiceLayout: VoiceLayout? { txPhase == .idle ? requestedTransmitVoiceLayout : txVoiceLayout }
    var voiceWithTransmit: Bool { requestedTransmitVoiceLayout?.supports(Modes.find(settings.txModeID)) == true }

    var movieVoiceProblem: String? {
        guard !pureVoiceSelected, settings.voiceSource == .video else { return nil }
        guard settings.sourceKind == .video else {
            return L("影片音軌需要選擇影片檔作為發射來源")
        }
        guard video.audioTrack != nil else {
            return video.url == nil ? L("尚未選擇影片檔") : L("這部影片沒有音軌，這次只送畫面")
        }
        return nil
    }

    /// 兩個選項共用同一份裝置清單與預設值，含選過的裝置被移除後退回系統預設的情形。
    private func resolvedOutputs(from devices: [AudioDevice]) -> (speaker: AudioDevice?, radio: AudioDevice?) {
        let fallback = AudioDevices.defaultDevice(input: false)
        func resolve(_ uid: String) -> AudioDevice? {
            devices.first { $0.uid == uid } ?? fallback
        }
        return (resolve(settings.speakerUID), resolve(settings.outputDeviceUID))
    }

    private func refreshSpeaker(_ outputs: (speaker: AudioDevice?, radio: AudioDevice?)) {
        guard let engine, Voice.available else { return }
        let rate = outputs.speaker.map { AudioDevices.sampleRate($0.id) } ?? 0
        updateSpeaker(speaker: outputs.speaker, output: outputs.radio, rate: rate, setSpeaker: engine.setSpeaker)
    }

    /// 喇叭與電台輸出都可能指向系統預設。依實際裝置決定是否要重開，避免把語音送回電台觸發 VOX。
    func updateSpeaker(speaker: AudioDevice?, output: AudioDevice?, rate: Double,
                       setSpeaker: (AudioDeviceID?) throws -> Void) {
        guard let speaker, speaker.id != output?.id, speaker.uid != output?.uid else {
            if activeSpeakerID != nil { try? setSpeaker(nil) }
            activeSpeakerID = nil
            speakerWarning = speaker == nil ? L("找不到播放語音的喇叭")
                : L("喇叭和送去電台的輸出裝置是同一個，收到的語音不會播出來：請到設定裡另外選喇叭")
            return
        }
        guard speaker.id != activeSpeakerID || rate != activeSpeakerRate else { return }
        do {
            try setSpeaker(speaker.id)
            activeSpeakerID = speaker.id
            activeSpeakerRate = rate
            missedVoice = false
            speakerWarning = nil
            DebugTap.log("語音從「\(speaker.name)」播出")
        } catch {
            activeSpeakerID = nil  // 裝置暫時忙碌時，下次更新清單會再試
            speakerWarning = L("無法開啟喇叭「%@」：%@", speaker.name, error.localizedDescription)
        }
    }

    /// 只用影像時不打擾。若實際漏聽了語音，訊號消失後仍可查明原因。
    var visibleSpeakerWarning: String? {
        guard txPhase == .idle, !decodingRecording, receivedPureVoice != nil || settings.voiceEnabled || missedVoice else { return nil }
        return speakerWarning
    }

    /// 這一次發射要和語音一起送：打開麥克風、開始編碼。麥克風開不了的話畫面照送，只是沒有語音。
    private func startVoicePath(_ layout: VoiceLayout, output: AudioOutput) {
        if txVoiceSource == .video {
            do {
                try voicePath.startMovie(layout: layout, modeID: txModeID, video: video, output: output)
                txVoiceActive = true
                voiceTxOn = true
            } catch {
                voicePath.stop()
                notice = L("無法讀取影片音軌：%@", error.localizedDescription)
            }
            return
        }
        let device = output.simulated ? nil : AudioDevices.resolve(uid: settings.microphoneUID, input: true)
        if !output.simulated, device == nil {
            notice = L("找不到麥克風，這次發射沒有語音")
            return
        }
        // 麥克風不可以是接電台的那個輸入裝置：送出去的會是電台收到的聲音，不是自己講的話
        if let device, device.id == AudioDevices.resolve(uid: settings.inputDeviceUID, input: true)?.id {
            notice = L("麥克風和接電台的輸入裝置是同一個，這次發射沒有語音：請到設定裡另外選麥克風")
            DebugTap.log("語音的麥克風和電台的輸入裝置是同一個（「\(device.name)」）：這次沒有語音")
            return
        }
        do {
            try voicePath.start(layout: layout, modeID: txModeID, microphoneID: device?.id, output: output,
                                switchOnPause: true)
            txVoiceActive = true
            voiceTxOn = true
            if let device { microphoneName = device.name }
            let how = "畫面放慢 \(layout.slowFactor) 倍"
            DebugTap.log("和語音一起送：麥克風「\(device?.name ?? "（測試：不開裝置）")」，\(how)")
            AppModel.trace?("和語音一起送：\(how)")
        } catch {
            notice = L("無法開啟麥克風「%@」：%@，這次發射沒有語音", device?.name ?? "", error.localizedDescription)
        }
    }

    /// 測試用：不開輸入裝置就開始接收，收到的音訊由 debugReceive 給；喇叭也換成模擬的（解出來的語音交給 speakerSink）。
    func debugStartReceiving(speakerSink: (([Float]) -> Void)? = nil) {
        guard let engine else { return }
        engine.speaker.simulated = true
        engine.speaker.simulatedSink = speakerSink
        try? engine.startReceiving(deviceID: nil)
        if Voice.available { try? engine.setSpeaker(deviceID: 0) }
    }

    /// 測試用：當成輸入裝置收到了這一段音訊。
    func debugReceive(_ samples: [Float]) { engine?.debugReceive(samples) }

    /// 測試用：正在和語音一起送時，當成麥克風收到了這一段語音。
    func debugSpeak(_ samples: [Float]) { voicePath.speak(samples) }

    var debugVoiceStarved: Bool { engine?.output.simulatedVoiceStarved ?? false }

    /// 測試用：最近這一次發射，語音中途停下來又接回去幾次（電腦忙不過來的時候才會有）。
    var debugVoiceGaps: Int { engine?.output.voiceGaps ?? 0 }

    // MARK: - 接收

    private func clearSyncState() {
        mcp.status(synced: false)
        synced = false
        syncCallsign = ""
        snrDb = nil
        offsetHz = nil
        rxModeID = nil
        lastResult = .none
    }

    /// 接收停下來、或重新開始時：語音那一路的狀態也清掉。
    private func clearVoiceState() {
        hamDVRecent = nil
        voiceStatusExpiry = nil
        if voiceRxSynced { voiceRxSynced = false }
        if detectedPureVoice != nil { detectedPureVoice = nil }
        if voiceRxSnrDb != nil { voiceRxSnrDb = nil }
        if voiceRxTuning != nil { voiceRxTuning = nil }
    }

    func apply(_ update: RxUpdate) {
        if update.recording, txPhase != .idle, live {
            // 解錄音檔最後的那幾張在定時發射開始之後才到：只收進「最近收到」，接收的狀態不動（主畫面正在顯示送出的畫面）
            for frame in update.frames { add(frame, time: recordingTime(of: frame)) }
            return
        }
        guard txPhase == .idle || !live else { return }
        // 錄音檔裡的訊號不算「頻率上有人在送」（定時發射看的是這個）
        if !update.recording, update.synced || !update.frames.isEmpty { lastSignalTime = clock() }
        inputLevelDb = update.inputLevelDb
        // 語音那一路的狀態和畫面的同步無關（對方可以只講話）
        // 音訊中斷或更新積壓時，不讓最後一次同步或校正提示長留。錄音檔有自己的時間軸。
        voiceStatusExpiry = update.recording ? nil : update.inputTime + .seconds(2)
        let current = voiceStatusExpiry.map { DispatchTime.now() < $0 } ?? true
        let voice = current && update.voiceSynced == true
        let pure = voice ? (settings.receiveMode.fixedVoice ?? update.monitoredVoice?.pureLayout) : nil
        if detectedPureVoice != pure { detectedPureVoice = pure }
        if voice, !voiceRxSynced, receivedPureVoice != nil, !choosingFrames { selectedID = nil }
        if voice != voiceRxSynced { voiceRxSynced = voice }
        if voice, !update.recording, speakerWarning != nil { missedVoice = true }
        let tuning = current && !update.recording ? update.voiceTuning : nil
        if tuning != voiceRxTuning { voiceRxTuning = tuning }
        let voiceSnr = voice && update.voiceSnrDb.isFinite ? update.voiceSnrDb.rounded() : nil
        if voiceSnr != voiceRxSnrDb { voiceRxSnrDb = voiceSnr }
        if settings.hamDVEnabled, !update.recording, current, reportingAllowed, txPhase == .idle, update.inputTime >= hamDVSince {
            // 同一批音訊中可能只有最早的聲音有同步。以該段的時間判斷，避免中斷重接後回報舊訊號。
            if let spot = update.hamDVSpot, spot.snr.isFinite, spot.inputTime >= hamDVSince,
               DispatchTime.now() < spot.inputTime + .seconds(2) {
                noteHamDV(spot.layout, at: spot.inputTime)
                refreshReporter(hamDVSpot: spot)
            } else if update.synced || !update.frames.isEmpty ||
                        (update.voiceSynced == true && update.monitoredVoice?.pureLayout == nil) {
                noteHamDV(nil, at: update.inputTime)
            }
        }
        if let reporter, reporterStatus == NBTV_REPORTER_ONLINE, reporterActivity(receiving: true) == .receiving {
            for spot in Self.reporterSpots(update, pure: settings.receiveMode.fixedVoice) {
                switch spot {
                case let .nbeeTV(callsign, snr): nbtv_reporter_rx(reporter, callsign, snr)
                case let .radeV2(snr): nbtv_reporter_rx_radev2(reporter, snr)
                case let .radeV1(snr): nbtv_reporter_rx_radev1(reporter, snr)
                case .hamDVOnly, .splitNoraV2: break
                }
            }
        }
        if !update.recording {
            mcp.status(synced: update.synced, mode: update.modeID, snr: update.snrValid ? update.snrDb : .nan)
        }
        for frame in update.frames {
            add(frame, time: update.recording ? recordingTime(of: frame) : Date(), liveReception: !update.recording)
        }
        if update.synced {
            synced = true
            rxModeID = update.modeID
            snrDb = update.snrValid ? update.snrDb : nil
            offsetHz = update.offsetHz
        } else if synced || update.frames.isEmpty {
            clearSyncState()
        }
        appendSpectrum(update.spectrumRows, reference: update.synced ? .hold : .noise)
    }

    func add(_ frame: DecodedFrame, time: Date, liveReception: Bool = false) {
        guard frame.decoded, let rgb = frame.rgb, let image = NBTV.image(fromRGB: rgb) else {
            // 幀收到了，但對方用的是另一份權重（或 app 裡沒有那個模式的權重檔）
            lastResult = frame.modelMissing ? .modelMissing : .failed
            return
        }
        lastResult = .ok
        if frame.headerOK, !frame.callsign.isEmpty { syncCallsign = frame.callsign }
        let sequence = frame.hqIdentity?.pictureNumber ?? (frame.headerOK ? frame.sequence : -1)
        let callsign = frame.hqIdentity?.callsign ?? (frame.headerOK ? frame.callsign : "")
        var received = ReceivedFrame(image: image, modeID: frame.modeID, callsign: callsign, contactTag: frame.contactTag, sequence: sequence,
                                     hqGroups: frame.hqGroups, hqReceived: frame.hqReceived, hqReceptionID: frame.hqIdentity?.receptionID,
                                     airtimeFactor: frame.airtimeFactor, decodedModelID: frame.decodedModelID,
                                     airStart: frame.airStart, rxSession: frame.rxSession, receivedSpeech: frame.receivedSpeech,
                                     time: time, snrDb: frame.snrDb, radeV2SnrDb: frame.radeV2SnrDb, noraV2SnrDb: frame.noraV2SnrDb)
        if let receptionID = received.hqReceptionID, let index = history.firstIndex(where: {
            $0.rxSession == received.rxSession && $0.hqReceptionID == receptionID
        }) {
            received.id = history[index].id
            if index == 0 { history[0] = received }
            else {
                history.remove(at: index)
                history.insert(received, at: 0)
            }
        } else {
            history.insert(received, at: 0)
        }
        if history.count > AppModel.historyLimit {
            for frame in history.suffix(history.count - AppModel.historyLimit) {
                chosenFrameIDs.remove(frame.id)
                mcp.forget(frame.id)
                muse.forget(frame.id)
            }
            history.removeLast(history.count - AppModel.historyLimit)
        }
        if liveReception { mcp.receive(received, rgb: rgb) }
        if liveReception { muse.receive(received, rgb: rgb) }
        // 有新的畫面進來：主畫面一律換成它。先前點選來看的那一張還在「最近收到」裡，要看可以再點
        if !choosingFrames { selectedID = nil }
    }

    func appendSpectrum(_ rows: [[Float]], reference: WaterfallStore.Reference) {
        var changed = false
        for row in rows where waterfallStore.append(row, reference: reference) { changed = true }
        if changed { waterfall = waterfallStore.makeImage() }
    }

    /// 主畫面優先顯示手選的圖。自動顯示時，收圖模式跟隨最新一張，純語音模式顯示語音狀態。
    var displayedFrame: ReceivedFrame? {
        if let selectedID, let frame = history.first(where: { $0.id == selectedID }) { return frame }
        return receivedPureVoice != nil ? nil : history.first
    }

    func select(_ frame: ReceivedFrame) {
        // 收圖模式點最新一張會恢復跟隨；純語音模式再點目前這張回到即時瀑布圖。
        if receivedPureVoice != nil && selectedID == frame.id {
            selectedID = nil
            return
        }
        selectedID = receivedPureVoice == nil && frame.id == history.first?.id ? nil : frame.id
    }

    func isDisplayed(_ frame: ReceivedFrame) -> Bool { displayedFrame?.id == frame.id }

    func setChoosingFrames(_ choosing: Bool) {
        chosenFrameIDs.removeAll()
        choosingFrames = choosing
    }

    func toggleChosenFrame(_ frame: ReceivedFrame) {
        if chosenFrameIDs.remove(frame.id) == nil { chosenFrameIDs.insert(frame.id) }
        selectedID = frame.id
    }

    func chooseAllFrames() { chosenFrameIDs = Set(history.map(\.id)) }
    func clearChosenFrames() { chosenFrameIDs.removeAll() }

    var canClearRecent: Bool { !history.isEmpty && txPhase == .idle && !decodingRecording && !exportingVideo }

    /// 僅清除開啟確認視窗時已有的圖片。即時接收不中斷，等待確認時收到的新圖要留下。
    func clearRecent(_ ids: Set<UUID>) {
        guard canClearRecent, !ids.isEmpty else { return }
        setChoosingFrames(false)
        selectedID = nil
        if mcp.running { for id in ids { mcp.forget(id) } }
        for id in ids { muse.forget(id) }
        history.removeAll { ids.contains($0.id) }
    }

    /// 一張收到的畫面存成檔案時的內容與檔名：和收到的畫面一樣大的 PNG（96×72，模式 4–7 與 15 是 192×144），像素完全相同。
    static func exportFile(for frame: ReceivedFrame) -> (data: Data, name: String)? {
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.dateFormat = "yyyyMMdd-HHmmss"
        let call = frame.callsign.isEmpty ? "unknown" : frame.callsign.replacingOccurrences(of: "/", with: "-")
        let base = "NBTV-\(call)-\(formatter.string(from: frame.time))"
        guard let png = NSBitmapImageRep(cgImage: frame.image).representation(using: .png, properties: [:]) else { return nil }
        return (png, base + ".png")
    }

    /// 儲存主畫面顯示的那一張。
    func saveDisplayedFrame() {
        guard let frame = displayedFrame else { return }
        guard let file = AppModel.exportFile(for: frame) else {
            notice = L("無法產生圖檔")
            return
        }
        let panel = NSSavePanel()
        panel.nameFieldStringValue = file.name
        if let type = UTType(filenameExtension: (file.name as NSString).pathExtension) { panel.allowedContentTypes = [type] }
        panel.begin { [weak self] response in
            guard response == .OK, let url = panel.url else { return }
            do {
                try file.data.write(to: url)
            } catch {
                self?.notice = L("存檔失敗：%@", error.localizedDescription)
            }
        }
    }

    // MARK: - 解錄音檔

    /// 解錄音檔：把錄下來的空中訊號（電台 SD 卡裡的錄音、網路 SDR 錄的 WAV…）當成收到的音訊，盡快解完。
    /// 與即時接收一樣，自動搜尋全部模式與分頻版面：畫面進「最近收到」，時間照錄音的時間；
    /// 開著「同時送語音」的話也解語音，整段留著，解完可以存成 WAV（saveRecordingVoice）。
    /// 解的時候輸入裝置暫停、不能發射（定時發射到了時間會先停下來）；解完回到接收。
    /// 可以給資料夾（解裡面的聲音檔）；正在解的時候再給的排在後面。
    func decodeRecordings(_ selection: [URL]) {
        guard live, engine != nil else { return }
        let files = RecordingReader.files(from: selection)
        guard !files.isEmpty else {
            notice = L("沒有可以解碼的錄音檔（WAV、AIFF、M4A、MP3、FLAC 等聲音檔）")
            return
        }
        if var decode = recordingDecode, decode.running {
            decode.pending += files
            decode.total += files.count
            recordingDecode = decode
            return
        }
        guard txPhase == .idle else {
            notice = L("發射中不能解碼錄音檔")
            return
        }
        guard !pttTesting else {
            notice = L("正在測試 CAT PTT…")
            return
        }
        recordingDecode = RecordingDecode(pending: files, total: files.count)
        startNextRecording()
    }

    /// 開檔的對話框：選錄音檔（可以多選，也可以選資料夾）。
    func chooseRecordings() {
        let panel = NSOpenPanel()
        panel.allowsMultipleSelection = true
        panel.canChooseDirectories = true
        panel.canChooseFiles = true
        panel.allowedContentTypes = [.audio]
        panel.prompt = L("解碼")
        panel.message = L("選擇錄下來的訊號（WAV、AIFF、M4A、MP3、FLAC 等聲音檔），或放著錄音檔的資料夾")
        panel.begin { [weak self] response in
            guard response == .OK else { return }
            self?.decodeRecordings(panel.urls)
        }
    }

    /// 正在解錄音檔（還沒解完、也還沒停下來）
    var decodingRecording: Bool { recordingDecode?.running == true }

    /// 解錄音檔到現在為止進了「最近收到」的張數（包含正在解的這一個）
    var recordingPictures: Int {
        guard let decode = recordingDecode else { return 0 }
        let current = recordingSession.map { session in history.filter { $0.rxSession == session.session }.count } ?? 0
        return decode.pictures + current
    }

    /// 「停止」：目前這個檔案解到哪裡就到哪裡（已經解出來的留著），後面排著的不解了。
    func stopRecordingDecode(_ reason: String = L("按了停止")) {
        guard var decode = recordingDecode, decode.running, decode.stopped == nil else { return }
        decode.stopped = reason
        recordingDecode = decode
        recordingStop?.set()
        AppModel.trace?("解錄音檔：停止（\(reason)）")
        // 這一個還在開檔（檔案在沒有回應的磁碟上時，開檔那一步可能一直不回來）：不等它，當場結束；它晚一點回來也不算
        if recordingSession == nil {
            recordingOpenGeneration += 1
            finishRecordingDecode()
        }
    }

    /// 示範圖用：直接換成這樣的進度與結果（不真的解）。
    func debugSetRecordingDecode(_ decode: RecordingDecode?) { recordingDecode = decode }

    /// 示範圖用：直接設成純語音發射狀態與調變波形。
    func debugSetPureVoiceTransmit(layout: VoiceLayout, speech: [Float], elapsed: Double, levelDb: Double) {
        settings.voiceOnlyLayout = layout
        settings.voiceOnly = true
        txPhase = .transmitting
        txVoiceLayout = layout
        txHasPictureSession = false
        pictureTransmission = .voiceOnly
        txElapsed = elapsed
        voiceTxOn = true
        voiceTxLevelDb = levelDb
        var buf = TxWaveformBuffer()
        buf.push(speech)
        txWaveform = buf.bins
        txWaveformVersion = buf.version
    }

    /// 結果看過了：拿掉那一條。解出來的語音沒有存的話就沒了。
    func dismissRecordingDecode() {
        guard !decodingRecording else { return }
        recordingDecode = nil
    }

    /// 下一個錄音檔。開檔在背景做，開好了回到主執行緒（recordingOpened）才開始接收：檔案在沒有回應的磁碟上
    /// （斷了線的網路磁碟、還沒下載回來的雲端檔案）時，系統開檔那一步可能很久、甚至一直不回來，
    /// 在主執行緒上做的話整個 app 就不動了。開檔的佇列可以同時跑好幾個：前一個卡住，不擋後面的。
    private func startNextRecording() {
        guard var decode = recordingDecode, engine != nil else { return }
        guard decode.stopped == nil, !decode.pending.isEmpty else { return finishRecordingDecode() }
        let url = decode.pending.removeFirst()
        decode.number += 1
        decode.current = url.lastPathComponent
        decode.progress = 0
        recordingDecode = decode
        recordingOpenGeneration += 1
        let generation = recordingOpenGeneration
        AppModel.recordingOpenQueue.async { [weak self] in
            RecordingReader.debugBeforeOpen?(url)
            let opened = Result { try RecordingReader(url: url) }
            // 檔案最後修改的時刻也在這裡問（同一個磁碟，一樣可能回不來）
            let modified = (try? FileManager.default.attributesOfItem(atPath: url.path)[.modificationDate]) as? Date ?? Date()
            DispatchQueue.main.async { self?.recordingOpened(url, opened, modified: modified, generation: generation) }
        }
    }

    private func recordingOpened(_ url: URL, _ opened: Result<RecordingReader, Error>, modified: Date, generation: Int) {
        // 對不上：開檔的時候已經按了停止（stopRecordingDecode），或 app 要結束了
        guard generation == recordingOpenGeneration, var decode = recordingDecode, decode.running, let engine else { return }
        let reader: RecordingReader
        switch opened {
        case .success(let value):
            reader = value
        case .failure(let error):
            decode.results.append(.init(name: url.lastPathComponent, error: error.localizedDescription))
            recordingDecode = decode
            DebugTap.log("解錄音檔「\(url.lastPathComponent)」：讀不了（\(error.localizedDescription)）")
            return startNextRecording()
        }
        // 收到的畫面的時間照錄音的時間。錄音的開頭：檔名裡記著時刻的（電台 SD 卡、KiwiSDR）用它；
        // 沒有的話用檔案最後修改的時刻（錄完的時候）往前推錄音的長度
        let epoch = RecordingReader.startTime(fromName: url.lastPathComponent) ?? modified.addingTimeInterval(-reader.duration)
        applyQueuedUpdates()   // 先前收到的先套完：下面開始新的一次之後，舊的那一次晚到的更新會被丟掉
        clearSyncState()
        clearVoiceState()
        if receivedPureVoice != nil { selectedID = nil }
        let started = engine.beginRecording(epoch: epoch)
        activeInputID = nil   // 輸入裝置關掉了：解完之後重新打開
        recordingSession = (started.generation, started.session)
        let stop = RecordingStopFlag()
        recordingStop = stop
        let name = url.lastPathComponent, seconds = reader.duration
        DebugTap.log("解錄音檔「\(name)」：\(Int(reader.sampleRate)) Hz、\(reader.channels) 聲道、\(String(format: "%.1f", seconds)) 秒")
        AppModel.trace?("解錄音檔「\(name)」")
        recordingQueue.async { [weak self] in
            var failure: String?
            var reported = DispatchTime.now().uptimeNanoseconds
            do {
                while !stop.isSet, let samples = try reader.next() {
                    // 被取代了（定時發射開始、app 要結束）：不再交
                    guard engine.pushRecording(samples, generation: started.generation) else { break }
                    let now = DispatchTime.now().uptimeNanoseconds
                    if now - reported >= 100_000_000 {
                        reported = now
                        let progress = reader.progress
                        DispatchQueue.main.async { self?.recordingProgressed(progress, generation: started.generation) }
                    }
                }
            } catch {
                failure = error.localizedDescription
            }
            engine.finishRecording(generation: started.generation)
            DispatchQueue.main.async {
                self?.recordingFinished(name: name, seconds: seconds, voice: started.voice, failure: failure, generation: started.generation)
            }
        }
    }

    private func recordingProgressed(_ progress: Double, generation: Int) {
        guard recordingSession?.generation == generation, var decode = recordingDecode, decode.running else { return }
        decode.progress = progress
        recordingDecode = decode
    }

    private func recordingFinished(name: String, seconds: Double, voice: ReceivedSpeechArchive?, failure: String?, generation: Int) {
        guard let session = recordingSession, session.generation == generation, var decode = recordingDecode else { return }
        applyQueuedUpdates()   // 這個檔案最後的那幾張先進「最近收到」，才數得到
        recordingSession = nil
        recordingStop = nil
        var result = RecordingDecode.Result(name: name, seconds: seconds)
        result.pictures = history.filter { $0.rxSession == session.session }.count
        if let voice, voice.spokenSamples > 0 { result.voice = voice }
        result.error = failure
        decode.results.append(result)
        decode.progress = 1
        recordingDecode = decode
        DebugTap.log("解錄音檔「\(name)」：\(result.pictures) 張畫面、語音 \(String(format: "%.1f", result.voiceSeconds)) 秒"
                     + (failure.map { "；出錯：\($0)" } ?? ""))
        AppModel.trace?("解錄音檔「\(name)」：\(result.pictures) 張畫面")
        startNextRecording()
    }

    private func finishRecordingDecode() {
        guard var decode = recordingDecode else { return }
        decode.current = nil
        recordingDecode = decode
        clearSyncState()
        clearVoiceState()
        startReceiving()   // 回到接收（定時發射已經開始的話，發射結束時自己會回到接收）
    }

    /// 錄音檔裡的一張畫面「收到的時刻」：照錄音的時間，是它送完的那一刻。
    private func recordingTime(of frame: DecodedFrame) -> Date {
        guard let start = frame.airStart, let mode = Modes.find(frame.modeID) else { return Date() }
        return start.addingTimeInterval(mode.pictureSeconds(groups: frame.hqGroups) * frame.airtimeFactor)
    }

    /// 存語音檔的預設檔名：錄音檔的名字加上「-voice」。
    static func recordingVoiceFileName(_ recording: String) -> String {
        (recording as NSString).deletingPathExtension + "-voice.wav"
    }

    /// 把解出來的語音存成 WAV（16 kHz、單聲道、16 位元；時間和錄音檔對得上）。
    /// 只有一個錄音檔有語音就問要存成什麼檔名；好幾個就問要存到哪個資料夾（每個錄音檔一個 WAV，同名的不蓋掉）。
    func saveRecordingVoice() {
        guard let decode = recordingDecode, !decode.running else { return }
        let voices = decode.voices.compactMap { result in result.voice.map { (result.name, $0) } }
        guard !voices.isEmpty else { return }
        if voices.count == 1 {
            let panel = NSSavePanel()
            panel.nameFieldStringValue = AppModel.recordingVoiceFileName(voices[0].0)
            panel.allowedContentTypes = [.wav]
            panel.begin { [weak self] response in
                guard response == .OK, let url = panel.url else { return }
                self?.writeRecordingVoice([(voices[0].1, url)])
            }
            return
        }
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.canCreateDirectories = true
        panel.prompt = L("儲存")
        panel.message = L("選擇要存放語音的資料夾：每個錄音檔存成一個 WAV")
        panel.begin { [weak self] response in
            guard response == .OK, let folder = panel.url else { return }
            let manager = FileManager.default
            var taken = Set<String>()
            let items = voices.map { name, voice -> (ReceivedSpeechArchive, URL) in
                let file = AppModel.recordingVoiceFileName(name)
                var url = folder.appendingPathComponent(file)
                var n = 2
                while manager.fileExists(atPath: url.path) || taken.contains(url.path) {
                    url = folder.appendingPathComponent((file as NSString).deletingPathExtension + "-\(n).wav")
                    n += 1
                }
                taken.insert(url.path)
                return (voice, url)
            }
            self?.writeRecordingVoice(items)
        }
    }

    /// 把語音寫成檔案（saveRecordingVoice 選好位置之後；測試直接呼叫）。completion 在主執行緒上呼叫（出錯時帶著原因）。
    func writeRecordingVoice(_ items: [(ReceivedSpeechArchive, URL)], completion: ((String?) -> Void)? = nil) {
        exportQueue.async { [weak self] in
            var failure: String?
            for (voice, url) in items {
                do { try voice.writeWAV(to: url) } catch { failure = error.localizedDescription }
            }
            DispatchQueue.main.async {
                if let failure {
                    self?.notice = L("存檔失敗：%@", failure)
                } else {
                    self?.notice = items.count == 1 ? L("語音已存成「%@」", items[0].1.lastPathComponent) : L("已存了 %d 個語音檔", items.count)
                }
                completion?(failure)
            }
        }
    }

    // MARK: - 把一段畫面存成影片

    /// 兩張畫面之間的空檔要小於這麼多秒，才算同一段
    static let sequenceGapSeconds = 10.0

    /// 那一張畫面所在的「一段」：同一個呼號、一張接一張，中間的空檔都不到 10 秒。回傳的順序由舊到新。
    ///
    /// 空檔是前一張收完到後一張開始送之間的時間（後一張收完的時刻減掉它那個模式一張的長度，再減前一張收完的時刻），
    /// 所以連續發射時是 0，中間漏掉一張時是一張的長度。
    /// 標頭沒有解出來、不知道呼號的畫面，時間接得上就跟著前面那一段（它是一段的開頭的話，跟著後面的）。
    /// 每一張畫面只屬於一段：不論從一段裡的哪一張問，得到的都是同一段。
    static func sequence(containing id: UUID, in history: [ReceivedFrame]) -> [ReceivedFrame] {
        guard let index = history.firstIndex(where: { $0.id == id }) else { return [] }
        /// older 收完之後到 newer 開始送，中間的空檔夠不夠短
        func contiguous(_ older: ReceivedFrame, _ newer: ReceivedFrame) -> Bool {
            guard older.rxSession == newer.rxSession else { return false }
            if let a = older.airStart, let b = newer.airStart {
                return b > a && b.timeIntervalSince(a) - older.pictureSeconds < sequenceGapSeconds
            }
            let started = newer.time.addingTimeInterval(-newer.pictureSeconds)
            return started.timeIntervalSince(older.time) < sequenceGapSeconds
        }
        // 1. 時間上接在一起的那一串（history 是新的在前：往後是更早的，往前是更晚的）
        var oldest = index, newest = index
        while oldest + 1 < history.count, contiguous(history[oldest + 1], history[oldest]) { oldest += 1 }
        while newest > 0, contiguous(history[newest], history[newest - 1]) { newest -= 1 }
        // 2. 這一串由舊到新照呼號分段：出現和這一段不一樣的呼號就是下一段的開頭
        var groups: [[ReceivedFrame]] = []
        var callsign = ""
        for frame in history[newest...oldest].reversed() {
            if groups.isEmpty || (!frame.callsign.isEmpty && !callsign.isEmpty && frame.callsign != callsign) {
                groups.append([frame])
                callsign = frame.callsign
            } else {
                groups[groups.count - 1].append(frame)
                if callsign.isEmpty { callsign = frame.callsign }
            }
        }
        return groups.first { group in group.contains { $0.id == id } } ?? []
    }

    /// 主畫面顯示的那一張所在的一段（由舊到新）；還沒有畫面時是空的。
    var displayedSequence: [ReceivedFrame] {
        displayedFrame.map { AppModel.sequence(containing: $0.id, in: history) } ?? []
    }

    var videoExportFrames: [ReceivedFrame] {
        choosingFrames ? history.reversed().filter { chosenFrameIDs.contains($0.id) } : displayedSequence
    }

    var videoExportCount: Int { choosingFrames ? chosenFrameIDs.count : displayedSequence.count }
    var canExportVideo: Bool { !exportingVideo && videoExportCount >= (choosingFrames ? 1 : 2) }

    /// 一段畫面存成影片時的預設檔名：呼號與第一張收到的時間。
    static func videoFileName(for frames: [ReceivedFrame]) -> String {
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.dateFormat = "yyyyMMdd-HHmmss"
        let known = frames.first { !$0.callsign.isEmpty }?.callsign ?? ""
        let call = known.isEmpty ? "unknown" : known.replacingOccurrences(of: "/", with: "-")
        return "NBTV-\(call)-\(formatter.string(from: frames.first?.time ?? Date())).mp4"
    }

    /// 影片的時間軸：每一張從它收到的時刻開始顯示，到下一張收到為止，所以影片的快慢和當時收到的一樣；
    /// 最後一張停留它那個模式一張的長度（至少一秒）。
    /// 手選可能跨時段。每張最多播放該模式一張的時間；最後一張依舊至少停一秒。
    static func videoTimeline(for frames: [ReceivedFrame], stampSNR: Bool = false,
                              manualSelection: Bool = false) -> (pictures: [SequenceVideo.Picture], lastHold: Double) {
        guard let first = frames.first, let last = frames.last else { return ([], 0) }
        var start = 0.0
        var pictures: [SequenceVideo.Picture] = []
        for (index, frame) in frames.enumerated() {
            let sourceTime = frame.airStart ?? frame.time
            if !manualSelection { start = sourceTime.timeIntervalSince(first.airStart ?? first.time) }
            let next = index + 1 < frames.count ? frames[index + 1] : nil
            let continuousSpeech = next?.receivedSpeech != nil && next?.rxSession == frame.rxSession
            let speech = !manualSelection && continuousSpeech
                ? frame.receivedSpeech : frame.receivedSpeech?.prefix(seconds: frame.pictureSeconds)
            pictures.append(.init(image: frame.image, start: start, label: stampSNR ? frame.videoSNRStamp : nil,
                                  receivedSpeech: speech))
            if manualSelection, let next {
                let gap = (next.airStart ?? next.time).timeIntervalSince(sourceTime)
                // A late HQ group can place its picture start before the previous reception.
                let contiguous = next.rxSession == frame.rxSession && gap > 0
                start += contiguous ? min(gap, frame.pictureSeconds) : frame.pictureSeconds
            }
        }
        return (pictures, max(1, last.pictureSeconds))
    }

    /// 把主畫面顯示的那一張所在的一段存成影片檔（.mp4、H.264、每秒 24 格）。只有一張的不存。
    /// 存檔的對話框下方有一個選項：在每一張的左上角印上訊雜比（見 VideoSaveOptions）。
    func saveDisplayedSequence() {
        guard canExportVideo else { return }
        let frames = videoExportFrames
        let manualSelection = choosingFrames
        let panel = NSSavePanel()
        panel.nameFieldStringValue = AppModel.videoFileName(for: frames)
        panel.allowedContentTypes = [.mpeg4Movie]
        let options = VideoSaveOptions(settings: settings)
        panel.accessoryView = options.view
        panel.begin { [weak self] response in
            _ = options   // 對話框開著的這段時間要留著它：核取方塊按下去是通知它
            guard response == .OK, let url = panel.url else { return }
            self?.exportSequence(frames, to: url, manualSelection: manualSelection)
        }
    }

    /// 在背景把一段畫面寫成影片檔；結果寫在底列（completion 是給測試用的）。
    /// 要不要在每一張的左上角印上訊雜比，照設定（settings.stampVideoSNR，存檔對話框裡的那個選項）。
    func exportSequence(_ frames: [ReceivedFrame], to url: URL, manualSelection: Bool = false,
                        completion: ((Result<SequenceVideo.Summary, Error>) -> Void)? = nil) {
        guard !frames.isEmpty, !exportingVideo else { return }
        exportingVideo = true
        let timeline = AppModel.videoTimeline(for: frames, stampSNR: settings.stampVideoSNR, manualSelection: manualSelection)
        exportQueue.async {
            let result = Result { try SequenceVideo.write(timeline.pictures, lastHold: timeline.lastHold, to: url) }
            DispatchQueue.main.async {
                self.exportingVideo = false
                switch result {
                case .success(let summary):
                    self.notice = L("影片已存成「%@」：%d 張，%@", url.lastPathComponent, summary.pictures, AppModel.clock(summary.seconds))
                case .failure(let error):
                    self.notice = L("影片存檔失敗：%@", error.localizedDescription)
                }
                completion?(result)
            }
        }
    }

    /// 新舊模型過渡期：切換發射使用的模型世代（接收端已同時支援新舊兩代）。
    func setModelGeneration(_ generation: ModelGeneration) {
        guard txPhase == .idle else { return }
        if generation == .cleanRoom, !LearnedModel.hasCleanRoomModels { return }
        settings.modelGeneration = generation
        if generation == .legacy {
            checkLegacyModelNotice()
        } else {
            showLegacyModelNotice = false
        }
    }

    /// 首次使用舊版模型時顯示一次性說明（非阻塞，不影響停發或關閉視窗）。
    func checkLegacyModelNotice() {
        guard live, LearnedModel.hasCleanRoomModels, settings.modelGeneration == .legacy,
              !settings.legacyModelNoticeSeen else { return }
        showLegacyModelNotice = true
    }

    func dismissLegacyModelNotice() {
        settings.legacyModelNoticeSeen = true
        showLegacyModelNotice = false
    }

    func switchToCleanRoomModels() {
        settings.legacyModelNoticeSeen = true
        showLegacyModelNotice = false
        if txPhase == .idle, LearnedModel.hasCleanRoomModels {
            settings.modelGeneration = .cleanRoom
        }
    }

    /// 語音來源設定：鏡頭模式固定鎖定為麥克風。
    func setVoiceSource(_ source: VoiceSource) {
        let resolved: VoiceSource = settings.sourceKind == .camera ? .microphone : source
        guard resolved != settings.voiceSource else { return }
        settings.voiceSource = resolved
        if txPhase == .transmitting, canHotSwitch, activeTransmitMode == .picture, settings.voiceEnabled {
            hotSwitchPictureOverlay()
        }
    }

    /// 處理應用程式內的自訂快捷鍵（目前支援開始／停止發射）。
    func handleHotkeyEvent(_ event: NSEvent) -> Bool {
        guard live, !setupWizardOpen, let shortcut = settings.transmitHotkey, shortcut.matches(event) else { return false }
        if NSApp.keyWindow?.firstResponder is NSTextView,
           !KeyShortcut.isFunctionKey(event.keyCode),
           shortcut.modifierFlags.intersection([.command, .control, .option]).isEmpty {
            return false
        }
        triggerTransmitHotkey()
        return true
    }

    func triggerTransmitHotkey() {
        if txPhase != .idle {
            toggleTransmit()
            return
        }
        if settings.callsign.isEmpty {
            notice = L("還沒設定呼號，請先到設定裡填寫")
            return
        }
        if decodingRecording {
            notice = L("正在解碼錄音檔，解完或按停止之後才能發射")
            return
        }
        if live && !canTransmit {
            notice = L("等來源有畫面後才能發射")
            return
        }
        toggleTransmit()
    }

    // MARK: - 發射來源

    func setSourceKind(_ kind: SourceKind) {
        guard settings.sourceKind != kind else { return }
        resumeVideoAfterPause = false
        if settings.sourceKind == .images { invalidateImageLookahead(selectionChanged: true) }
        scheduleRestoreSource = nil   // 定時發射中使用者自己換了來源：結束後就不再換回去
        settings.sourceKind = kind
        // 鏡頭與圖片序列沒有影片音軌：語音來源還選著「影片音軌」的話換成麥克風，按下發射才會有語音。
        // 換回影片檔時不會自動換回影片音軌。定時發射暫時換成影片檔、送完換回來的那兩次不經過這裡，語音來源不受影響
        if kind == .camera || (kind != .video && settings.voiceSource == .video) { settings.voiceSource = .microphone }
        restartSource()
    }

    func selectCamera(_ id: String) {
        settings.cameraID = id
        restartSource()
    }

    /// 目前選的鏡頭名稱。
    var cameraName: String {
        if let camera = cameras.first(where: { $0.id == settings.cameraID }) { return camera.name }
        return cameras.first?.name ?? L("沒有鏡頭")
    }

    func restartSource() {
        guard live else { return }
        sourceMessage = nil
        clearSourceFrame()
        switch settings.sourceKind {
        case .camera:
            video.pause()
            if pureVoiceSelected { camera.stop() } else { startCamera() }
        case .video:
            camera.stop()
            if video.url == nil {
                sourceMessage = L("還沒選擇影片檔")
            } else if settings.loopVideo && !pureVoiceSelected && pictureTransmission == .sending {
                video.play()   // 不循環的影片停在原來的位置，按下發射才開始播（見 goOnAir）
            }
        case .images:
            camera.stop()
            video.pause()
            // 預覽（下一張要送的那一張）由 uiTick 讀進來（見 refreshImagePreview）
            if imageFiles.isEmpty { sourceMessage = L("還沒選擇圖片") }
        }
    }

    /// 送出的畫面多大：跟著發射模式（模式 3 與 11–14 是 96×72，模式 4–7 與 15 是 192×144）。
    /// 沒在發射時是設定裡選的模式，發射中是這一次發射用的模式（txModeID 兩種情形都照實）。
    var txPictureSize: PictureSize { Modes.find(txModeID)?.pictureSize ?? .standard }

    /// 畫布目前的圖層；沒有打開（或沒有字）時是 nil。設定或畫面的大小改了就在這裡重算一次（不到一毫秒）。
    private func currentCanvas() -> CanvasLayer? {
        let style = settings.canvasStyle
        let picture = txPictureSize
        if style != canvasBuilt || picture != canvasBuiltPicture {
            canvasBuilt = style
            canvasBuiltPicture = picture
            canvasLayer = style.flatMap { CanvasLayer(style: $0, size: picture) }
            canvasVersion += 1
        }
        return canvasLayer
    }

    /// 把畫布的字印到一張來源畫面上（畫布沒開就原樣回傳）。發射前的每一張與右側欄的預覽都經過這裡。
    /// 畫面要是送出的大小（txPictureSize）。
    func applyCanvas(to rgb: Data) -> Data { currentCanvas()?.apply(to: rgb) ?? rgb }

    /// 打開、關掉畫布。第一次打開而還沒有填字的時候，先填上「CQ 呼號」。
    func setCanvasEnabled(_ on: Bool) {
        if on, settings.canvasText.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            settings.canvasText = settings.callsign.isEmpty ? "CQ" : "CQ \(settings.callsign)"
        }
        settings.canvasEnabled = on
    }

    /// 換了來源（或換了影片檔）：上一個來源留下的畫面不能再顯示，也不能再拿來發射。
    private func clearSourceFrame() {
        sourceEpoch += 1
        latestFrame.reset(acceptCamera: settings.sourceKind == .camera)
        previewVersion = -1
        imagePreviewKey = nil
        lastSourceRGB = nil
        pendingPreview = nil
        sourcePreview = nil
        sourceSize = nil
    }

    private func startCamera() {
        // 開發用：設了 NBTV_NO_DEVICES 就完全不開鏡頭（也就不會跳出相機權限的詢問）
        guard ProcessInfo.processInfo.environment["NBTV_NO_DEVICES"] == nil else {
            sourceMessage = L("沒有開鏡頭（NBTV_NO_DEVICES）")
            return
        }
        let begin = { [weak self] in
            // 等使用者回答權限的這段時間裡可能已經改選影片檔了，那就不要開鏡頭
            guard let self, self.settings.sourceKind == .camera, !self.pureVoiceSelected else { return }
            self.camera.start(deviceID: self.settings.cameraID) { error in
                DebugTap.log(error.map { "鏡頭開不起來：\($0)" } ?? "鏡頭開始擷取")
                DispatchQueue.main.async { if self.settings.sourceKind == .camera { self.sourceMessage = error } }
            }
        }
        switch AVCaptureDevice.authorizationStatus(for: .video) {
        case .authorized:
            begin()
        case .notDetermined:
            AVCaptureDevice.requestAccess(for: .video) { [weak self] granted in
                DispatchQueue.main.async {
                    if granted { begin() } else { self?.sourceMessage = L("沒有相機權限（系統設定 → 隱私權與安全性 → 相機）") }
                }
            }
        default:
            sourceMessage = L("沒有相機權限（系統設定 → 隱私權與安全性 → 相機）")
        }
    }

    func chooseVideoFile() {
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.movie, .video, .mpeg4Movie, .quickTimeMovie]
        panel.allowsMultipleSelection = false
        panel.begin { [weak self] response in
            guard response == .OK, let url = panel.url else { return }
            // 使用者自己選的影片記下來，下次啟動時自動開啟（見 reopenLastVideo）
            self?.openVideo(url) { ok in if ok { self?.settings.videoPath = url.path } }
        }
    }

    /// 上次選的影片檔還在的話，啟動時自動開啟：定時發射播的就是它，不必每次開 app 都重選。
    private func reopenLastVideo() {
        let path = settings.videoPath
        guard !path.isEmpty, video.url == nil, FileManager.default.fileExists(atPath: path) else { return }
        openVideo(URL(fileURLWithPath: path))
    }

    /// autoplay 是 nil 時照「循環播放」的設定：循環的影片開了就播；不循環的停在開頭，按下發射才開始播、播完自動停止發射。
    /// 來源不是影片檔的時候（從定時發射的面板選影片）只開啟，不播放。
    func openVideo(_ url: URL, autoplay: Bool? = nil, completion: ((Bool) -> Void)? = nil) {
        resumeVideoAfterPause = false
        if settings.sourceKind == .video {
            sourceMessage = nil
            clearSourceFrame()
        }
        video.loop = settings.loopVideo && !scheduledRun
        video.open(url) { [weak self] ok in
            guard let self else { return }
            if ok {
                self.videoName = url.lastPathComponent
                self.videoDuration = self.video.duration
                self.videoPosition = 0
                let isSource = self.settings.sourceKind == .video
                if !self.pureVoiceSelected, self.pictureTransmission == .sending, autoplay ?? (self.settings.loopVideo && isSource) {
                    self.video.play()
                } else if autoplay == nil, isSource {
                    self.video.seek(to: 0)   // 停在開頭；移一下位置，開頭那一格才會送出來當預覽
                }
            } else {
                self.videoName = nil
                self.videoDuration = 0
                // 來源是鏡頭時，預覽那一格是鏡頭的地方，訊息改放底列
                if self.settings.sourceKind == .video {
                    self.sourceMessage = L("無法播放這個影片檔")
                } else {
                    self.notice = L("無法播放影片檔「%@」", url.lastPathComponent)
                }
            }
            completion?(ok)
        }
    }

    func toggleVideoPlayback() {
        guard video.url != nil, pictureTransmission == .sending, !pureVoiceSelected || scheduledRun else { return }
        if video.isPlaying { video.pause() } else { video.play() }
        videoPlaying = video.isPlaying
    }

    func scrubVideo(to seconds: Double, editing: Bool) {
        scrubbing = editing
        videoPosition = seconds
        video.seek(to: seconds)
    }

    // MARK: - 發射來源：圖片序列
    //
    // 使用者選一批圖片（或一個資料夾），照檔名排好（見 ImageSequenceSource.files）。imageIndex 是「下一張要送的」，
    // 右側欄的預覽就是它。發射時每準備一張畫面就取這一張、位置往後移一張；沒有勾循環播放的話，
    // 播到最後一張時自動收尾，位置回到第一張。
    // 取走了卻沒有完整送出去的那一張會退回去，下一次發射從它開始，所以不會有哪一張被跳過：
    // 按停止時已經排進去、還沒開始播的（stopTransmit）；送到一半被切掉的、還沒開始送就取消的（endTransmit）。
    // 讀圖在 previewQueue 上做。讀不到的檔案從序列裡拿掉，並在底列說明。

    func chooseImages() {
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.image, .folder]
        panel.allowsMultipleSelection = true
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.message = L("選擇要依序發射的圖片（可以多選），或選資料夾：裡面的圖片全部加入。順序照檔名")
        panel.begin { [weak self] response in
            guard let self, response == .OK, self.openImages(panel.urls) > 0 else { return }
            // 使用者自己選的這一批記下來，下次啟動時自動帶回來（見 reopenLastImages）
            self.settings.imagePaths = self.imageFiles.map(\.path)
        }
    }

    /// 換一批圖片：選到的資料夾換成它裡面的圖片，照檔名排好，從第一張開始。回傳有幾張；
    /// 一張圖片都沒有的話維持原來那一批，在底列說明。
    @discardableResult
    func openImages(_ selection: [URL]) -> Int {
        let files = ImageSequenceSource.files(from: selection)
        guard !files.isEmpty else {
            notice = L("選的項目裡沒有可以讀取的圖片")
            return 0
        }
        setImages(files)
        return files.count
    }

    private func setImages(_ files: [URL]) {
        invalidateImageLookahead(selectionChanged: true)
        imageFiles = files
        imageIndex = 0
        previewQueue.async { [images] in images.forget() }
        DebugTap.log("圖片序列：\(files.count) 張，第一張「\(files[0].lastPathComponent)」")
        if settings.sourceKind == .images {
            sourceMessage = nil
            clearSourceFrame()
        }
    }

    /// 上次選的那一批圖片還在的話，啟動時自動帶回來（已經不在的檔案略過）。
    private func reopenLastImages() {
        guard imageFiles.isEmpty else { return }
        let files = settings.imagePaths.filter { FileManager.default.fileExists(atPath: $0) }.map { URL(fileURLWithPath: $0) }
        if !files.isEmpty { setImages(files) }
    }

    /// 圖片序列：改「下一張要送的」是第幾張（0 起算；超出範圍就停在第一張或最後一張）。
    func selectImage(_ index: Int) {
        guard !imageFiles.isEmpty else { return }
        invalidateImageLookahead(selectionChanged: true)
        let clamped = min(max(index, 0), imageFiles.count - 1)
        if clamped != imageIndex { imageIndex = clamped }
    }

    /// 下一張要送的那個圖片檔；還沒選圖片時是 nil
    var nextImage: URL? { imageFiles.indices.contains(imageIndex) ? imageFiles[imageIndex] : nil }

    /// 圖片序列的預覽：「下一張要送的」那一張縮成送出的大小（96×72，模式 4–7 與 15 是 192×144）、印上畫布的樣子。
    /// 位置、縮放方式、畫布或送出的大小變了就重算。
    /// 一次只算一張：還在算的時候位置又變了（拖著滑桿），等這一張算完再算最新的那一張，不會越積越多。
    private func refreshImagePreview() {
        guard !imagePreviewLoading, let url = nextImage else { return }
        let canvas = currentCanvas()
        let mode = settings.scaleMode
        let size = txPictureSize
        let key = ImagePreviewKey(url: url, scale: mode, canvas: canvasVersion, size: size)
        guard key != imagePreviewKey else { return }
        imagePreviewLoading = true
        let epoch = sourceEpoch
        // 順便把再下一張也先讀好：發射中輪到它的時候不必等（幾千萬像素的相片、RAW 檔要讀一陣子）
        let ahead = imageFiles[(imageIndex + 1) % imageFiles.count]
        previewQueue.async { [weak self, images] in
            let picture = images.picture(at: url)
            let rgb = picture.flatMap { FrameScaler.scale($0.image, mode: mode, size: size) }
            let image = rgb.flatMap { NBTV.image(fromRGB: canvas?.apply(to: $0) ?? $0) }
            DispatchQueue.main.async {
                guard let self else { return }
                self.imagePreviewLoading = false
                guard epoch == self.sourceEpoch else { return }   // 這段時間裡換了來源，或換了一批圖片
                guard let picture, let rgb else {
                    self.removeUnreadableImages([url])   // 下一次 uiTick 改算接替它的那一張
                    return
                }
                self.imagePreviewKey = key
                self.lastSourceRGB = rgb
                self.sourcePreview = image
                self.sourceSize = picture.size
            }
            if ahead != url { _ = images.picture(at: ahead) }
        }
    }

    /// 讀不到的圖片（檔案不見了、壞了）從序列裡拿掉，並在底列說明。
    /// 位置留在原來那一張上；原來那一張就是被拿掉的，那就是它後面的那一張（後面沒有了就回到第一張）。
    private func removeUnreadableImages(_ unreadable: [URL]) {
        let gone = Set(unreadable).intersection(imageFiles)
        guard !gone.isEmpty else { return }
        let keptBefore = imageFiles[..<min(imageIndex, imageFiles.count)].filter { !gone.contains($0) }.count
        imageFiles.removeAll { gone.contains($0) }
        imageIndex = keptBefore < imageFiles.count ? keptBefore : 0
        if gone.count == 1, let only = gone.first {
            notice = L("無法讀取圖片「%@」，已從序列中拿掉", only.lastPathComponent)
        } else {
            notice = L("有 %d 張圖片無法讀取，已從序列中拿掉", gone.count)
        }
        DebugTap.log("圖片序列：拿掉讀不到的 " + gone.map(\.lastPathComponent).sorted().joined(separator: "、") + "，剩 \(imageFiles.count) 張")
        if imageFiles.isEmpty, settings.sourceKind == .images {
            clearSourceFrame()
            sourceMessage = L("選的圖片都無法讀取")
        }
    }

    /// 圖片序列：讀「下一張要送的」那一張，縮成送出的大小。讀不到的從序列裡拿掉，改讀它後面那一張
    /// （勾了循環播放的話，找到最後一張還沒有，再從第一張找）。都讀不到時 rgb 是 nil、last 是 true。
    /// 位置在這一格確定要用的時候才往後移（見 accept）：取了之後才發現這次發射已經取消的話，這一張就不算取走。
    private func captureNextImage(_ completion: @escaping (SourceCapture) -> Void) {
        let revision = imageSelectionRevision
        let files = imageFiles, mode = settings.scaleMode, size = txPictureSize
        let start = min(imageIndex, max(files.count - 1, 0))
        let candidates = files.isEmpty ? [] : Array(files[start...]) + (settings.loopImages ? Array(files[..<start]) : [])
        previewQueue.async { [weak self, images] in
            var unreadable: [URL] = []
            var taken: (url: URL, rgb: Data)?
            for url in candidates {
                if let picture = images.picture(at: url), let rgb = FrameScaler.scale(picture.image, mode: mode, size: size) {
                    taken = (url, rgb)
                    break
                }
                unreadable.append(url)
            }
            DispatchQueue.main.async {
                guard let self else { return }
                // 後面沒有讀得到的了：這一輪到此為止，位置回到第一張
                if revision == self.imageSelectionRevision {
                    self.removeUnreadableImages(unreadable)
                    if taken == nil, self.imageIndex != 0 { self.imageIndex = 0 }
                }
                completion(SourceCapture(rgb: taken?.rgb, last: taken == nil, image: taken?.url))
            }
        }
    }

    /// 取到的這一格確定要拿去編碼了。來源是圖片序列時：位置往後移一張（下一次取到的是下一張），
    /// 並記下這一張還沒排進輸出佇列（見 putBackImage）。
    /// 回傳來源是不是到這一格為止（影片播完了；不循環的圖片序列送到最後一張）：是的話，這一張排進去之後就收尾。
    private func accept(_ capture: SourceCapture) -> Bool {
        guard let url = capture.image else { return capture.last }
        txPendingImage = url
        guard let position = imageFiles.firstIndex(of: url) else { return false }   // 這段時間裡換了一批圖片
        let atEnd = position + 1 >= imageFiles.count
        imageIndex = atEnd ? 0 : position + 1
        return atEnd && !settings.loopImages
    }

    /// 圖片序列：取走了卻沒有完整送出去的那一張退回去，下一次取到的就是它。
    private func putBackImage(_ url: URL?) {
        guard let url, let index = imageFiles.firstIndex(of: url), index != imageIndex else { return }
        imageIndex = index
        AppModel.trace?("圖片序列：「\(url.lastPathComponent)」沒有送完，下一次從它開始")
    }

    /// 示範用：把「下一張要送的」那一張圖片直接讀進來當預覽（不經過計時器）。讀到了回傳 true。
    func demoLoadImage() -> Bool {
        guard let url = nextImage, let picture = ImageSequenceSource.load(url),
              let rgb = FrameScaler.scale(picture.image, mode: settings.scaleMode, size: txPictureSize) else { return false }
        lastSourceRGB = rgb
        sourcePreview = NBTV.image(fromRGB: applyCanvas(to: rgb))
        sourceSize = picture.size
        return true
    }

    /// 接收的更新：照順序套用；重新開始接收之前留下來的不算。
    private func applyQueuedUpdates() {
        if let engine {
            for update in queuedUpdates where update.generation == engine.generation && update.receptionRevision == engine.receptionRevision {
                apply(update)
            }
        }
        queuedUpdates.removeAll()
    }

    /// 每 0.1 秒一次：把這段時間累積的結果一起反映到畫面上。
    func signalRecordingAction(transmit: Bool) {
        guard live, let engine else { return }
        let recorder = transmit ? engine.output.signalRecording : engine.rxSignalRecording
        if signalFiles[transmit] != nil {
            nbtv_signal_stop(recorder.handle)
            return
        }
        let panel = NSSavePanel()
        panel.allowedContentTypes = [.wav]
        panel.nameFieldStringValue = transmit ? "NBeeTV-TX.wav" : "NBeeTV-RX.wav"
        panel.begin { [weak self] response in
            guard response == .OK, let url = panel.url else { return }
            self?.startSignalRecording(transmit: transmit, url: url)
        }
    }

    func startSignalRecording(transmit: Bool, url: URL) {
        guard live, let engine, signalFiles[transmit] == nil else { return }
        let recorder = transmit ? engine.output.signalRecording : engine.rxSignalRecording
        guard signalFiles[!transmit]?.standardizedFileURL != url.standardizedFileURL,
              nbtv_signal_start(recorder.handle, url.path) == NBTV_SIGNAL_RECORDING else {
            notice = L("無法儲存訊號錄音：%@", url.path)
            return
        }
        signalFiles[transmit] = url
    }

    private func checkSignalRecordings() {
        guard let engine else { return }
        for (tx, file) in signalFiles {
            let state = nbtv_signal_state(tx ? engine.output.signalRecording.handle : engine.rxSignalRecording.handle)
            if state == NBTV_SIGNAL_RECORDING || state == NBTV_SIGNAL_FINISHING { continue }
            if state == NBTV_SIGNAL_SAVED {
                notice = L("已儲存訊號錄音：%@", file.path)
            } else {
                let why: String
                switch Int(state) {
                case NBTV_SIGNAL_NO_SAMPLES: why = L("錄音期間沒有收到音訊取樣")
                case NBTV_SIGNAL_OVERRUN, NBTV_SIGNAL_SAVED_OVERRUN: why = L("磁碟寫入太慢，錄音緩衝區已滿")
                case NBTV_SIGNAL_SIZE, NBTV_SIGNAL_SAVED_LIMIT: why = L("錄音已達 WAV 大小上限")
                default: why = L("無法寫入或完成 WAV 檔案")
                }
                if state == NBTV_SIGNAL_SAVED_OVERRUN || state == NBTV_SIGNAL_SAVED_LIMIT {
                    notice = L("訊號錄音已提早結束，已保留 %@（%@）", file.path, why)
                } else {
                    notice = L("無法儲存訊號錄音：%@", file.path + " — " + why)
                }
            }
            signalFiles.removeValue(forKey: tx)
        }
    }

    private func uiTick() {
        refreshReporter()
        pollCATModeMonitor()
        checkSignalRecordings()
        applyQueuedUpdates()
        if let voiceStatusExpiry, DispatchTime.now() >= voiceStatusExpiry { clearVoiceState() }
        scheduleTick()   // 定時發射：到時間了嗎（排在接收的更新後面，「正在收別人的畫面」才是最新的）
        // 發射：送出去的訊號的頻譜，以及目前這張的進度
        if !queuedMonitorRows.isEmpty {
            if isOnAir { appendSpectrum(queuedMonitorRows, reference: .transmit) }
            queuedMonitorRows.removeAll()
        }
        publishTransmitDisplay()
        // 發射期間顯示語音來源的電平（整數的 dB，變了才更新）。
        let sourceLevel = isOnAir && txVoiceActive && !txVoiceFinished ? voicePath.levelDb.rounded() : nil
        if sourceLevel != voiceTxLevelDb { voiceTxLevelDb = sourceLevel }
        // 發射來源
        if video.url != nil {
            // 畫面只在來源是影片檔時才取；播放的位置與狀態隨時照實更新（來源是鏡頭時影片也可能開著，定時發射要用）
            if settings.sourceKind == .video, let buffer = video.copyCurrentFrame() { latestFrame.set(buffer, turns: video.quarterTurns) }
            let position = video.position, playing = video.isPlaying
            if !scrubbing, position != videoPosition { videoPosition = position }
            if playing != videoPlaying { videoPlaying = playing }
        }
        if let preview = pendingPreview {
            pendingPreview = nil
            sourcePreview = preview.image
            sourceSize = preview.size
        }
        if settings.sourceKind == .images { refreshImagePreview() } else { refreshPreview() }
    }

    private func publishTransmitDisplay() {
        guard isOnAir, let display = txDisplay else { return }
        if txFrameNumber != display.number || txPreview == nil {
            txFrameNumber = display.number
            // 預覽另外解的模式：這一張的預覽可能還沒解好，先留著上一張的，解好了再換（見 decodeNextTransmitPreview）
            if let preview = display.preview { txPreview = preview }
        }
        if txFramesSent != display.sent { txFramesSent = display.sent }
        txFrameProgress = display.progress
        txElapsed = display.elapsed
    }

    /// 來源有新的一格（或縮放方式、畫布、送出的畫面大小改了）時，重算預覽。預覽就是會送出去的樣子：
    /// 和送出的畫面一樣大（96×72，模式 4–7 與 15 是 192×144），畫布的字也印在上面。
    private func refreshPreview() {
        let (buffer, turns, version) = latestFrame.get()
        let mode = settings.scaleMode
        let picture = txPictureSize
        let canvas = currentCanvas()
        let restyled = mode != previewScale || canvasVersion != previewCanvasVersion || picture != previewPicture
        guard let buffer, version != previewVersion || restyled else { return }
        // 把整格來源畫面縮小並不便宜：來源一直在動時每秒更新 5 次就夠了；改縮放方式、改畫布或剛換來源時立刻更新
        let now = Date()
        guard restyled || sourcePreview == nil || now.timeIntervalSince(previewTime) >= 0.19 else { return }
        previewTime = now
        previewVersion = version
        previewScale = mode
        previewPicture = picture
        previewCanvasVersion = canvasVersion
        let epoch = sourceEpoch
        previewQueue.async { [weak self] in
            guard let frame = FrameScaler.scale(buffer, mode: mode, quarterTurns: turns, size: picture) else { return }
            let image = NBTV.image(fromRGB: canvas?.apply(to: frame.rgb) ?? frame.rgb)
            DispatchQueue.main.async {
                guard let self, epoch == self.sourceEpoch else { return }   // 這段時間裡換了來源
                self.lastSourceRGB = frame.rgb
                self.pendingPreview = (image, frame.sourceSize)   // 下一次 uiTick 顯示
            }
        }
    }

    /// 取來源當下那一格（縮成送出的大小，還沒有印上畫布的字）。鏡頭與影片檔沒有新的畫面時沿用上一格
    /// （上一格是照另一種畫面大小縮的話，換成現在的大小）；
    /// 圖片序列取的是「下一張要送的」那一張（見 captureNextImage）。取到之後確定要用，再呼叫 accept。
    private func captureSourceFrame(_ completion: @escaping (SourceCapture) -> Void) {
        if settings.sourceKind == .images {
            captureNextImage(completion)
            return
        }
        // 來源的影片已經播完：這次取到的是它的最後一格
        let last = videoFinished
        if settings.sourceKind == .video, let buffer = video.copyCurrentFrame() { latestFrame.set(buffer, turns: video.quarterTurns) }
        let (buffer, turns, _) = latestFrame.get()
        let mode = settings.scaleMode
        let picture = txPictureSize
        let fallback = lastSourceRGB
        previewQueue.async {
            let rgb = buffer.flatMap { FrameScaler.scale($0, mode: mode, quarterTurns: turns, size: picture)?.rgb }
                ?? fallback.flatMap { FrameScaler.resize($0, to: picture) }
            DispatchQueue.main.async { completion(SourceCapture(rgb: rgb, last: last)) }
        }
    }

    /// 示範用：取影片目前位置的那一格當預覽（不經過計時器）。取到了回傳 true。
    func demoGrabVideoFrame() -> Bool {
        guard let buffer = video.copyCurrentFrame(),
              let frame = FrameScaler.scale(buffer, mode: settings.scaleMode, quarterTurns: video.quarterTurns, size: txPictureSize) else { return false }
        lastSourceRGB = frame.rgb
        sourcePreview = NBTV.image(fromRGB: applyCanvas(to: frame.rgb))
        sourceSize = frame.sourceSize
        videoPosition = video.position
        videoPlaying = video.isPlaying
        return true
    }

    /// 有來源畫面可以發射嗎？
    var canTransmit: Bool { live && !setupWizardOpen && !pttTesting && !catBusy && txPhase == .idle && (pureVoiceSelected || lastSourceRGB != nil || latestFrame.get().buffer != nil) }

    // MARK: - 發射
    //
    // 流程：取來源的一格 → 編碼（txQueue）→ 按下 PTT（pttQueue）→ 開輸出裝置、排入 0.3 秒靜音與第一張
    // → 每張依來源準備下一張，緊接著排進去 → 按停止後送完目前這張、補上尾巴 → 放開 PTT → 回到接收。
    // 這些步驟分散在幾條佇列上，每一步回到主執行緒時都要先確認這次發射還沒被取消（txSession 沒變）。

    /// 手動暫停保留音訊裝置與 PTT。可選擇維持分頻，或在圖片排空後切換到標準語音。
    func togglePicturePause() {
        guard canPausePicture else { return }
        let voice = txPictureVoiceLayout?.splitVoice ?? .voiceOnlyV2
        hotSwitchTransmit(to: picturePaused ? .picture : .voice(voice), syncSettings: false)
    }

    /// 發射中不斷開 PTT，在影像與各純語音模式間切換。
    func hotSwitchTransmit(to target: TransmitMode, syncSettings: Bool) {
        guard canHotSwitch, let engine, target != activeTransmitMode else { return }
        if case .voice(let layout) = target, !layout.voiceOnly { return }
        if target == .picture, !canHotSwitchToPicture {
            notice = L("等來源有畫面後才能發射")
            return
        }
        txHasHotSwitched = true
        if syncSettings {
            switch target {
            case .picture:
                if settings.voiceOnly { settings.voiceOnly = false }
            case .voice(let layout):
                if settings.voiceOnlyLayout != layout { settings.voiceOnlyLayout = layout }
                if !settings.voiceOnly { settings.voiceOnly = true }
            }
        }
        if pictureTransmission == .sending {
            hotSwitchTarget = target
            pictureTransmission = .draining
            resumeVideoAfterPause = settings.sourceKind == .video && video.isPlaying
            pauseVideoWithTransmit()
            // 開頭 PTT 的前置靜音期間，第一張仍須傳送。只退回尚未開始的下一張。
            let dropped = onAir.count > 1 ? dropQueuedFrame() : nil
            putBackImage(dropped?.image ?? txPendingImage)
            txPendingImage = nil
            txImageStyle = nil
            txLastImageQueued = false
            pictureGeneration += 1
            txShortenedPicture = finishCurrentGroup(output: engine.output)
            txVoicePlayed = engine.output.voicePlayedSamples
            txVoiceProgressAt = ProcessInfo.processInfo.systemUptime
            if !txPreparing { queueTail() }
            return
        }
        if target == .picture {
            enterPictureFromVoice(output: engine.output)
        } else {
            enterVoiceTarget(target, output: engine.output)
        }
    }

    /// 影像發射中熱切換「影像疊加語音」開關、FM 版面或語音來源，不斷開 PTT。
    func hotSwitchPictureOverlay() {
        guard canHotSwitch, pictureTransmission == .sending, let engine, let mode = txMode else { return }
        let desiredSource: VoiceSource = settings.sourceKind == .camera ? .microphone : settings.voiceSource
        var desiredOverlay: VoiceLayout? = nil
        if Voice.available, settings.voiceEnabled {
            let candidate = compatiblePictureVoiceLayout(for: mode)
            if desiredSource == .video, settings.sourceKind != .video || video.audioTrack == nil {
                notice = settings.sourceKind != .video ? L("影片音軌需要選擇影片檔作為發射來源")
                    : video.url == nil ? L("尚未選擇影片檔") : L("這部影片沒有音軌，這次只送畫面")
            } else if candidate.supports(mode) {
                desiredOverlay = candidate
            }
        }
        if desiredOverlay == txPictureVoiceLayout, desiredOverlay == nil || desiredSource == txPictureVoiceSource {
            return
        }
        txHasHotSwitched = true
        hotSwitchTarget = .picture
        pictureTransmission = .draining
        resumeVideoAfterPause = settings.sourceKind == .video && video.isPlaying
        pauseVideoWithTransmit()
        let dropped = onAir.count > 1 ? dropQueuedFrame() : nil
        putBackImage(dropped?.image ?? txPendingImage)
        txPendingImage = nil
        txImageStyle = nil
        txLastImageQueued = false
        pictureGeneration += 1
        txShortenedPicture = finishCurrentGroup(output: engine.output)
        txVoicePlayed = engine.output.voicePlayedSamples
        txVoiceProgressAt = ProcessInfo.processInfo.systemUptime
        if !txPreparing { queueTail() }
    }

    private func reconfigurePictureOverlay(output: AudioOutput) {
        guard let mode = txMode else { return }
        let now = ProcessInfo.processInfo.systemUptime
        let session = txSession
        let voiceSource: VoiceSource = settings.sourceKind == .camera ? .microphone : settings.voiceSource
        var overlay: VoiceLayout? = nil
        if Voice.available, settings.voiceEnabled {
            let candidate = compatiblePictureVoiceLayout(for: mode)
            if voiceSource == .video, settings.sourceKind != .video || video.audioTrack == nil {
                notice = settings.sourceKind != .video ? L("影片音軌需要選擇影片檔作為發射來源")
                    : video.url == nil ? L("尚未選擇影片檔") : L("這部影片沒有音軌，這次只送畫面")
            } else if candidate.supports(mode) {
                overlay = candidate
            }
        }
        txPictureVoiceLayout = overlay
        txPictureVoiceSource = voiceSource
        usesStandardPauseVoice = overlay == .hfSplitV2 && voiceSource == .microphone && settings.standardV2OnPause
        let callsign = settings.callsign
        let generation = txModelGeneration
        let groups = mode.transmitGroups(hqGroups: settings.hqGroups, voice: overlay, singleGroup: settings.hfSplitSingleModes.contains(mode.id))
        hotSwitchTransmitterReady = false
        txQueue.async { [weak self] in
            guard let self else { return }
            self.transmitter.discardLast()
            _ = self.transmitter.finish()
            self.transmitter.setModelGeneration(generation)
            let ok = self.transmitter.setDuplex(overlay, modeID: mode.id) && self.transmitter.setMode(mode.id) &&
                (!mode.progressive || self.transmitter.setPictureGroups(modeID: mode.id, groups: groups))
            if ok { self.transmitter.setCallsign(callsign) }
            DispatchQueue.main.async {
                guard session == self.txSession else { return }
                if !ok {
                    self.failTransmit(L("畫面編碼失敗"))
                    return
                }
                self.hotSwitchTransmitterReady = true
            }
        }
        if let overlay { output.setVoiceTiming(overlay) }
        if let overlay, voiceSource == .microphone {
            if voicePath.isHotSwitchActive {
                guard let end = voicePath.switchMode(overlay.pauseMode) else {
                    failTransmit(L("無法切換語音，已停止發射"))
                    return
                }
                voiceSwitchEnd = end
            } else if txVoiceActive, !txVoiceFinished {
                voiceSwitchEnd = voicePath.finishMovieForHotSwitch() ?? output.voicePlayedSamples
                txVoiceActive = false
                voiceTxOn = false
            } else {
                voiceSwitchEnd = output.voicePlayedSamples
            }
        } else {
            if voicePath.isHotSwitchActive {
                guard let end = voicePath.switchMode(Int32(NBTV_PAUSE_MODE_OFF)) else {
                    failTransmit(L("無法切換語音，已停止發射"))
                    return
                }
                voiceSwitchEnd = end
            } else if txVoiceActive, !txVoiceFinished {
                voiceSwitchEnd = voicePath.finishMovieForHotSwitch() ?? output.voicePlayedSamples
                txVoiceActive = false
                voiceTxOn = false
            } else {
                voiceSwitchEnd = output.voicePlayedSamples
            }
        }
        hotSwitchTarget = .picture
        pictureTransmission = .switchingVoice
        txVoicePlayed = output.voicePlayedSamples
        txVoiceProgressAt = now
    }

    private func enterVoiceTarget(_ target: TransmitMode, output: AudioOutput) {
        let now = ProcessInfo.processInfo.systemUptime
        // 暫停圖片時，NORA V2 繼續使用原本的分頻，不重啟編碼器，也不切到純語音頻帶。
        if txHasPictureSession, let overlay = txPictureVoiceLayout, overlay.hfSplit || overlay.splitNora,
           target == .voice(overlay.splitVoice), txVoiceLayout == overlay,
           txPictureVoiceSource == .microphone, !usesStandardPauseVoice, voicePath.isHotSwitchActive {
            hotSwitchTarget = nil
            pictureTransmission = .voiceOnly
            txVoicePlayed = output.voicePlayedSamples
            txVoiceProgressAt = now
            publishTransmitDisplay()
            refreshReporter()
            return
        }
        guard case .voice(let targetLayout) = target else { return }
        output.setVoiceTiming(targetLayout)
        if voicePath.isHotSwitchActive {
            guard let end = voicePath.switchMode(targetLayout.pauseMode) else {
                failTransmit(L("無法切換語音，已停止發射"))
                return
            }
            hotSwitchTarget = target
            voiceSwitchEnd = end
            pictureTransmission = .switchingVoice
            txVoicePlayed = output.voicePlayedSamples
            txVoiceProgressAt = now
            return
        }
        // 從純影像（無語音）或影片音軌熱切到麥克風純語音
        var boundary: Int64?
        if txVoiceActive, !txVoiceFinished {
            boundary = voicePath.finishMovieForHotSwitch()
            txVoiceActive = false
            voiceTxOn = false
        }
        txVoiceSource = .microphone
        startVoicePath(targetLayout, output: output)
        guard txVoiceActive else {
            failTransmit(notice ?? L("無法切換語音，已停止發射"))
            return
        }
        txVoiceFinished = false
        txVoicePlayed = output.voicePlayedSamples
        txVoiceProgressAt = now
        if let boundary {
            hotSwitchTarget = target
            voiceSwitchEnd = boundary
            pictureTransmission = .switchingVoice
        } else {
            txVoiceLayout = targetLayout
            hotSwitchTarget = nil
            pictureTransmission = .voiceOnly
            publishTransmitDisplay()
            refreshReporter()
        }
    }

    private func enterPictureFromVoice(output: AudioOutput) {
        let modeID = txHasPictureSession ? txModeID : settings.txModeID
        guard let mode = Modes.find(modeID) else { return }
        let now = ProcessInfo.processInfo.systemUptime
        let session = txSession
        if !txHasPictureSession {
            let generation = settings.modelGeneration
            txModeID = mode.id
            txModelGeneration = generation
            if generation == .legacy { checkLegacyModelNotice() }
            let voiceSource: VoiceSource = settings.sourceKind == .camera ? .microphone : settings.voiceSource
            var overlay: VoiceLayout? = nil
            if Voice.available, settings.voiceEnabled {
                let candidate = compatiblePictureVoiceLayout(for: mode)
                if voiceSource == .video, settings.sourceKind != .video || video.audioTrack == nil {
                    notice = settings.sourceKind != .video ? L("影片音軌需要選擇影片檔作為發射來源")
                        : video.url == nil ? L("尚未選擇影片檔") : L("這部影片沒有音軌，這次只送畫面")
                } else if candidate.supports(mode) {
                    overlay = candidate
                }
            }
            txPictureVoiceLayout = overlay
            txPictureVoiceSource = voiceSource
            usesStandardPauseVoice = overlay == .hfSplitV2 && voiceSource == .microphone && settings.standardV2OnPause
            let callsign = settings.callsign
            let groups = mode.transmitGroups(hqGroups: settings.hqGroups, voice: overlay, singleGroup: settings.hfSplitSingleModes.contains(mode.id))
            hotSwitchTransmitterReady = false
            txQueue.async { [weak self] in
                guard let self else { return }
                self.transmitter.discardLast()
                _ = self.transmitter.finish()
                self.transmitter.setModelGeneration(generation)
                let ok = self.transmitter.setDuplex(overlay, modeID: mode.id) && self.transmitter.setMode(mode.id) &&
                    (!mode.progressive || self.transmitter.setPictureGroups(modeID: mode.id, groups: groups))
                if ok { self.transmitter.setCallsign(callsign) }
                DispatchQueue.main.async {
                    guard session == self.txSession else { return }
                    if !ok {
                        self.failTransmit(L("畫面編碼失敗"))
                        return
                    }
                    self.hotSwitchTransmitterReady = true
                }
            }
            if settings.sourceKind == .camera, uiTimer != nil { startCamera() }
        }
        // 不需要切換語音頻帶（維持分頻暫停且已有影像發射機）
        if txHasPictureSession, let overlay = txPictureVoiceLayout, txPictureVoiceSource == .microphone,
           voicePath.isHotSwitchActive, txVoiceLayout == overlay {
            finishEnterPicture(output: output)
            return
        }
        let targetPauseMode: Int32
        if let overlay = txPictureVoiceLayout { output.setVoiceTiming(overlay) }
        if let overlay = txPictureVoiceLayout, txPictureVoiceSource == .microphone {
            targetPauseMode = overlay.pauseMode
        } else {
            targetPauseMode = Int32(NBTV_PAUSE_MODE_OFF)
        }
        if voicePath.isHotSwitchActive {
            guard let end = voicePath.switchMode(targetPauseMode) else {
                failTransmit(L("無法切換語音，已停止發射"))
                return
            }
            hotSwitchTarget = .picture
            voiceSwitchEnd = end
            pictureTransmission = .switchingVoice
            txVoicePlayed = output.voicePlayedSamples
            txVoiceProgressAt = now
        } else {
            hotSwitchTarget = .picture
            voiceSwitchEnd = output.voicePlayedSamples
            pictureTransmission = .switchingVoice
            txVoicePlayed = output.voicePlayedSamples
            txVoiceProgressAt = now
        }
    }

    private func finishEnterPicture(output: AudioOutput) {
        if !txHasPictureSession {
            txHasPictureSession = true
            onAir.removeAll()
            txNextNumber = 1
            txFramesSent = 0
            txFrameNumber = 0
            txFrameProgress = 0
            txPreview = nil
            txPreviewWaiting = nil
            if settings.sourceKind == .video, video.url != nil, !video.isPlaying {
                video.play()
                videoPlaying = video.isPlaying
            }
        }
        txEnd = output.playedSamples
        txMonitored = txEnd
        txVoiceSource = txPictureVoiceSource
        if let overlay = txPictureVoiceLayout {
            if txPictureVoiceSource == .video {
                voicePath.stop()
                txVoiceActive = false
                voiceTxOn = false
                txVoiceFinished = false
                startVoicePath(overlay, output: output)
            } else if !voicePath.isHotSwitchActive {
                txVoiceFinished = false
                startVoicePath(overlay, output: output)
            } else {
                voiceTxOn = txVoiceActive
            }
            if !txVoiceActive {
                txPictureVoiceLayout = nil
                usesStandardPauseVoice = false
            }
        } else {
            voiceTxOn = false
            voiceTxLevelDb = nil
        }
        txVoiceLayout = txPictureVoiceLayout
        hotSwitchTarget = nil
        resumePictures()
    }

    private func resumePictures() {
        pictureGeneration += 1
        pictureTransmission = .sending
        txShortenedPicture = false
        txTailState = 0
        txDrySince = -1
        txCameraWarmupAttempts = 0
        if resumeVideoAfterPause, settings.sourceKind == .video, video.url != nil {
            video.play()
            videoPlaying = video.isPlaying
        }
        resumeVideoAfterPause = false
        prepareNextFrame()
        refreshReporter()
        AppModel.trace?("恢復影像：開始準備下一張")
    }

    /// HQ 每組都可獨立解碼。保留搬頻、重取樣濾波器約 20 ms 的延遲，
    /// 在邊界淡出最後 4 ms。最後一組保留原本的完整尾端（含模式 9 保護間隔）。
    private func finishCurrentGroup(output: AudioOutput) -> Bool {
        guard let mode = txMode, mode.progressive, let frame = onAir.last else { return false }
        let rate = NBTV.sampleRate
        let slow = txPictureVoiceLayout?.slowFactor ?? 1.0
        let group = Int64((mode.frameSeconds * slow * Double(rate)).rounded())
        let elapsed = max(0, output.playedSamples - frame.start)
        var end = frame.start + (elapsed / group + 1) * group
        while end + group / 2 < frame.end {
            let cut = end + Int64(rate / 50)
            if output.discardQueued(from: cut, fadeSamples: rate / 250) {
                txEnd = cut
                onAir[onAir.count - 1].end = cut
                return true
            }
            // 音效裝置在讀取位置與截短之間已經越過邊界，改等下一組。
            end += group
        }
        return false
    }

    func toggleTransmit() {
        switch txPhase {
        case .idle: startTransmit()
        case .starting, .transmitting: stopTransmit()
        case .stopping:
            // 已經在收尾了又按一次：不等這一張送完，立刻停止
            if ProcessInfo.processInfo.systemUptime - txStoppingAt >= AppModel.abortGuardSeconds { abortTransmit() }
        }
    }

    /// 不等目前這張送完，立刻停止輸出、放開 PTT、回到接收。最後這一張不完整，對方解不出來。
    /// 平常按停止是「送完目前這張」；這個是給等不及的時候用的（頻率不對、蓋到別人）。
    func abortTransmit() {
        guard txPhase == .transmitting || txPhase == .stopping else { return }
        DebugTap.log("立刻停止發射")
        AppModel.trace?("立刻停止發射：最後一張沒有送完")
        endTransmit(failure: L("按了立刻停止，最後一張沒有送完"))
    }

    /// fromStart：來源是影片檔時先回到開頭再開始（定時發射用）；平常是從影片目前的位置接著播。
    func startTransmit(fromStart: Bool = false) {
        let pictureMode = Modes.find(settings.txModeID)
        guard live, !setupWizardOpen, !pttTesting, !catBusy, txPhase == .idle, pictureMode != nil || (pureVoiceSelected && !scheduledRun) else { return }
        if allowReporting {
            reporterEditing = false
            reporterFrequencyFocused = false
        }
        guard !settings.callsign.isEmpty else {
            notice = L("還沒設定呼號，不能發射")
            return
        }
        if decodingRecording {
            // 解錄音檔的時候不能發射；定時發射到了時間就先停下來（已經解出來的留著）
            guard scheduledRun else {
                notice = L("正在解碼錄音檔，解完或按停止之後才能發射")
                return
            }
            stopRecordingDecode(L("定時發射開始"))
        }
        notice = nil
        showModeMenu = false
        txSession += 1
        let session = txSession
        if reporterTarget?.network == false { cancelReporterRead() }
        txPhase = .starting
        txModeID = settings.txModeID
        txElapsed = 0
        txFramesSent = 0
        txFrameNumber = 0
        txFrameProgress = 0
        txPreview = nil
        txPreviewWaiting = nil
        txWaveform = []
        txWaveformVersion = 0
        onAir.removeAll()
        txNextNumber = 1
        txPreparing = true
        txDrySince = -1
        txTailState = 0
        txDisplay = nil
        txLastRGB = nil
        txPendingImage = nil
        txLastImageQueued = false
        txImageStyle = nil
        // 這一次是不是和語音一起送，按下去的時候就定了：發射中改開關不影響這一次
        let duplex = voiceWithTransmit ? requestedTransmitVoiceLayout : nil
        if Voice.available, settings.voiceEnabled, !scheduledRun, let problem = movieVoiceProblem { notice = problem }
        txVoiceSource = (duplex?.voiceOnly == true || settings.sourceKind == .camera) ? .microphone : settings.voiceSource
        txVoiceLayout = duplex
        txHasPictureSession = duplex?.voiceOnly != true
        txPictureVoiceLayout = txHasPictureSession ? duplex : nil
        txPictureVoiceSource = txVoiceSource
        txHasHotSwitched = false
        hotSwitchTarget = nil
        hotSwitchTransmitterReady = true
        txCameraWarmupAttempts = 0
        pictureTransmission = txHasPictureSession ? .sending : .voiceOnly
        usesStandardPauseVoice = duplex == .hfSplitV2 && txVoiceSource == .microphone && !scheduledRun && settings.standardV2OnPause
        txVoiceActive = false
        txVoiceFinished = false
        if duplex?.voiceOnly == true {
            txPreparing = false
            keyTransmitter(first: nil, session: session)
            return
        }
        let generation = settings.modelGeneration
        txModelGeneration = generation
        if generation == .legacy { checkLegacyModelNotice() }
        guard let mode = pictureMode else { failTransmit(L("app 裡沒有這個模式的模型，不能發射")); return }
        let callsign = settings.callsign
        let groups = mode.transmitGroups(hqGroups: settings.hqGroups, voice: duplex, singleGroup: settings.hfSplitSingleModes.contains(mode.id))
        DebugTap.log("按下發射：模式 \(mode.id)、模型世代 \(generation.rawValue)、來源 \(settings.sourceKind.rawValue)\(duplex != nil ? "、和語音一起送" : "")")
        let encodeFirst = { [weak self] in
            guard let self, session == self.txSession else { return }
            self.captureSourceFrame { [weak self] capture in
                guard let self, session == self.txSession else { return }
                guard let rgb = capture.rgb else {
                    self.failTransmit(L("沒有來源畫面可以發射"))
                    return
                }
                // 圖片序列只剩這一張要送（沒有勾循環播放）：它排進去之後就收尾（見 goOnAir）。
                // 影片不會在第一張就播完（停在結尾的影片，上面已經先回到開頭了）
                let ended = self.accept(capture)
                self.txLastImageQueued = ended && capture.image != nil
                self.txLastRGB = rgb
                let picture = self.applyCanvas(to: rgb)   // 畫布的字在這裡印上去；txLastRGB 留的是沒有印字的
                let apart = mode.previewApart
                let tag = self.txContactTag
                self.txQueue.async {
                    // 上一次若有編好卻沒送出去的幀（取消、PTT 失敗），先取消它，再把重取樣濾波器清乾淨
                    self.transmitter.discardLast()
                    _ = self.transmitter.finish()
                    self.transmitter.setModelGeneration(generation)
                    guard self.transmitter.setDuplex(duplex, modeID: mode.id), self.transmitter.setMode(mode.id),
                          !mode.progressive || self.transmitter.setPictureGroups(modeID: mode.id, groups: groups) else {
                        DispatchQueue.main.async { self.firstFrameReady(nil, session: session) }
                        return
                    }
                    self.transmitter.setCallsign(callsign)
                    let began = Date()
                    let frame = self.transmitter.encode(rgb: picture, previewApart: apart, tag: tag)
                    let spent = Date().timeIntervalSince(began)
                    DispatchQueue.main.async {
                        if session == self.txSession { self.txPrepareSeconds = spent }
                        self.firstFrameReady(frame, session: session)
                    }
                }
            }
        }
        // 要不要先回到開頭：影片上一次播完停在結尾；或是指定要從頭來，而影片不是停在開頭
        let rewind = video.hasEnded || (fromStart && (video.isPlaying || video.position > 0.01))
        if settings.sourceKind == .video, video.url != nil, rewind {
            // 先回到開頭，等開頭那一格出來，第一張才不會是原來那個位置的畫面
            DebugTap.log(video.hasEnded ? "影片停在結尾：回到開頭再發射" : "影片回到開頭再發射")
            video.rewind { [weak self] in
                guard let self else { return }
                self.waitForVideoFrame(session: session, since: self.latestFrame.get().version, attempts: 25, then: encodeFirst)
            }
        } else {
            encodeFirst()
        }
    }

    /// 影片的位置剛移過（rewind）：新位置的那一格要一點時間才解得出來。每 20 毫秒看一次，拿到了（或等了半秒）就繼續。
    /// since：位置移過去那時候來源畫面的版本。等的這段時間裡，每 0.1 秒一次的畫面更新（uiTick）可能先把新的那一格取走；
    /// 版本變了就表示已經有了，不必再等。
    private func waitForVideoFrame(session: Int, since version: Int, attempts: Int, then: @escaping () -> Void) {
        guard session == txSession else { return }
        if let buffer = video.copyCurrentFrame() {
            latestFrame.set(buffer, turns: video.quarterTurns)
            then()
        } else if latestFrame.get().buffer != nil, latestFrame.get().version != version {
            then()
        } else if attempts <= 0 {
            then()
        } else {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.02) { [weak self] in
                self?.waitForVideoFrame(session: session, since: version, attempts: attempts - 1, then: then)
            }
        }
    }

    /// 來源是只播一次的影片（沒有勾循環播放，或這一次是定時發射），而且已經播完、停在最後一格。
    private var videoFinished: Bool {
        settings.sourceKind == .video && video.url != nil && (!settings.loopVideo || scheduledRun) && video.hasEnded
    }

    /// 測試用：之後的發射不開音訊裝置，改由模擬的輸出照實際的時間把取樣取走（見 AudioOutput.simulated），
    /// 取走的取樣交給 sink（在別的佇列上呼叫）。stallAfter：模擬的輸出取了這麼多秒之後就不再取（見 AudioOutput.simulatedStallAfter）。
    func debugUseSimulatedOutput(sink: (([Float]) -> Void)?, stallAfter: Double? = nil) {
        engine?.output.simulated = true
        engine?.output.simulatedSink = sink
        engine?.output.simulatedStallAfter = stallAfter
    }

    private func firstFrameReady(_ frame: EncodedFrame?, session: Int) {
        guard session == txSession, txPhase == .starting else { return }
        guard let frame else {
            failTransmit(Modes.find(txModeID) == nil ? L("app 裡沒有這個模式的模型，不能發射") : L("畫面編碼失敗"))
            return
        }
        keyTransmitter(first: frame, session: session)
    }

    private func keyTransmitter(first frame: EncodedFrame?, session: Int) {
        if settings.pttMode == .rigctld {
            // 等待已在查頻的連線關閉。若等候時使用者取消、睡眠或退出，不要再短按一次 PTT。
            pttQueue.async {
                DispatchQueue.main.async {
                    guard self.txSession == session, self.txPhase == .starting else { return }
                    self.pressPTT(first: frame, session: session)
                }
            }
        } else {
            pressPTT(first: frame, session: session)
        }
    }

    private func pressPTT(first frame: EncodedFrame?, session: Int) {
        DebugTap.log("按下 PTT（\(settings.pttMode.rawValue)）")
        // 先按下 PTT，再開始送音訊。driver 先登記起來：之後不論從哪裡取消，
        // 「放開」都會排在這個「按下」的後面（pttQueue 是序列佇列），不會留下按著不放的 PTT。
        let driver = settings.makePTTDriver()
        pttDriver = driver
        pttQueue.async {
            do {
                try driver.key(true)
            } catch {
                // 沒按成功也照樣放開一次。按下的指令可能其實到了電台（見 PTTError.mayBeKeyed），放開也可能失敗：
                // 有一邊說不準，就要提醒使用者去看電台
                var uncertain = (error as? PTTError)?.mayBeKeyed == true
                do { try driver.key(false) } catch { uncertain = true }
                DispatchQueue.main.async {
                    if self.pttDriver === driver { self.pttDriver = nil }   // 上面已經放開了
                    if uncertain { self.warnPTTMayBeKeyed(error.localizedDescription) }
                    guard session == self.txSession, self.txPhase == .starting else { return }
                    self.failTransmit(L("PTT 失敗：%@", error.localizedDescription))
                }
                return
            }
            DebugTap.log("PTT 已按下")
            DispatchQueue.main.async { self.goOnAir(first: frame, session: session) }
        }
    }

    private func goOnAir(first: EncodedFrame?, session: Int) {
        // 等 PTT 的這段時間裡已經取消了：PTT 由取消的那一邊放開，這裡什麼都不用做
        guard session == txSession, txPhase == .starting, let engine else { return }
        engine.stopReceiving()
        clearSyncState()
        clearVoiceState()
        engine.resetSpectrum()
        let device = engine.output.simulated ? nil : AudioDevices.resolve(uid: settings.outputDeviceUID, input: false)
        guard device != nil || engine.output.simulated else {
            failTransmit(L("找不到音訊輸出裝置"))
            return
        }
        let deviceName = device?.name ?? "模擬的輸出"
        do {
            engine.output.gain = settings.outputGain
            engine.output.setVoiceTiming(txVoiceLayout ?? .voiceOnlyV2)
            engine.output.keepRendered = txVoiceLayout != nil || (Voice.available && !scheduledRun)
            try engine.output.start(deviceID: device?.id ?? 0)
            if let device { outputDeviceName = device.name }
        } catch {
            failTransmit(L("無法開啟輸出裝置「%@」：%@", deviceName, error.localizedDescription))
            return
        }
        txLead = Int64(AppModel.pttLeadSeconds * Double(NBTV.sampleRate))
        txTap?.close()
        txTap = DebugTap.Stream(kind: "tx")
        DebugTap.log(String(format: "開始送音訊：輸出「%@」，裝置取樣率 %d Hz，輸出增益 %.4f", deviceName,
                            Int(device.map { AudioDevices.sampleRate($0.id) } ?? Double(NBTV.sampleRate)), engine.output.gain))
        if first != nil { txTap?.write([Float](repeating: 0, count: Int(txLead))) }
        engine.output.enqueue([Float](repeating: 0, count: Int(txLead)))
        txEnd = txLead
        txMonitored = txLead
        txPulledFrames = -1
        txPulledAt = ProcessInfo.processInfo.systemUptime
        txPhase = .transmitting
        if let first, !enqueue(first) { return }
        if let layout = txVoiceLayout {
            startVoicePath(layout, output: engine.output)
            if layout.voiceOnly {
                guard txVoiceActive else { failTransmit(notice); return }
                txVoicePlayed = 0
                txVoiceProgressAt = txPulledAt
            }
        }
        // 圖片序列只剩這一張：不再準備下一張，送完它就收尾
        if txLastImageQueued { stopAfterQueuedFrames() }
        // 來源是影片檔：開始送音訊的同時讓影片開始播放（已經在播的不動）。
        // 不循環的影片播完之後，再送出它的最後一格就自動停止（見 prepareNextFrame）。
        if first != nil, settings.sourceKind == .video, video.url != nil, !video.isPlaying {
            video.play()
            videoPlaying = true
            DebugTap.log("影片開始播放")
            AppModel.trace?("影片開始播放")
        }
        let timer = Timer(timeInterval: 0.05, repeats: true) { [weak self] _ in self?.txTick() }
        RunLoop.main.add(timer, forMode: .common)
        txTimer = timer
        refreshReporter()
        txTick()
        publishTransmitDisplay()   // 第一張的預覽馬上顯示，不等下一次 uiTick
        AppModel.trace?("開始送出音訊")
    }

    /// 把編好的一幀排進輸出佇列，接在目前排到的位置後面。
    @discardableResult
    private func enqueue(_ frame: EncodedFrame) -> Bool {
        guard let engine else { return false }
        guard engine.output.enqueue(frame.samples) else {
            // 不應該發生：佇列的長度是照最長的模式配置的
            failTransmit(L("輸出佇列放不下這一張，已停止發射"))
            return false
        }
        let start = txEnd
        txEnd += Int64(frame.samples.count)
        txTap?.write(frame.samples)
        if DebugTap.isEnabled {
            let peak = frame.samples.reduce(Float(0)) { max($0, abs($1)) }
            let bad = frame.samples.contains { !$0.isFinite }
            let rate = Double(NBTV.sampleRate)
            DebugTap.log(String(format: "第 %d 張排入：模式 %d、%d 個取樣、峰值 %.3f%@，佇列裡 %.2f 秒，已播 %.2f 秒，佇列空掉 %d 次",
                                txNextNumber, frame.modeID, frame.samples.count, peak, bad ? "（含 NaN 或無限大！）" : "",
                                Double(engine.output.queuedSamples) / rate, Double(engine.output.playedSamples) / rate, engine.output.underruns))
        }
        onAir.append(OnAirFrame(tag: frame.contactTag, start: start, end: txEnd, samples: frame.samples, preview: NBTV.image(fromRGB: frame.preview),
                                number: txNextNumber, image: txPendingImage))
        if !frame.values.isEmpty { scheduleTransmitPreview(values: frame.values, modeID: frame.modeID, number: txNextNumber) }
        txPendingImage = nil
        txNextNumber += 1
        txPreparing = false
        return true
    }

    /// 預覽另外解的那一張（ModeInfo.previewApart）：排進去解。
    private func scheduleTransmitPreview(values: [Float], modeID: Int, number: Int) {
        txPreviewWaiting = (values, modeID, txModelGeneration, number, txSession)
        if !txPreviewBusy { decodeNextTransmitPreview() }
    }

    /// 解等著的那一張，解好了補到它在 onAir 裡的那一筆上。它已經在播的話畫面上馬上換；還沒輪到它，輪到時 txTick 會帶著。
    private func decodeNextTransmitPreview() {
        guard let job = txPreviewWaiting else { return }
        txPreviewWaiting = nil
        guard job.session == txSession else { return }   // 那一次發射已經結束
        txPreviewBusy = true
        txPreviewActiveNumber = job.number
        txPreviewQueue.async { [weak self] in
            let began = Date()
            let image = LearnedModel.preview(values: job.values, modeID: job.modeID, generation: job.generation).flatMap { NBTV.image(fromRGB: $0) }
            let spent = Date().timeIntervalSince(began)
            DispatchQueue.main.async {
                guard let self else { return }
                self.txPreviewBusy = false
                if job.session == self.txSession, self.txPreviewActiveNumber == job.number, let image {
                    if let index = self.onAir.firstIndex(where: { $0.number == job.number }) { self.onAir[index].preview = image }
                    if job.number <= self.txFrameNumber { self.txPreview = image }
                    AppModel.trace?(String(format: "第 %d 張的預覽另外解好了（%.0f 毫秒）%@", job.number, spent * 1000,
                                           job.number <= self.txFrameNumber ? "，它已經在播" : "，它還沒開始播"))
                }
                self.decodeNextTransmitPreview()
            }
        }
    }

    private func txTick() {
        guard let engine, txPhase == .transmitting || txPhase == .stopping else { return }
        if txVoiceActive, !txVoiceFinished, txVoiceSource == .video {
            let session = txSession
            voicePath.updateMovie(settings.sourceKind == .video ? video : nil) { [weak self] error in
                guard let self, self.txSession == session, !self.txVoiceFinished else { return }
                self.notice = L("無法讀取影片音軌：%@", error.localizedDescription)
                self.voiceTxOn = false
            }
        }
        // 輸出裝置還有沒有來取取樣（佇列空了它也照樣來取，取到的是靜音）。USB 音效卡中途斷線、系統的音訊服務卡住時
        // 它就不來了：已經播到哪裡不會再前進，下面每一步（排下一張、收尾、定時發射的上限）都等不到。
        let pulled = engine.output.renderedFrames, now = ProcessInfo.processInfo.systemUptime
        if pulled != txPulledFrames {
            txPulledFrames = pulled
            txPulledAt = now
        } else if now - txPulledAt > AppModel.outputStallSeconds {
            failTransmit(L("音訊輸出裝置沒有回應（可能被拔掉了），已停止發射並放開 PTT"))
            return
        }
        if pictureTransmission == .voiceOnly || pictureTransmission == .switchingVoice {
            let samples = engine.output.takeRendered()
            if !samples.isEmpty {
                txTap?.write(samples)
                engine.monitor(samples)
            }
            if voicePath.waveformVersion != txWaveformVersion {
                let snap = voicePath.waveformSnapshot()
                txWaveformVersion = snap.version
                txWaveform = snap.bins
            }
            let rate = Double(NBTV.sampleRate)
            txElapsed = txHasPictureSession ? max(0, Double(pulled - txLead) / rate) : Double(pulled) / rate
            txDisplay?.elapsed = txElapsed
            if txPhase == .stopping {
                if txVoiceActive, !txVoiceFinished {
                    txVoiceFinished = true
                    voicePath.finish()
                }
                if engine.output.voiceQueuedSamples > 0 || engine.output.playedSamples < txEnd { txDrySince = -1 }
                else if txDrySince < 0 { txDrySince = now }
                else if now - txDrySince >= 0.1 { finishTransmit() }
                return
            }
            if pictureTransmission == .switchingVoice {
                if engine.output.voicePlayedSamples >= voiceSwitchEnd {
                    if hotSwitchTarget == .picture {
                        if hotSwitchTransmitterReady { finishEnterPicture(output: engine.output) }
                    } else if case .voice(let layout)? = hotSwitchTarget {
                        txVoiceLayout = layout
                        hotSwitchTarget = nil
                        pictureTransmission = .voiceOnly
                        publishTransmitDisplay()
                        refreshReporter()
                    }
                } else if txVoiceActive && !txVoiceFinished && (hotSwitchTarget != .picture || txPictureVoiceLayout != nil) {
                    checkVoiceProgress(engine.output, now: now)
                }
                return
            }
            if txVoiceActive, !txVoiceFinished { checkVoiceProgress(engine.output, now: now) }
            return
        }
        let position = engine.output.playedSamples
        // 排進去的都播完了，後面沒有東西接上（下一張還沒準備好）：從什麼時候開始的（見 deadAirSeconds、stopGraceSeconds）
        if position >= txEnd {
            if txDrySince < 0 { txDrySince = now }
        } else {
            txDrySince = -1
        }
        if DebugTap.isEnabled, Date().timeIntervalSince(txTapLogged) >= 1 {
            txTapLogged = Date()
            let rate = Double(NBTV.sampleRate)
            DebugTap.log(String(format: "發射中：已播 %.2f 秒、已排到 %.2f 秒、佇列裡 %.2f 秒、裝置取了 %lld 格（其中靜音 %lld 格）、佇列空掉 %d 次、%@%@",
                                Double(position) / rate, Double(txEnd) / rate, Double(engine.output.queuedSamples) / rate,
                                engine.output.renderedFrames, engine.output.silentFrames, engine.output.underruns,
                                txPhase == .transmitting ? "發射中" : "停止中", txPreparing ? "、正在準備下一張" : ""))
        }

        // 定時發射：超過上限還沒結束（影片卡住、中途被換成別的來源）就自己停下來，和按下停止一樣收尾
        if scheduledRun, txPhase == .transmitting, let limit = scheduleLimit, Double(position - txLead) / Double(NBTV.sampleRate) > limit {
            scheduleLimit = nil
            scheduleCutShort = true
            notice = L("定時發射 %@ 超過影片的長度還沒結束，已自動停止", scheduleLabel)
            AppModel.trace?("定時發射超過上限：自動停止")
            stopTransmit()
        }

        // 把已經送出去的部分交給頻譜分析
        if engine.output.keepRendered {
            // 和語音一起送或支援熱切換：顯示的是實際交給裝置的（畫面加語音），由輸出那邊留的那一份來
            txMonitored = position
            let chunk = engine.output.takeRendered()
            if !chunk.isEmpty { engine.monitor(chunk) }
        } else if position > txMonitored {
            var chunk: [Float] = []
            chunk.reserveCapacity(Int(position - txMonitored))
            for frame in onAir where frame.end > txMonitored && frame.start < position {
                let from = Int(max(txMonitored, frame.start) - frame.start)
                let to = Int(min(position, frame.end) - frame.start)
                if to > from { chunk.append(contentsOf: frame.samples[from..<to]) }
            }
            txMonitored = position
            if !chunk.isEmpty { engine.monitor(chunk) }
        }

        // 目前正在播的那一張（還在開頭的靜音時是第一張）。這裡只記下來，畫面上的數字由 uiTick 更新。
        if let current = onAir.last(where: { $0.start <= position }) ?? onAir.first {
            let rate = Double(NBTV.sampleRate)
            // 分頻或熱切換時影像可以暫停，但語音與發射時鐘仍繼續前進。
            let clock = (txVoiceLayout?.hfSplit == true || txHasHotSwitched) ? pulled : position
            txDisplay = TransmitDisplay(tag: current.tag, number: current.number, preview: current.preview,
                                        progress: Double(max(0, min(position, current.end) - current.start)) / rate,
                                        sent: position >= current.end ? current.number : current.number - 1,
                                        elapsed: max(0, Double(clock - txLead) / rate))
        } else if txHasHotSwitched {
            txElapsed = max(0, Double(pulled - txLead) / Double(NBTV.sampleRate))
        }
        while onAir.count > 1, let first = onAir.first, first.end <= position { onAir.removeFirst() }

        if txPhase == .transmitting && pictureTransmission == .sending {
            // 來源一直不給下一張，電台空著發射太久了：不等了，停止並放開 PTT。
            // 和語音一起送、語音還在送的時候不算（電台送的是語音，不是空的）。
            if txDrySince >= 0, now - txDrySince > AppModel.deadAirSeconds, !(txVoiceActive && !txVoiceFinished) {
                failTransmit(L("來源一直沒有給下一張畫面，已停止發射並放開 PTT"))
                return
            }
            if let style = txImageStyle, style.scale != settings.scaleMode || style.canvas != canvasVersion {
                invalidateImageLookahead(selectionChanged: false)
            }
            if txLastImageQueued && !settings.loopImages {
                // 前一張還在播時，使用者仍可按停止並把已排好的最後一張退回。
                if let last = onAir.last, position >= last.start { stopAfterQueuedFrames() }
            } else if !txPreparing {
                // 檔案已知順序，目前這張開始播就能把下一張排好。只預排一張，按停止時才退得回去。
                // 影片和鏡頭要取新畫面，仍然在目前這張接近結尾時才取。
                let ready = onAir.isEmpty || (settings.sourceKind == .images
                    ? onAir.count == 1 && position >= onAir[0].start
                    : Double(txEnd - position) / Double(NBTV.sampleRate) < prepareLead)
                if ready { prepareNextFrame() }
            }
        } else if txPreparing {
            // 按了停止或暫停，還在準備的那一張不會送。目前這張播完之後它還是沒有回來：不等了，直接收尾
            // （它之後才回來的話，看到已經不在發射就自己放棄，見 prepareNextFrame）
            if txDrySince >= 0, now - txDrySince > AppModel.stopGraceSeconds {
                DebugTap.log("停止時下一張一直沒有準備好：不等了，直接收尾")
                AppModel.trace?("停止時下一張一直沒有準備好：不等了，直接收尾")
                txPreparing = false
            }
        } else {
            if txTailState == 0 {
                queueTail()
            } else if txTailState == 2, txPhase == .transmitting {
                // 影像排空完畢，切換至目標純語音模式或套用新的影像疊加語音設定
                if position >= txEnd, pictureTransmission == .draining {
                    if hotSwitchTarget == .picture {
                        reconfigurePictureOverlay(output: engine.output)
                    } else {
                        enterVoiceTarget(hotSwitchTarget ?? .voiceV2, output: engine.output)
                    }
                }
            } else if txTailState == 2 {
                // 一般停止已預留語音收尾的空白。暫停中按停止則沒有預留，要等影像送完再結束語音。
                // 若語音路徑處於靜音（OFF）待機，直接收尾不阻塞放開 PTT。
                let endSec = txVoiceLayout?.endSeconds ?? VoiceLayout.standard.endSeconds
                let readyToFinishVoice = !voiceTxOn || (picturePausePending ? position >= txEnd : Double(txEnd - position) / Double(NBTV.sampleRate) < endSec)
                if txVoiceActive, !txVoiceFinished, readyToFinishVoice {
                    txVoiceFinished = true
                    voicePath.finish()
                    let gap = txVoiceLayout?.gapSamples ?? VoiceLayout.voiceOnlyV2.gapSamples
                    let voiceLeft = engine.output.voiceQueuedSamples + max(gap, NBTV.sampleRate / 50)
                    let left = Int(txEnd - engine.output.playedSamples)
                    if voiceLeft > left {
                        let extra = [Float](repeating: 0, count: voiceLeft - left)
                        txTap?.write(extra)
                        engine.output.enqueue(extra)
                        txEnd += Int64(extra.count)
                        DebugTap.log(String(format: "語音收尾晚了：多補 %.0f 毫秒的靜音，等「結束」的標記送完", Double(extra.count) / Double(NBTV.sampleRate) * 1000))
                    }
                }
                if engine.output.playedSamples >= txEnd && (!txVoiceActive || (txVoiceFinished && engine.output.voiceQueuedSamples == 0)) {
                    finishTransmit()
                }
            }
        }
    }

    private func checkVoiceProgress(_ output: AudioOutput, now: Double) {
        let played = output.voicePlayedSamples
        if played != txVoicePlayed {
            txVoicePlayed = played
            txVoiceProgressAt = now
        } else if now - txVoiceProgressAt > AppModel.deadAirSeconds {
            failTransmit(L("語音來源中斷，已停止發射並放開 PTT"))
        }
    }

    private func prepareNextFrame() {
        txPreparing = true
        let image = settings.sourceKind == .images, revision = imageSelectionRevision
        txImageStyle = image ? (settings.scaleMode, canvasVersion) : nil
        let session = txSession, generation = pictureGeneration
        let started = Date()
        captureSourceFrame { [weak self] capture in
            guard let self, session == self.txSession, generation == self.pictureGeneration else { return }
            guard self.txPhase == .transmitting, self.pictureTransmission == .sending, !image || self.txImageStyle != nil else {
                DebugTap.log("準備下一張：已經不在發射")
                self.txPreparing = false
                return
            }
            // 圖片序列已經沒有圖片可以送（剩下的都讀不到，底列有說明）：不重送上一張，目前這張送完就收尾
            if capture.rgb == nil, capture.last {
                self.txPreparing = false
                if !image || revision == self.imageSelectionRevision { self.stopAfterQueuedFrames() }
                return
            }
            // 來源一時沒有畫面（剛切換來源或剛從純語音切進鏡頭）：重送上一格，或短暫等待鏡頭啟動
            guard let rgb = capture.rgb ?? self.txLastRGB.flatMap({ FrameScaler.resize($0, to: self.txPictureSize) }) else {
                if self.settings.sourceKind == .camera, self.txCameraWarmupAttempts < 40 {
                    self.txCameraWarmupAttempts += 1
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) { [weak self] in
                        guard let self, session == self.txSession, generation == self.pictureGeneration,
                              self.txPhase == .transmitting, self.pictureTransmission == .sending else { return }
                        self.txPreparing = false
                    }
                    return
                }
                DebugTap.log("準備下一張：沒有畫面可用")
                self.txPreparing = false
                return
            }
            if capture.rgb == nil { DebugTap.log("準備下一張：來源沒有新的畫面，重送上一格") }
            if DebugTap.isEnabled {
                let mean = rgb.reduce(0) { $0 + Int($1) } / max(rgb.count, 1)
                DebugTap.log("準備下一張：來源 \(self.settings.sourceKind.rawValue)，畫面 \(rgb.count) 位元組、平均亮度 \(mean)"
                    + (capture.image.map { "，圖片「\($0.lastPathComponent)」" } ?? ""))
            }
            // 來源到這一格為止（影片播完了，這是它的最後一格；不循環的圖片序列送到最後一張）：這一張排進去之後就收尾
            let sameSelection = !image || revision == self.imageSelectionRevision
            let lastPicture = sameSelection && self.accept(capture)
            if !sameSelection { self.txPendingImage = capture.image }  // 換圖已經太晚：這張照送，後續從使用者指定的位置接著送
            self.txLastRGB = rgb
            let picture = self.applyCanvas(to: rgb)   // 發射中改了畫布的字，下一張就照新的印
            let apart = Modes.find(self.txModeID)?.previewApart ?? false
            let tag = self.txContactTag
            self.txQueue.async {
                let began = Date()
                let frame = self.transmitter.encode(rgb: picture, previewApart: apart, tag: tag)
                let spent = Date().timeIntervalSince(began)
                DispatchQueue.main.async {
                    guard session == self.txSession, generation == self.pictureGeneration else { return }
                    // 下一次要提早多久：以這次從取畫面到編好的時間為準；比上次快的話慢慢降回來
                    self.txPrepareSeconds = max(Date().timeIntervalSince(started), self.txPrepareSeconds * 0.8)
                    if let frame, self.txPhase == .transmitting, self.pictureTransmission == .sending, !image || self.txImageStyle != nil {
                        guard self.enqueue(frame) else { return }
                        DebugTap.log(String(format: "準備這一張花了 %.0f 毫秒，下一張提早 %.2f 秒開始準備", self.txPrepareSeconds * 1000, self.prepareLead))
                        AppModel.trace?(String(format: "第 %d 張編好排入（編碼 %.0f 毫秒，前一張還剩 %.2f 秒）", self.txNextNumber - 1, spent * 1000,
                                               Double(self.txEnd - Int64(frame.samples.count) - (self.engine?.output.playedSamples ?? 0)) / Double(NBTV.sampleRate)))
                        self.txLastImageQueued = revision == self.imageSelectionRevision && capture.image != nil && capture.image == self.imageFiles.last
                        if !image && lastPicture { self.stopAfterQueuedFrames() }
                    } else {
                        // 編好之後才發現已經按了停止：這張不送，發射機也回到編它之前的狀態（見 queueTail）
                        if frame == nil { DebugTap.log(String(format: "編碼失敗（花了 %.0f 毫秒）：這一張沒有東西可以送", spent * 1000)) }
                        if frame != nil {
                            self.txQueue.async { self.transmitter.discardLast() }
                            AppModel.trace?("停止時下一張剛編好：不送")
                        }
                        // 圖片序列：這一張沒有送出去，退回去（按停止的那一刻已經退過的話，這裡沒有東西可退）
                        self.putBackImage(self.txPendingImage)
                        self.txPendingImage = nil
                        self.txPreparing = false
                    }
                }
            }
        }
    }

    /// 手動改圖或樣式時，留足重新編碼的時間才撤回下一張；快到邊界時讓已準備的音訊接著播。
    private func invalidateImageLookahead(selectionChanged: Bool) {
        if selectionChanged {
            imageSelectionRevision += 1
            txLastImageQueued = false
        }
        guard txPhase == .transmitting, txImageStyle != nil, let engine, let first = onAir.first,
              Double(first.end - engine.output.playedSamples) / Double(NBTV.sampleRate) > prepareLead else { return }
        if txPreparing {
            putBackImage(txPendingImage)
            txPendingImage = nil
        } else {
            guard onAir.count == 2, let dropped = dropQueuedFrame() else { return }
            putBackImage(dropped.image)
        }
        txImageStyle = nil
        txLastImageQueued = false
    }

    /// 停止發射：送完目前這張後放開 PTT、回到接收。
    func stopTransmit() {
        DebugTap.log("按下停止")
        switch txPhase {
        case .transmitting:
            txPhase = .stopping
            txStoppingAt = ProcessInfo.processInfo.systemUptime
            if pictureTransmission == .voiceOnly || pictureTransmission == .switchingVoice {
                if txVoiceActive, !txVoiceFinished {
                    txVoiceFinished = true
                    voicePath.finish()
                }
                txDrySince = -1
                return
            }
            // 暫停時已撤回預排影像，且可能已取出濾波器尾端，讓 txTick 接手剩下的收尾。
            if pictureTransmission != .sending { return }
            pauseVideoWithTransmit()   // 之後不會再取新的畫面，影片不必等這一張送完才停
            let dropped = dropQueuedFrame()
            // 圖片序列：取走了卻不會送出去的退回去，下一次發射從它開始——已經排進佇列又被拿掉的那一張；
            // 沒有的話是正在編碼的那一張（兩張都有時，被拿掉的那一張在前面）
            putBackImage(dropped?.image ?? txPendingImage)
            txPendingImage = nil
            if !txPreparing { queueTail() }
        case .starting:
            // 還沒開始送：直接取消
            failTransmit(nil)
        default:
            break
        }
    }

    /// 來源的影片播完了（或圖片序列送到最後一張了），最後那一張也已經排進輸出佇列：和按下停止一樣收尾
    /// （送完、補尾巴、放開 PTT、回到接收），差別是不拿掉已經排進去的那一張——對方要看得到結尾。
    private func stopAfterQueuedFrames() {
        guard txPhase == .transmitting else { return }
        let what = settings.sourceKind == .images ? "圖片序列送完" : "影片播完"
        DebugTap.log("\(what)：最後一格已經排入，送完就停止發射")
        AppModel.trace?("\(what)：送完最後一張就停止發射")
        txPhase = .stopping
        txStoppingAt = ProcessInfo.processInfo.systemUptime
        if !txPreparing { queueTail() }
    }

    /// 發射停下來了（按了停止，或送到一半出錯）：來源的影片跟著暫停。沒有在送的這段時間影片不會自己往前走，
    /// 下一次發射從停下的地方接著播（見 goOnAir）。還沒開始送就取消的不算，影片維持原來的樣子。
    private func pauseVideoWithTransmit() {
        guard settings.sourceKind == .video, video.url != nil else { return }
        let wasPlaying = video.isPlaying
        // 看起來沒在播也照樣交代一次：循環播放的影片剛好播到結尾的那一瞬間，要這樣它才不會自己又從頭播（見 VideoFileSource）
        video.pause()
        videoPlaying = false
        guard wasPlaying else { return }
        if !scrubbing { videoPosition = video.position }
        let reason = picturePausePending ? "暫停影像" : "發射停止"
        DebugTap.log(String(format: "%@：影片暫停在 %.1f 秒", reason, video.position))
        AppModel.trace?("\(reason)：影片跟著暫停")
    }

    /// 「送完目前這張」就停：下一張如果已經排進輸出佇列、但還沒開始播，把它拿掉。回傳拿掉的那一張；沒有拿掉任何東西時是 nil。
    @discardableResult
    private func dropQueuedFrame() -> OnAirFrame? {
        guard let engine, let next = onAir.last, engine.output.discardQueued(from: next.start) else { return nil }
        onAir.removeLast()
        if txPreviewWaiting?.number == next.number { txPreviewWaiting = nil }
        if txPreviewActiveNumber == next.number { txPreviewActiveNumber = nil }
        txEnd = next.start
        txNextNumber = next.number
        txQueue.async { self.transmitter.discardLast() }   // 發射機也回到編它之前的狀態（見 queueTail）
        AppModel.trace?("停止時下一張已經排進佇列但還沒開始播：拿掉")
        return next
    }

    /// 最後補上重取樣濾波器的尾巴與一小段靜音，確定整張都送出去了才放開 PTT。
    ///
    /// 核心的發射機在 48 kHz 時有一個串流式的重取樣濾波器：每一張輸出的最後約 0.5 毫秒留在濾波器裡，
    /// 接在下一張的開頭送出，最後一張的則由 nbtv_tx_finish 取出。如果有一張已經編好卻決定不送，
    /// 要先用 nbtv_tx_discard_last 取消它（見 dropQueuedFrame 與 prepareNextFrame），
    /// 這裡取到的才是最後送出那一張的尾巴；一張都沒送的話，取到的是空的。
    private func queueTail() {
        guard txTailState == 0 else { return }
        txTailState = 1
        let session = txSession
        txQueue.async {
            let tail = self.transmitter.finish()   // 同時把發射機清回初始狀態
            DispatchQueue.main.async {
                guard session == self.txSession, self.txPhase == .stopping || self.picturePausePending, let engine = self.engine else { return }
                // 尾巴要緊接在最後一張後面才有意義；佇列已經空了（來不及）就只補靜音
                let late = engine.output.playedSamples >= self.txEnd
                // 截短 HQ 圖片時濾波器留下的是已丟棄的最後一組，不能再送。
                var block = late || self.txShortenedPicture ? [] : tail
                if self.txPhase == .stopping && !self.picturePausePending {
                    let quiet = self.txVoiceLayout.map { Int($0.endSeconds * Double(NBTV.sampleRate)) } ?? NBTV.sampleRate / 10
                    block += [Float](repeating: 0, count: quiet)
                }
                if !block.isEmpty {
                    self.txTap?.write(block)
                    guard engine.output.enqueue(block) else {
                        self.failTransmit(L("輸出佇列放不下這一張，已停止發射"))
                        return
                    }
                    self.txEnd += Int64(block.count)
                }
                self.txTailState = 2
            }
        }
    }

    private func finishTransmit() {
        publishTransmitDisplay()
        AppModel.trace?("發射結束：共送出 \(txFramesSent) 張，輸出佇列中途空掉 \(max(0, (engine?.output.underruns ?? 0) - 1)) 次")
        endTransmit(failure: nil)
    }

    private func failTransmit(_ message: String?) {
        if let message { notice = message }
        DebugTap.log(message.map { "發射中止：\($0)" } ?? "發射取消")
        AppModel.trace?(message.map { "發射中止：\($0)" } ?? "發射取消")
        endTransmit(failure: message ?? L("還沒開始送就取消了"))
    }

    /// 停止輸出、放開 PTT、回到接收。failure：不是正常送完的話，原因是什麼（定時發射記錄結果用）。
    private func endTransmit(failure: String?) {
        if let engine {
            DebugTap.log(String(format: "發射結束：已播 %.2f 秒、已排到 %.2f 秒、送出 %d 張、裝置取了 %lld 格（其中靜音 %lld 格）、佇列空掉 %d 次",
                                Double(engine.output.playedSamples) / Double(NBTV.sampleRate), Double(txEnd) / Double(NBTV.sampleRate),
                                txFramesSent, engine.output.renderedFrames, engine.output.silentFrames, engine.output.underruns))
            if txVoiceLayout != nil { DebugTap.log("和語音一起送：語音中途停下來又接回去 \(engine.output.voiceGaps) 次") }
        }
        // 送到一半出錯才會在「發射中」直接走到這裡（按停止的話，當下就暫停過了；之後使用者自己又按播放的不再管）
        if txPhase == .transmitting, txVoiceLayout?.voiceOnly != true { pauseVideoWithTransmit() }
        // 圖片序列：沒有完整送出去的第一張退回去，下一次發射從它開始——送到一半被切掉的（立刻停止、輸出裝置出問題）、
        // 排進去了還沒輪到的，或還沒開始送就取消的那一張。正常送完的話每一張都播完了，沒有東西要退。
        let played = engine?.output.playedSamples ?? 0
        putBackImage(onAir.first { $0.end > played && $0.image != nil }?.image ?? txPendingImage)
        txPendingImage = nil
        txTap?.close()
        txTap = nil
        txSession += 1
        txTimer?.invalidate()
        txTimer = nil
        txPreparing = false
        txDrySince = -1
        txLastRGB = nil
        txDisplay = nil
        txWaveform = []
        txWaveformVersion = 0
        queuedMonitorRows.removeAll()
        voicePath.stop()
        engine?.output.stop()
        releasePTT()
        txVoiceLayout = nil
        txVoiceActive = false
        txHasPictureSession = false
        txPictureVoiceLayout = nil
        txHasHotSwitched = false
        hotSwitchTarget = nil
        hotSwitchTransmitterReady = true
        usesStandardPauseVoice = false
        voiceSwitchEnd = 0
        pictureTransmission = .sending
        txShortenedPicture = false
        resumeVideoAfterPause = false
        if voiceTxOn { voiceTxOn = false }
        voiceTxLevelDb = nil
        txContactTag = nil
        txPhase = .idle
        txModeID = settings.txModeID
        onAir.removeAll()
        txPreview = nil
        txPreviewWaiting = nil
        // 接收在開始送音訊時停掉了（還沒走到那一步就取消的話，接收一直沒停）
        if engine?.isReceiving == false { startReceiving() }
        if scheduledRun { finishScheduledRun(failure: failure) }
        refreshReporter()
    }

    private func releasePTT() {
        guard let driver = pttDriver else { return }
        pttDriver = nil
        pendingPTTReleases += 1
        pttQueue.async {
            defer { DispatchQueue.main.async { self.pendingPTTReleases -= 1 } }
            do {
                try driver.key(false)
                DebugTap.log("PTT 已放開")
            } catch {
                DebugTap.log("放開 PTT 失敗：\(error.localizedDescription)")
                DispatchQueue.main.async {
                    self.notice = L("放開 PTT 失敗：%@", error.localizedDescription)
                    self.warnPTTMayBeKeyed(error.localizedDescription)
                }
            }
        }
    }

    // MARK: - 定時發射
    //
    // 開著的時候，每到時鐘上對齊整點的時刻（每 15 分鐘就是每小時的 00、15、30、45 分整），自動把影片檔從頭發射一次：
    // 來源不是影片檔的話先換過去 → 影片回到開頭 → 走和按下發射一樣的流程 → 影片播完自動停止（不管有沒有勾循環播放）
    // → 換回原來的來源。到了時間卻不能發射（正在發射、沒有影片、沒有呼號、正在收別人的畫面）就跳過那一次，
    // 原因寫在底列與面板裡。
    //
    // 時刻由每 0.1 秒一次的 uiTick 對照時鐘，不另外設計時器：電腦睡過頭、時鐘被調整的時候，比一下現在的時間
    // 就知道那一次該不該發，醒來之後不會補發。

    func setScheduleArmed(_ on: Bool) {
        guard on != scheduleArmed, !on || (!setupWizardOpen && !catBusy) else { return }
        scheduleArmed = on
        scheduleCountdown = nil
        scheduleNextFire = on ? TransmitSchedule.nextFire(after: clock(), intervalMinutes: settings.scheduleIntervalMinutes) : nil
        let text = scheduleNextFire.map { "打開定時發射：每 \(settings.scheduleIntervalMinutes) 分鐘，下一次 \(TransmitSchedule.clockText($0))" } ?? "關掉定時發射"
        DebugTap.log(text)
        AppModel.trace?(text)
        // 開著的時候不讓電腦因為閒置而睡眠（螢幕照常可以關）：睡著了，到時間就不會發射
        if on, live, scheduleActivity == nil {
            scheduleActivity = ProcessInfo.processInfo.beginActivity(options: .idleSystemSleepDisabled, reason: "定時發射開著，到了時間要自動發射")
        } else if !on, let activity = scheduleActivity {
            ProcessInfo.processInfo.endActivity(activity)
            scheduleActivity = nil
        }
    }

    private func rescheduleNext(interval: Int) {
        guard scheduleArmed else { return }
        scheduleCountdown = nil
        scheduleNextFire = TransmitSchedule.nextFire(after: clock(), intervalMinutes: interval)
    }

    /// 每 0.1 秒一次（uiTick）：到時間了嗎？
    private func scheduleTick() {
        guard scheduleArmed, let due = scheduleNextFire else { return }
        let now = clock()
        let remaining = due.timeIntervalSince(now)
        let interval = settings.scheduleIntervalMinutes
        if remaining > Double(interval * 60) + 1 {
            rescheduleNext(interval: interval)   // 時鐘被往回調了：從現在的時間重新算
            return
        }
        if remaining > 0 {
            let seconds = remaining <= 60 ? Int(remaining.rounded(.up)) : nil
            if seconds != scheduleCountdown { scheduleCountdown = seconds }
            return
        }
        scheduleCountdown = nil
        scheduleNextFire = TransmitSchedule.nextFire(after: now, intervalMinutes: interval)
        let label = TransmitSchedule.clockText(due)
        if -remaining > AppModel.scheduleLateLimit {
            skipSchedule(label, L("錯過了時間（電腦剛從睡眠醒來，或時鐘被調整過）"))
        } else {
            fireSchedule(label)
        }
    }

    /// 到時間了：把影片檔從頭發射一次。不能發射就跳過這一次。
    private func fireSchedule(_ label: String) {
        if pttTesting { return skipSchedule(label, L("正在測試 CAT PTT…")) }
        guard txPhase == .idle else { return skipSchedule(label, L("正在發射")) }
        if let problem = scheduleProblem { return skipSchedule(label, problem) }
        if settings.scheduleSkipWhenBusy, receivingSomeone { return skipSchedule(label, L("正在收別人的畫面")) }
        guard let mode = Modes.find(settings.txModeID) else { return skipSchedule(label, L("app 裡沒有這個發射模式的模型")) }

        DebugTap.log("定時發射 \(label)：開始")
        AppModel.trace?("定時發射 \(label)：開始")
        scheduledRun = true
        scheduleLabel = label
        scheduleCutShort = false
        scheduleRestoreSource = nil
        if settings.sourceKind != .video {
            // 來源是鏡頭：這一次改用影片檔，結束後換回去（finishScheduledRun）
            scheduleRestoreSource = settings.sourceKind
            settings.sourceKind = .video
            sourceMessage = nil
            clearSourceFrame()
            camera.stop()
            // 影片目前位置的那一格。先前取過的話不會再給一次，那就是最近取到的那一格（見 VideoFileSource.lastFrame）
            if let buffer = video.copyCurrentFrame() ?? video.lastFrame { latestFrame.set(buffer, turns: video.quarterTurns) }
        }
        video.loop = false   // 不管有沒有勾循環播放，定時發射只播一次；結束時改回來
        // 定時發射只送畫面，不套用疊加語音的時間倍率。
        scheduleLimit = video.duration + 2 * mode.pictureSeconds(groups: settings.hqGroups) + AppModel.scheduleMarginSeconds
        startTransmit(fromStart: true)
        // 不應該發生（能不能發射上面都檢查過了）：真的沒有開始的話，把狀態收乾淨
        if txPhase == .idle { finishScheduledRun(failure: notice ?? L("沒有開始"), sent: 0) }
    }

    var radioBusyForUpdate: Bool { txPhase != .idle || scheduledRun || pttTesting || catBusy || pttWarning != nil || receivingSomeone || voiceRxSynced }
    // 接收音訊裝置平時也會一直開著；有收到訊號時才延後。排程只在記憶體中，保留到使用者關閉。
    var busyForUpdate: Bool { radioBusyForUpdate || scheduleArmed || exportingVideo || decodingRecording }

    /// 頻率上有人正在送這個 app 的訊號：接收機現在同步著，或 3 秒內還同步著
    /// （連續送的時候，兩張之間同步會斷一下；只看這一瞬間的話，剛好落在空檔就會蓋到對方）。
    private var receivingSomeone: Bool {
        if decodingRecording { return false }   // 同步著的是錄音檔裡的訊號，不是頻率上有人
        let since = clock().timeIntervalSince(lastSignalTime)
        return synced || (since >= 0 && since < 3)
    }

    private func skipSchedule(_ label: String, _ reason: String) {
        scheduleLastEvent = L("%@ 沒有發射：%@", label, reason)
        notice = L("定時發射 %@ 沒有發射：%@", label, reason)
        DebugTap.log("定時發射 \(label) 沒有發射：\(reason)")
        AppModel.trace?("定時發射 \(label) 沒有發射：\(reason)")
    }

    /// 定時發射的那一次結束了（送完、被停止，或沒送成）：記下結果，把借用的東西還回去。
    private func finishScheduledRun(failure: String?, sent: Int? = nil) {
        scheduledRun = false
        scheduleLimit = nil
        video.loop = settings.loopVideo
        let sent = sent ?? txFramesSent
        if let failure {
            scheduleLastEvent = sent > 0 ? L("%@ 送出 %d 張後中止：%@", scheduleLabel, sent, failure) : L("%@ 沒有發射：%@", scheduleLabel, failure)
        } else {
            scheduleLastEvent = scheduleCutShort ? L("%@ 送出 %d 張（超過影片的長度，自動停止）", scheduleLabel, sent) : L("%@ 送出 %d 張", scheduleLabel, sent)
        }
        DebugTap.log("定時發射 " + (scheduleLastEvent ?? ""))
        AppModel.trace?("定時發射 " + (scheduleLastEvent ?? ""))
        if let previous = scheduleRestoreSource {
            scheduleRestoreSource = nil
            settings.sourceKind = previous
            restartSource()
        }
    }

    /// 定時發射到了時間也發射不了的原因；沒有問題時是 nil。
    var scheduleProblem: String? {
        if settings.callsign.isEmpty { return L("還沒設定呼號") }
        if videoName == nil { return L("還沒選擇影片檔") }
        return nil
    }

    /// 頂列「定時發射」鈕上的字。
    var scheduleSummary: String {
        if scheduledRun { return L("定時發射中") }
        guard scheduleArmed, let next = scheduleNextFire else { return L("定時發射") }
        if let problem = scheduleProblem { return L("定時發射：%@", problem) }
        if let seconds = scheduleCountdown { return L("%d 秒後發射", seconds) }
        return L("定時 %@", TransmitSchedule.clockText(next))
    }

    // MARK: - 顯示用的文字

    var txMode: ModeInfo? { Modes.find(txModeID) }
    var isOnAir: Bool { txPhase == .transmitting || txPhase == .stopping }

    static func clock(_ seconds: Double) -> String {
        let total = Int(max(seconds, 0))
        return String(format: "%02d:%02d", total / 60, total % 60)
    }

    static func timeText(_ date: Date) -> String {
        let formatter = DateFormatter()
        formatter.dateFormat = "HH:mm:ss"
        return formatter.string(from: date)
    }

    /// 音量條的長度：−50 dB 以下是空的，0 dB 是滿的。
    static func levelFraction(_ db: Double, floor: Double = -50) -> Double { min(max((db - floor) / -floor, 0), 1) }

    /// 發射來源是只播一次的影片檔（沒有勾循環播放，或這一次是定時發射）：按下發射才開始播，播完自動停止發射。
    var videoPlaysOnce: Bool { settings.sourceKind == .video && videoName != nil && (!settings.loopVideo || scheduledRun) }

    /// 發射來源是沒有勾循環播放的圖片序列：從預覽的那一張送到最後一張，送完自動停止發射。
    var imagesPlayOnce: Bool { settings.sourceKind == .images && !imageFiles.isEmpty && !settings.loopImages }

    /// 「12.3 dB」「−1.4 dB」：標在收到的畫面上的訊雜比，取到小數一位。
    static func snrText(_ db: Double) -> String {
        let tenths = Int((abs(db) * 10).rounded())
        return (db < 0 && tenths > 0 ? "−" : "") + "\(tenths / 10).\(tenths % 10) dB"
    }

    /// 「−18 dB」：負號用數學的減號，與版面稿一致。
    static func dbText(_ db: Double) -> String {
        let value = Int(db.rounded())
        return (value < 0 ? "−\(-value)" : "\(value)") + " dB"
    }
}

// MARK: - FreeDV Reporter 與 HamDV

extension AppModel {
    var reporterOnline: Bool { reporterStatus == NBTV_REPORTER_ONLINE }

    // 草稿只在主畫面編輯。已套用的內容保留到本次執行結束，不存入電台設定。
    static func validReporterMessage(_ text: String) -> Bool {
        !text.utf8.contains(0) && nbtv_reporter_message_valid(text) != 0
    }

    @discardableResult
    func applyReporterMessage(_ draft: String) -> Bool {
        let text = draft.trimmingCharacters(in: .whitespaces)
        guard settings.reporterEnabled, Self.validReporterMessage(text) else { return false }
        reporterPublicMessage = text
        return true
    }

    var reporterUsingCAT: Bool {
        if let reporterCAT { return reporterCAT.target == CATTarget(settings) }
        return false
    }

    /// 只有目前電台的確認讀值可蓋過手動備用頻率，且不寫回使用者設定。
    var reporterFrequency: String {
        get {
            if let reporterCAT, reporterCAT.target == CATTarget(settings) { return CATTarget.kHz(reporterCAT.hz) }
            return settings.reporterKHz
        }
        set {
            cancelReporterRead()
            invalidateHamDVReception()
            reporterCAT = nil
            settings.reporterKHz = newValue.trimmingCharacters(in: .whitespacesAndNewlines)
            reporterNeedsRead = reporterTarget != nil
            reporterReadAfter = ProcessInfo.processInfo.systemUptime + 0.5
        }
    }

    private func cancelReporterRead() {
        reporterRead?.cancel()
        reporterRead = nil
    }

    private func cancelCATModeRead() {
        catModeRead?.cancel()
        catModeRead = nil
    }

    private func acceptReporterFrequency(_ target: CATTarget, hz: Int64) {
        let previousHz = nbtv_cat_parse_khz(reporterFrequency)
        reporterTarget = target
        reporterVoice = reporterVoiceActive
        reporterNeedsRead = false
        reporterReadAfter = ProcessInfo.processInfo.systemUptime + (hz > 0 ? 2 : 10)
        if hz > 0 {
            if reporterCAT?.target != target || reporterCAT?.hz != hz { reporterCAT = (target, hz) }
        } else if reporterCAT != nil {
            reporterCAT = nil
        }
        if previousHz != nbtv_cat_parse_khz(reporterFrequency) { invalidateHamDVReception() }
    }

    private func acceptCATMode(_ target: CATTarget, mode: Int, ok: Bool) {
        guard CATTarget(settings) == target else { return }
        catModeTarget = target
        catModeNeedsRead = false
        catModeReadAfter = ProcessInfo.processInfo.systemUptime + (ok ? 3 : 10)
        if ok {
            if catRigMode != mode { catRigMode = mode }
        } else if catRigMode != 0 {
            catRigMode = 0
        }
    }

    /// Spots 與 HamDV 清單只借用電台讀值比對同頻。公開通報仍須由使用者另行啟用。
    private var needsCATFrequency: Bool { settings.reporterEnabled || settings.hamDVEnabled || spotsOpen }
    private var reporterVoiceActive: Bool {
        voiceWithTransmit || (settings.hamDVEnabled && settings.receiveMode != .image)
    }

    func updateReporterCAT(_ target: CATTarget, reply: CATReply) {
        guard CATTarget(settings) == target else { return }
        let ok = reply.state.map { Int($0.status) == NBTV_CAT_OK } ?? false
        let mode = ok ? Int(reply.state?.mode ?? 0) : 0
        cancelCATModeRead()
        acceptCATMode(target, mode: mode, ok: ok)
        guard needsCATFrequency else { return }
        cancelReporterRead()
        let hz = ok ? (reply.state?.hz ?? 0) : 0
        acceptReporterFrequency(target, hz: hz)
    }

    /// 只要設定了 CAT，即在背景輕量查詢電台模式以偵測 LSB／LSB-D 提醒（與 Reporter 頻率查詢各自獨立）。
    /// rigctld 持續溫和輪詢；直接連接的序列埠只在切換目標時讀一次，避免與 PTT 搶序列埠。
    func pollCATModeMonitor(now: Double = ProcessInfo.processInfo.systemUptime, forceInTests: Bool = false) {
        let target = live && settings.pttMode.usesCAT ? CATTarget(settings) : nil
        if target != catModeTarget {
            cancelCATModeRead()
            catModeTarget = target
            catRigMode = 0
            catModeNeedsRead = target != nil
            catModeReadAfter = now + 0.5
        }
        guard let target else { return }
        if !forceInTests {
            guard allowReporting,
                  ProcessInfo.processInfo.environment["NBTV_NO_DEVICES"] == nil,
                  settings.debugPTTDriver == nil,
                  engine?.output.simulated != true else { return }
        }
        guard reporterRead == nil, catModeRead == nil, now >= catModeReadAfter,
              catModeNeedsRead || target.network,
              canControlCAT, !reporterSleeping, !reporterEditing, !decodingRecording else { return }
        let token = Progress(totalUnitCount: 1)
        catModeRead = token
        pttQueue.async { [weak self] in
            let status = target.readStatus(token)
            DispatchQueue.main.async { [weak self] in
                guard let self, self.catModeRead === token else { return }
                self.catModeRead = nil
                guard target == CATTarget(self.settings) else { return }
                self.acceptCATMode(target, mode: status.mode, ok: status.ok)
            }
        }
    }

    /// 初次讀取完成前不以舊的手動頻率上線。rigctld 持續跟隨旋鈕，直接連接的序列埠只在需要時開一次。
    @discardableResult
    func pollReporterCAT(now: Double = ProcessInfo.processInfo.systemUptime) -> Bool {
        let target = Voice.available && needsCATFrequency ? CATTarget(settings) : nil
        let voice = reporterVoiceActive
        defer { reporterVoice = voice }
        if target != reporterTarget {
            cancelReporterRead()
            invalidateHamDVReception()
            reporterTarget = target
            reporterCAT = nil
            reporterNeedsRead = target != nil
            reporterReadAfter = now + 0.5   // 避免輸入位址或埠號的途中就連線
        } else if target != nil && voice && !reporterVoice && reporterRead == nil && !reporterNeedsRead {
            reporterNeedsRead = true
            reporterReadAfter = now
        }
        guard let target, reporterRead == nil, now >= reporterReadAfter,
              reporterNeedsRead || (target.network && (voice || reporterSettingsOpen || spotsOpen)),
              canControlCAT, !reporterSleeping, !reporterEditing, !reporterFrequencyFocused,
              !decodingRecording else { return !reporterNeedsRead }
        let token = Progress(totalUnitCount: 1)
        reporterRead = token
        // 讓已開始的查頻先完成並關閉連線，避免在按下 PTT 後才斷開另一條 CAT 連線。
        pttQueue.async { [weak self] in
            let hz = target.readFrequency(token)
            DispatchQueue.main.async { [weak self] in
                guard let self, self.reporterRead === token else { return }
                self.reporterRead = nil
                guard target == CATTarget(self.settings), self.needsCATFrequency,
                      !self.reporterFrequencyFocused, !self.reporterEditing else { return }
                self.acceptReporterFrequency(target, hz: hz)
            }
        }
        return !reporterNeedsRead
    }

    var reporterMode: Int32? {
        // 手動只收 NORA 或 Mondrian 時，待機也不通報。自動接收保留 RADE 連線，由 reporterSpots 過濾。
        if txPhase == .idle, let fixed = settings.receiveMode.fixedVoice, fixed.reporterMode == nil { return nil }
        guard let layout = displayedTransmitVoiceLayout ?? requestedTransmitVoiceLayout else { return Int32(NBTV_REPORTER_MODE_NBEETV) }
        return layout.reporterMode
    }

    var reporterModeLabel: String {
        guard let reporterMode else { return "" }
        return String(cString: nbtv_reporter_mode_label(reporterMode))
    }

    var reporterMessage: String {
        guard reporterMode != nil else { return L("此模式不支援 FreeDV Reporter") }
        return reportingMessage(status: reporterStatus, hamDV: false)
    }

    var hamDVMessage: String {
        reportingMessage(status: hamDVStatus, hamDV: true)
    }

    private func reportingMessage(status: Int, hamDV: Bool) -> String {
        let invalid = Int(nbtv_reporter_validate(settings.callsign, settings.reporterGrid, nbtv_cat_parse_khz(reporterFrequency)))
        let prefix = hamDV ? "HamDV · " : ""
        switch invalid == NBTV_REPORTER_OFF ? status : invalid {
        case NBTV_REPORTER_CALLSIGN: return prefix + L("請設定有效的電台呼號")
        case NBTV_REPORTER_GRID: return prefix + L("請輸入有效的網格")
        case NBTV_REPORTER_FREQUENCY: return prefix + L("請輸入通報頻率")
        case NBTV_REPORTER_CONNECTING: return hamDV ? L("正在連線到 HamDV…") : L("正在連線到 FreeDV Reporter…")
        case NBTV_REPORTER_ONLINE: return hamDV ? L("HamDV 已連線 · %@", hamDVLayout?.title ?? "") : L("已連線，TX Mode 為 %@", reporterModeLabel)
        case NBTV_REPORTER_RETRY: return prefix + L("連線失敗，稍後重試")
        case NBTV_REPORTER_REFUSED: return prefix + L("伺服器拒絕通報，請檢查呼號與網格")
        default: return hamDV ? prefix + L("等待使用純語音模式") : L("等待語音啟用")
        }
    }

    enum ReporterActivity { case off, receiving, transmitting }

    private var reportingAllowed: Bool {
        Voice.available && !reporterSleeping && !reporterEditing && !scheduledRun && !pttTesting &&
            !setupWizardOpen && !decodingRecording
    }

    /// 按 PTT 或只送影像不算 FreeDV 發射。暫停影像時麥克風仍在送，直到語音尾端播完。
    func reporterActivity(receiving: Bool) -> ReporterActivity {
        guard settings.reporterEnabled, reporterMode != nil, reportingAllowed else { return .off }
        switch txPhase {
        case .idle: return receiving && voiceWithTransmit ? .receiving : .off
        case .starting: return txVoiceLayout != nil ? .receiving : .off
        case .transmitting, .stopping: return voiceTxOn && txVoiceLayout != nil ? .transmitting : .off
        }
    }

    private func invalidateHamDVReception() {
        hamDVRecent = nil
        hamDVSince = .now()
    }

    /// 自動接收只短暫沿用最近的實際收訊模式，不改變使用者的發射預選。
    private func noteHamDV(_ layout: VoiceLayout?, at inputTime: DispatchTime) {
        guard settings.receiveMode == .automatic else { return }
        hamDVRecent = (layout, inputTime + .seconds(2),
                       nbtv_cat_parse_khz(reporterFrequency), requestedTransmitVoiceLayout)
    }

    func hamDVRoute(receiving: Bool, now: DispatchTime = .now()) -> (layout: VoiceLayout, activity: ReporterActivity)? {
        guard settings.hamDVEnabled, reportingAllowed else { return nil }
        switch txPhase {
        case .transmitting, .stopping:
            guard voiceTxOn, let layout = txVoiceLayout, layout.voiceOnly else { return nil }
            return (layout, .transmitting)
        case .starting:
            guard let layout = txVoiceLayout, layout.voiceOnly else { return nil }
            return (layout, .receiving)
        case .idle:
            guard receiving else { return nil }
            if let fixed = settings.receiveMode.fixedVoice { return (fixed, .receiving) }
            guard settings.receiveMode == .automatic else { return nil }
            let preset = requestedTransmitVoiceLayout
            if let recent = hamDVRecent {
                if now < recent.until, recent.preset == preset,
                   recent.hz == nbtv_cat_parse_khz(reporterFrequency) {
                    return recent.layout.map { ($0, .receiving) }
                }
                hamDVRecent = nil
            }
            guard let preset, preset.voiceOnly else { return nil }
            return (preset, .receiving)
        }
    }

    /// 依實際接收的 V1／V2 通報。分頻圖只用與該圖重疊、且語音已同步的樣本。
    static func reporterSpots(_ update: RxUpdate, pure: VoiceLayout?) -> [VoiceReport] {
        guard !update.recording, DispatchTime.now() < update.inputTime + .seconds(2) else { return [] }
        if let pure {
            guard update.voiceSynced == true, update.voiceSnrDb.isFinite else { return [] }
            switch pure {
            case .voiceOnlyV1: return [.radeV1(update.voiceSnrDb)]
            case .voiceOnlyV2: return [.radeV2(update.voiceSnrDb)]
            default: return []
            }
        }
        if case .hamDVOnly? = update.monitoredVoice { return [] }
        if update.monitoredVoice == .splitNoraV2 { return [] }
        if case let .radeV1(snr)? = update.monitoredVoice, snr.isFinite { return [.radeV1(snr)] }
        if case let .radeV2(snr)? = update.monitoredVoice, snr.isFinite { return [.radeV2(snr)] }
        let frames: [VoiceReport] = update.frames.compactMap { frame in
            let hqCall = frame.decoded ? (frame.hqIdentity?.callsign ?? "") : ""
            let callsign = !hqCall.isEmpty ? hqCall : (frame.headerOK ? frame.callsign : "")
            guard !callsign.isEmpty, frame.airtimeFactor > 1, frame.noraV2SnrDb == nil,
                  let snr = frame.radeV2SnrDb, snr.isFinite else { return nil }
            return .nbeeTV(callsign, snr)
        }
        if frames.isEmpty, case let .nbeeTV(_, snr)? = update.monitoredVoice, snr.isFinite { return [.nbeeTV("", snr)] }
        return frames
    }

    private func disconnectReporter() {
        guard let reporter, reporterStatus != NBTV_REPORTER_OFF else { return }
        _ = nbtv_reporter_update(reporter, 0, "", "", 0, 0, 0)
        reporterStatus = NBTV_REPORTER_OFF
    }

    private func disconnectHamDV() {
        if let hamDVReporter, hamDVStatus != NBTV_REPORTER_OFF {
            _ = nbtv_reporter_update(hamDVReporter, 0, "", "", 0, 0, 0)
        }
        if hamDVStatus != NBTV_REPORTER_OFF { hamDVStatus = NBTV_REPORTER_OFF }
        if hamDVLayout != nil { hamDVLayout = nil }
    }

    private func refreshHamDV(receiving: Bool, spot: RxUpdate.HamDVSpot?) {
        guard let route = hamDVRoute(receiving: receiving), let mode = route.layout.hamDVMode else {
            disconnectHamDV()
            return
        }
        if hamDVReporter == nil { hamDVReporter = nbtv_hamdv_create() }
        guard let handle = hamDVReporter else { hamDVStatus = NBTV_REPORTER_RETRY; return }
        let status = Int(nbtv_reporter_update(handle, 1, settings.callsign, settings.reporterGrid,
                                               nbtv_cat_parse_khz(reporterFrequency), mode,
                                               route.activity == .transmitting ? 1 : 0))
        if hamDVStatus != status { hamDVStatus = status }
        if hamDVLayout != route.layout { hamDVLayout = route.layout }
        guard status == NBTV_REPORTER_CONNECTING || status == NBTV_REPORTER_ONLINE,
              route.activity == .receiving, receiving, txPhase == .idle,
              let spot, spot.inputTime >= hamDVSince, spot.layout == route.layout, spot.snr.isFinite else { return }
        nbtv_hamdv_rx(handle, spot.callsign, mode, spot.snr)
    }

    /// 這裡只交付最新狀態。網路連線、重試和重複通報的限制由共用的背景工作處理。
    private func refreshReporter(hamDVSpot: RxUpdate.HamDVSpot? = nil) {
        guard allowReporting, let engine else { return }
        guard !engine.output.simulated, !engine.speaker.simulated, settings.debugPTTDriver == nil,
              pollReporterCAT() else {
            disconnectReporter()
            disconnectHamDV()
            return
        }
        refreshHamDV(receiving: engine.isReceiving, spot: hamDVSpot)
        let activity = reporterActivity(receiving: engine.isReceiving)
        guard activity != .off, let mode = reporterMode else { disconnectReporter(); return }
        if reporter == nil { reporter = nbtv_reporter_create() }
        let status = reporter.map {
            nbtv_reporter_set_message($0, reporterPublicMessage)
            return Int(nbtv_reporter_update($0, 1, settings.callsign, settings.reporterGrid, nbtv_cat_parse_khz(reporterFrequency),
                                            mode, activity == .transmitting ? 1 : 0))
        } ?? NBTV_REPORTER_RETRY
        if status != reporterStatus { reporterStatus = status }
    }
}
