// 即時語音：純語音以 FreeDV RADE、NORA 或 Mondrian 收發麥克風語音；以下分頻版面同時送畫面。
//   標準、窄  給 FM 用的模式。通道的音訊頻帶切成兩段，語音在低的一段（360–1220 Hz），畫面放慢之後搬到高的一段（1335 Hz 起）。
//             語音可選 RADE V2 或 NORA V2，切換時畫面速度與位置不變。
//   短波分頻 V2  模式 8–14 的畫面沿用「窄」的頻帶與速度，低頻留給所選的語音編解碼器。
// 以前另有短波的「疊加 V1、V2」（RADE 的語音直接加在畫面的頻帶上），2026-12 拿掉了：實測效果不好。
// 舊設定裡的 overlay、overlay-v2 讀成短波分頻 V2（VoiceLayout.stored）；核心與命令列工具 nbtv-duplex 還留著那兩種版面。
// 編解碼器在核心之外的 voice 模組；建置時沒有把它編進來的話，Voice.available 是 false，介面上不會出現這個功能。
// 合成與分離由核心做（nbtv.h 的 nbtv_duplex_*）。
import CNBTV
import AVFoundation
import CoreAudio
import Foundation

enum VoiceSource: String, CaseIterable {
    case microphone, video
    var title: String { self == .video ? L("影片音軌") : L("麥克風") }
}

/// 接收的搜尋範圍獨立保存。只有固定純語音會停掉圖片接收機。
enum ReceiveMode: String, CaseIterable {
    case automatic = "auto", image
    case voiceV1 = "voice-only-v1", voiceV2 = "voice-only-v2"
    case noraV1 = "nora-v1", noraV2 = "nora-v2", mondrian

    var fixedVoice: VoiceLayout? {
        switch self {
        case .automatic, .image: return nil
        case .voiceV1: return .voiceOnlyV1
        case .voiceV2: return .voiceOnlyV2
        case .noraV1: return .noraV1
        case .noraV2: return .noraV2
        case .mondrian: return .mondrian
        }
    }

    var title: String {
        fixedVoice?.title ?? (self == .automatic ? L("自動") : L("影像"))
    }
}

/// 版面：語音與畫面怎麼放在同一個音訊通道裡。
enum VoiceLayout: String, CaseIterable {
    case standard   // 畫面放慢 1.5 倍，佔到 2866 Hz
    case narrow     // 畫面放慢 1.8 倍，只佔到 2611 Hz：給音訊上緣比較窄的電台
    case hfSplitV2 = "hf-split-v2"
    case standardNoraV2 = "standard-nora-v2", narrowNoraV2 = "narrow-nora-v2"
    case hfSplitNoraV2 = "hf-split-nora-v2"

    case voiceOnlyV1 = "voice-only-v1", voiceOnlyV2 = "voice-only-v2"
    case noraV1 = "nora-v1", noraV2 = "nora-v2", mondrian

    var voiceOnly: Bool {
        switch self {
        case .voiceOnlyV1, .voiceOnlyV2, .noraV1, .noraV2, .mondrian: return true
        case .standard, .narrow, .hfSplitV2, .standardNoraV2, .narrowNoraV2, .hfSplitNoraV2: return false
        }
    }

    var hfSplit: Bool { self == .hfSplitV2 || self == .hfSplitNoraV2 }
    var fmNarrow: Bool { self == .narrow || self == .narrowNoraV2 }
    var splitNora: Bool { self == .hfSplitNoraV2 || self == .standardNoraV2 || self == .narrowNoraV2 }
    var splitVoice: VoiceLayout { splitNora ? .noraV2 : .voiceOnlyV2 }
    var pictureMenuTitle: String {
        if hfSplit { return splitVoice.title }
        return splitVoice.title + " · " + (fmNarrow ? L("窄") : L("標準"))
    }

    static func picture(fm: Bool, narrow: Bool, nora: Bool) -> VoiceLayout {
        if !fm { return nora ? .hfSplitNoraV2 : .hfSplitV2 }
        if narrow { return nora ? .narrowNoraV2 : .narrow }
        return nora ? .standardNoraV2 : .standard
    }

    /// 設定裡存的值 → 版面。拿掉的短波疊加（overlay、overlay-v2）一樣是給短波的模式，換成短波分頻 V2；不認得的是 nil。
    static func stored(_ value: String?) -> VoiceLayout? {
        if value == "overlay" || value == "overlay-v2" { return .hfSplitV2 }
        return value.flatMap(VoiceLayout.init(rawValue:))
    }

    var code: Int32 {
        switch self {
        case .voiceOnlyV1: return NBTV_DUPLEX_OVERLAY
        case .voiceOnlyV2: return NBTV_DUPLEX_OVERLAY_V2
        case .noraV1: return Int32(NBTV_DUPLEX_NORA_V1)
        case .noraV2: return Int32(NBTV_DUPLEX_NORA_V2)
        case .mondrian: return Int32(NBTV_DUPLEX_MONDRIAN)
        case .standard: return NBTV_DUPLEX_STANDARD
        case .narrow, .hfSplitV2: return NBTV_DUPLEX_NARROW
        case .standardNoraV2: return Int32(NBTV_DUPLEX_STANDARD_NORA_V2)
        case .narrowNoraV2, .hfSplitNoraV2: return Int32(NBTV_DUPLEX_NARROW_NORA_V2)
        }
    }
    /// 介面上的名稱
    var title: String {
        switch self {
        case .voiceOnlyV1: return "RADE V1"
        case .voiceOnlyV2: return "RADE V2"
        case .noraV1: return "NORA V1"
        case .noraV2: return "NORA V2"
        case .mondrian: return "Mondrian"
        case .standard: return L("標準")
        case .narrow: return L("窄")
        case .hfSplitV2: return L("短波分頻 V2")
        case .hfSplitNoraV2: return L("短波分頻 NORA V2")
        case .standardNoraV2: return L("標準") + " · NORA V2"
        case .narrowNoraV2: return L("窄") + " · NORA V2"
        }
    }
    var receiveFamily: ReceiveFamily {
        switch self {
        case .standard, .narrow, .standardNoraV2, .narrowNoraV2: return .fm
        case .hfSplitV2, .hfSplitNoraV2, .voiceOnlyV1, .voiceOnlyV2, .noraV1, .noraV2, .mondrian: return .shortwave
        }
    }
    /// 語音編解碼器由混頻版面決定。
    var codec: Int32 { nbtv_duplex_voice_codec(code) }
    /// FreeDV Reporter 的通報模式：影像＋RADE V2 回報 RADEV2 + containing_mode="NBeeTV"，純語音 V2／V1 分別回報 RADEV2／RADEV1。
    var reporterMode: Int32? {
        switch self {
        case .noraV1, .noraV2, .mondrian, .standardNoraV2, .narrowNoraV2, .hfSplitNoraV2: return nil
        case .voiceOnlyV1: return Int32(NBTV_REPORTER_MODE_RADEV1)
        case .voiceOnlyV2: return Int32(NBTV_REPORTER_MODE_RADEV2)
        case .standard, .narrow, .hfSplitV2: return Int32(NBTV_REPORTER_MODE_NBEETV)
        }
    }
    /// HamDV 只通報純語音，影像分頻的 RADE V2 不當成標準語音。
    var hamDVMode: Int32? {
        switch self {
        case .voiceOnlyV1, .voiceOnlyV2: return reporterMode
        case .noraV1: return Int32(NBTV_REPORTER_MODE_NORA_V1)
        case .noraV2: return Int32(NBTV_REPORTER_MODE_NORA_V2)
        case .mondrian: return Int32(NBTV_REPORTER_MODE_MONDRIAN)
        case .standard, .narrow, .hfSplitV2, .standardNoraV2, .narrowNoraV2, .hfSplitNoraV2: return nil
        }
    }
    /// 一幀在空中的時間是原來的幾倍
    var slowFactor: Double { nbtv_duplex_slow_factor(code) }
    /// 畫面佔到多高的頻率（Hz）
    var pictureHighHz: Double { nbtv_duplex_picture_high_hz(code) }
    var pictureBandText: String { "\(Int(nbtv_duplex_picture_low_hz(code).rounded()))–\(Int(pictureHighHz.rounded())) Hz" }
    /// 語音在空中的名目頻率範圍（Hz）
    var voiceLowHz: Double { nbtv_duplex_voice_low_hz(code) }
    var voiceHighHz: Double { nbtv_duplex_voice_high_hz(code) }
    var voiceBandText: String { "\(Int(voiceLowHz.rounded()))–\(Int(voiceHighHz.rounded())) Hz" }
    /// 這個模式能不能照這個版面和語音一起送。
    func supports(_ mode: ModeInfo?) -> Bool {
        if voiceOnly { return true }
        guard let mode else { return false }
        return mode.receiveFamily == receiveFamily
    }
    /// 對應 nbtv_pause_tx_set_mode 的語音模式代號。
    var pauseMode: Int32 {
        switch self {
        case .hfSplitNoraV2, .narrowNoraV2: return Int32(NBTV_PAUSE_MODE_SPLIT_NORA_V2)
        case .standardNoraV2: return Int32(NBTV_PAUSE_MODE_FM_STANDARD_NORA_V2)
        case .hfSplitV2, .narrow: return Int32(NBTV_PAUSE_MODE_SPLIT_V2)
        case .voiceOnlyV2: return Int32(NBTV_PAUSE_MODE_STANDARD_V2)
        case .standard: return Int32(NBTV_PAUSE_MODE_FM_STANDARD_V2)
        case .voiceOnlyV1: return Int32(NBTV_PAUSE_MODE_PURE_V1)
        case .noraV1: return Int32(NBTV_PAUSE_MODE_NORA_V1)
        case .noraV2: return Int32(NBTV_PAUSE_MODE_NORA_V2)
        case .mondrian: return Int32(NBTV_PAUSE_MODE_MONDRIAN)
        }
    }
    /// RADE V2 先墊三個 40 ms 幀。NORA 與 Mondrian 每幀 120 ms，先墊兩幀，避免裝置時鐘略有偏差就斷音。
    var startSeconds: Double {
        switch self {
        case .noraV1, .noraV2, .mondrian, .standardNoraV2, .narrowNoraV2, .hfSplitNoraV2: return 0.24
        default: return 0.12
        }
    }
    /// 和語音一起送時，結尾留這麼久的靜音（平常是 0.1 秒）：語音的「結束」標記要在放開 PTT 之前送完。
    /// 要放得下墊著的那些、最後不滿一段補滿的、和標記本身（RADE V2 是 120 毫秒）
    var endSeconds: Double {
        switch self {
        // NORA V2 結束時還要送完交錯器緩衝的語音，最長約 770 ms。
        case .noraV2, .standardNoraV2, .narrowNoraV2, .hfSplitNoraV2: return 1.2
        case .noraV1, .mondrian: return 0.6
        default: return 0.45
        }
    }
    /// 語音的佇列中途空掉之後，輸出要等到停的長度是這麼多個取樣（48 kHz）的整數倍才接回去，對方的接收端才不必重新同步
    /// （見 AudioOutput.setVoiceTiming）。RADE V2 是一個數據幀（1920 個，40 毫秒）
    var gapSamples: Int { Int(nbtv_voice_gap_samples(codec)) * NBTV.sampleRate / Int(NBTV_VOICE_SIGNAL_RATE) }
}

enum Voice {
    /// 這份 app 有沒有把語音的編解碼器編進來
    static let available = nbtv_voice_available() != 0
    /// 編解碼器的名稱與版本，例如「FreeDV RADE V1 + V2 (rade_c 28d4483)」
    static var codecName: String { String(cString: nbtv_voice_description()) }
    /// 喇叭那一頭：解出來的語音墊到這麼多才開始播，積到上限就先不排新的（兩邊音效卡的快慢不會剛好一樣）
    static let speakerStartSeconds = 0.15
    static let speakerLimitSeconds = 0.8
}

/// 發射端：麥克風的語音（48 kHz）→「語音那一半」的音訊（48 kHz，已經放到語音該在的頻段、照比例調好音量），
/// 播放時一個取樣一個取樣加到畫面那一半上（AudioOutput.enqueueVoice）。只能在同一條佇列上用。
final class VoiceSender {
    private let encoder: OpaquePointer
    private let mixer: OpaquePointer
    private var iq = [Float](repeating: 0, count: 2 * 2048)

    /// modeID 目前沒有用到：語音和畫面一樣大（核心預設的 0 dB，和 CoreTransmitter.setDuplex 給的同一個值）。
    init?(layout: VoiceLayout, modeID: Int) {
        guard let encoder = nbtv_voice_tx_create(layout.codec) else { return nil }
        guard let mixer = nbtv_duplex_tx_create(layout.code) else {
            nbtv_voice_tx_destroy(encoder)
            return nil
        }
        self.encoder = encoder
        self.mixer = mixer
    }

    deinit {
        nbtv_voice_tx_destroy(encoder)
        nbtv_duplex_tx_destroy(mixer)
    }

    /// 推入語音，回傳多出來的那一段音訊（還沒湊滿一段時是空的）。
    func process(_ speech: [Float], source: VoiceSource) -> [Float] {
        speech.withUnsafeBufferPointer { pcm in
            switch source {
            case .microphone: nbtv_voice_tx_push(encoder, pcm.baseAddress, Int32(pcm.count))
            case .video: nbtv_voice_tx_push_movie(encoder, pcm.baseAddress, Int32(pcm.count))
            }
        }
        return drain()
    }

    func takeMoviePeak() -> Float { nbtv_voice_tx_take_movie_peak(encoder) }

    /// 這一次發射的語音結束：送出剩下的，加上「結束」的標記（對方的接收端看到它就知道講完了），並把濾波器裡的尾巴擠出來。
    func finish() -> [Float] {
        nbtv_voice_tx_finish(encoder)
        var out = drain()
        let quiet = [Float](repeating: 0, count: 2 * 400)   // 50 毫秒的靜音
        nbtv_duplex_tx_push_voice(mixer, quiet, 400)
        out += take()
        return out
    }

    private func drain() -> [Float] {
        while true {
            let n = nbtv_voice_tx_read(encoder, &iq, 2048)
            guard n > 0 else { break }
            nbtv_duplex_tx_push_voice(mixer, iq, n)
        }
        return take()
    }

    private func take() -> [Float] {
        let pending = Int(nbtv_duplex_tx_pending_voice(mixer))
        guard pending > 0 else { return [] }
        var out = [Float](repeating: 0, count: pending)
        nbtv_duplex_tx_read(mixer, &out, Int32(pending))
        return out
    }
}

/// 標準 V2 與純語音 V1 沒有可驗證的圖片呼號，也不帶 containing_mode。
enum VoiceReport: Equatable {
    case nbeeTV(String, Double)
    case splitNoraV2
    case radeV2(Double)
    case radeV1(Double)
    case hamDVOnly(VoiceLayout, Double)

    var pureLayout: VoiceLayout? {
        switch self {
        case .nbeeTV, .splitNoraV2: return nil
        case .radeV1: return .voiceOnlyV1
        case .radeV2: return .voiceOnlyV2
        case .hamDVOnly(let layout, _): return layout
        }
    }
}

/// 語音和影像分開估計頻偏。未鎖定時只有方向，不能拿嘗試中的校正量當測量值。
enum VoiceTuning: Equatable {
    case locked(hz: Int, corrected: Bool)
    case searching(high: Bool)

    init?(_ reading: nbtv_voice_tuning, synced: Bool) {
        if synced {
            guard let hz = Int(exactly: reading.offset_hz.rounded()) else { return nil }
            self = .locked(hz: hz, corrected: reading.corrected != 0)
        } else {
            guard reading.mistune != 0 else { return nil }
            self = .searching(high: reading.mistune > 0)
        }
    }

    var offsetText: String? {
        guard case let .locked(hz, _) = self else { return nil }
        return (hz < 0 ? "−\(hz.magnitude)" : "+\(hz)") + " Hz"
    }

    var detail: String {
        switch self {
        case let .locked(_, corrected):
            let value = offsetText ?? "—"
            return corrected ? L("語音頻偏 %@ · 已自動校正", value) : L("語音頻偏 %@", value)
        case let .searching(high):
            return high ? L("語音頻率偏高，嘗試自動校正") : L("語音頻率偏低，嘗試自動校正")
        }
    }
}

/// 接收端：電台收到的音訊（48 kHz）→ 分出語音那一段 → 解出語音（48 kHz）。只能在同一條佇列上用。
final class VoiceReceiver {
    private let splitter: OpaquePointer?
    private let decoder: OpaquePointer?
    private let follower: OpaquePointer?
    private var iq = [Float](repeating: 0, count: 2 * 2048)
    private var speech = [Float](repeating: 0, count: 9600)

    convenience init?(mode: ReceiveMode) {
        if let fixed = mode.fixedVoice { self.init(layout: fixed) }
        else { self.init(follower: mode == .automatic ? nbtv_voice_follow_rx_create_auto() : nbtv_voice_follow_rx_create()) }
    }

    private init?(follower: OpaquePointer?) {
        guard let follower else { return nil }
        self.follower = follower
        self.splitter = nil
        self.decoder = nil
    }

    init?(layout: VoiceLayout) {
        self.follower = nil
        guard let decoder = nbtv_voice_rx_create(layout.codec) else { return nil }
        guard let splitter = nbtv_duplex_rx_create(layout.code) else {
            nbtv_voice_rx_destroy(decoder)
            return nil
        }
        nbtv_duplex_rx_enable(splitter, 0, 1)   // 畫面那一路由另一個接收機自己分
        self.splitter = splitter
        self.decoder = decoder
    }

    deinit {
        nbtv_voice_follow_rx_destroy(follower)
        nbtv_duplex_rx_destroy(splitter)
        nbtv_voice_rx_destroy(decoder)
    }

    /// 回到剛建立的狀態（重新開始接收時）。
    func reset() {
        if let follower { nbtv_voice_follow_rx_reset(follower); return }
        nbtv_duplex_rx_reset(splitter)
        nbtv_voice_rx_reset(decoder)
    }

    /// 推入收到的音訊，回傳解出來的語音（沒有同步到語音的訊號時是空的）。
    func process(_ samples: [Float]) -> [Float] {
        if let follower {
            samples.withUnsafeBufferPointer { nbtv_voice_follow_rx_push(follower, $0.baseAddress, Int32($0.count)) }
            let count = nbtv_voice_follow_rx_available(follower)
            guard count > 0 else { return [] }
            var out = [Float](repeating: 0, count: Int(count))
            nbtv_voice_follow_rx_read(follower, &out, count)
            return out
        }
        samples.withUnsafeBufferPointer { nbtv_duplex_rx_push(splitter, $0.baseAddress, Int32($0.count)) }
        while true {
            let n = nbtv_duplex_rx_read_voice(splitter, &iq, 2048)
            guard n > 0 else { break }
            nbtv_voice_rx_push(decoder, iq, n)
        }
        var out: [Float] = []
        while true {
            let n = Int(nbtv_voice_rx_read(decoder, &speech, Int32(speech.count)))
            guard n > 0 else { break }
            out.append(contentsOf: speech[0..<n])
        }
        return out
    }

    /// 影像接收時自動跟隨到標準 V2 的語音頻帶。
    var standard: Bool { nbtv_voice_follow_rx_standard(follower) != 0 }

    var tuning: nbtv_voice_tuning {
        if let follower { return nbtv_voice_follow_rx_get_tuning(follower) }
        return nbtv_voice_rx_get_tuning(decoder)
    }

    /// 自動模式通報選中的一路。固定影像時仍可偵測未播放的標準 V2。
    var monitoredVoice: VoiceReport? {
        guard let follower else { return nil }
        var snr: Float = 0
        switch Int(nbtv_voice_follow_rx_report(follower, &snr)) {
        case NBTV_VOICE_REPORT_V1: return .radeV1(Double(snr))
        case NBTV_VOICE_REPORT_STANDARD: return .radeV2(Double(snr))
        case NBTV_VOICE_REPORT_SPLIT: return .nbeeTV("", Double(snr))
        case NBTV_VOICE_REPORT_SPLIT_NORA_V2: return .splitNoraV2
        case NBTV_VOICE_REPORT_NORA_V1: return .hamDVOnly(.noraV1, Double(snr))
        case NBTV_VOICE_REPORT_NORA_V2: return .hamDVOnly(.noraV2, Double(snr))
        case NBTV_VOICE_REPORT_MONDRIAN: return .hamDVOnly(.mondrian, Double(snr))
        default: return nil
        }
    }

    /// 只有數據機本次同步解出的呼號可用，不能借用上一張圖片的呼號。
    var heardCallsign: String {
        let value = follower != nil ? nbtv_voice_follow_rx_callsign(follower) : nbtv_voice_rx_callsign(decoder)
        guard let value else { return "" }
        return String(cString: value)
    }

    /// NORA V2 的呼號可能直到最後的結束標記才出現，只在這一次推入音訊後有效。
    func finalHamDVSpot(at inputTime: DispatchTime) -> RxUpdate.HamDVSpot? {
        var snr: Float = 0
        let call = follower != nil ? nbtv_voice_follow_rx_ended_callsign(follower, &snr) :
            nbtv_voice_rx_ended_callsign(decoder, &snr)
        guard let call, call.pointee != 0, snr.isFinite else { return nil }
        return .init(layout: .noraV2, callsign: String(cString: call), snr: Double(snr), inputTime: inputTime)
    }

    /// 目前是不是同步到語音的訊號、訊雜比的估計（dB），以及到目前為止收到幾次「結束」的標記。
    var status: (synced: Bool, snrDb: Double, oversEnded: Int) {
        var s = nbtv_voice_rx_status()
        if let follower { nbtv_voice_follow_rx_get_status(follower, &s) }
        else { nbtv_voice_rx_get_status(decoder, &s) }
        return (s.synced != 0, Double(s.snr_db), Int(s.overs_ended))
    }
}

/// 每次只讀播放器剛播過的一段。拖曳、循環或介面停頓時直接跟到新位置，不把等待期間的音訊累積到電台輸出。
final class MovieVoiceInput {
    private var reader: MovieAudioReader?
    private var track: AVAssetTrack?
    private var generation = -1
    private var cursor = 0
    private var lastTick = ProcessInfo.processInfo.systemUptime

    func pull(track: MovieAudioTrack?, position: Double, generation: Int, now: Double) throws -> [Float] {
        let rate = Double(NBTV.sampleRate)
        let elapsed = min(NBTV.sampleRate / 4, max(0, Int(((now - lastTick) * rate).rounded())))
        lastTick = now
        let end = max(0, Int((position * rate).rounded()))
        let advanced = end - cursor
        if track?.track !== self.track || generation != self.generation || advanced < 0 || advanced > NBTV.sampleRate / 4 {
            self.track = track?.track
            self.generation = generation
            cursor = end
            reader = nil
            if let track { reader = try MovieAudioReader(track: track, from: end) }
        }
        let start = cursor
        cursor = end
        if start < end { return try reader?.read(start..<end) ?? [Float](repeating: 0, count: end - start) }
        return [Float](repeating: 0, count: elapsed)   // 暫停時維持語音時鐘
    }
}

/// 語音發射調變波形的一格（每格 320 個 48 kHz 取樣 ≈ 6.67 ms，240 格 ≈ 1.6 秒）。
struct TxWaveformBin: Equatable {
    var low: Float = 0
    var high: Float = 0
    var rms: Float = 0
}

struct TxWaveformBuffer {
    static let binCount = 240
    static let samplesPerBin = 320
    private(set) var bins: [TxWaveformBin] = []
    private(set) var version: UInt64 = 0
    private var curLow: Float = 0
    private var curHigh: Float = 0
    private var curEnergy = 0.0
    private var curCount = 0

    mutating func reset() {
        bins.removeAll(keepingCapacity: true)
        curLow = 0
        curHigh = 0
        curEnergy = 0
        curCount = 0
        version &+= 1
    }

    mutating func push(_ samples: [Float]) {
        guard !samples.isEmpty else { return }
        var appended = false
        for raw in samples {
            let v: Float = raw.isFinite ? max(-1, min(1, raw)) : 0
            if curCount == 0 {
                curLow = v
                curHigh = v
                curEnergy = Double(v) * Double(v)
                curCount = 1
            } else {
                if v < curLow { curLow = v }
                if v > curHigh { curHigh = v }
                curEnergy += Double(v) * Double(v)
                curCount += 1
            }
            if curCount >= TxWaveformBuffer.samplesPerBin {
                let rms = Float(sqrt(curEnergy / Double(curCount)))
                if bins.count >= TxWaveformBuffer.binCount { bins.removeFirst(bins.count - TxWaveformBuffer.binCount + 1) }
                bins.append(TxWaveformBin(low: curLow, high: curHigh, rms: rms))
                curLow = 0
                curHigh = 0
                curEnergy = 0
                curCount = 0
                appended = true
            }
        }
        if appended { version &+= 1 }
    }
}

/// 麥克風或影片音軌 → 編碼 → 輸出的語音佇列。解碼檔案與語音編碼都在自己的佇列上做。
final class VoiceTransmitPath {
    private let microphone = AudioInput()
    private let queue = DispatchQueue(label: "nbtv.voice.tx", qos: .userInitiated)
    // 以下只在 queue 上讀寫
    private var sender: VoiceSender?
    private var pauseSender: PauseVoiceSender?
    private var movie: MovieVoiceInput?
    private weak var output: AudioOutput?
    private var active = false
    private var level = -120.0
    private var waveform = TxWaveformBuffer()
    private let levelLock = NSLock()

    init() {
        microphone.onSamples = { [weak self] samples in
            guard let self else { return }
            self.queue.async { self.feed(samples) }
        }
    }

    /// 麥克風顯示輸入的均方根；影片顯示進入編碼器的 PCM 峰值，單位都是 dBFS。
    var levelDb: Double {
        levelLock.lock()
        defer { levelLock.unlock() }
        return level
    }

    var waveformVersion: UInt64 {
        levelLock.lock()
        defer { levelLock.unlock() }
        return waveform.version
    }

    func waveformSnapshot() -> (version: UInt64, bins: [TxWaveformBin]) {
        levelLock.lock()
        defer { levelLock.unlock() }
        return (waveform.version, waveform.bins)
    }

    /// 開始。microphoneID 是 nil 時不開任何裝置（測試用：語音由 speak 給）。開不了麥克風時丟出錯誤，這條路不會啟動。
    func start(layout: VoiceLayout, modeID: Int, microphoneID: AudioDeviceID?, output: AudioOutput,
               switchOnPause: Bool = true) throws {
        var ready = false
        queue.sync {
            if switchOnPause, let p = PauseVoiceSender(), nbtv_pause_tx_set_mode(p.handle, layout.pauseMode) == 1 {
                sender = nil
                pauseSender = p
            } else {
                sender = VoiceSender(layout: layout, modeID: modeID)
                pauseSender = nil
            }
            self.output = output
            active = sender != nil || pauseSender != nil
            ready = active
            resetMetrics()
        }
        guard ready else { throw AudioIOError(message: L("語音的編解碼器開不起來")) }
        guard let microphoneID else { return }
        do {
            try microphone.start(deviceID: microphoneID)
        } catch {
            queue.sync { active = false; pauseSender = nil; sender = nil }
            throw error
        }
    }

    var isHotSwitchActive: Bool {
        queue.sync { active && pauseSender != nil }
    }

    /// 測試用：當成麥克風收到了這一段語音（48 kHz）。
    func speak(_ samples: [Float]) {
        queue.async { self.feed(samples) }
    }

    /// 保留麥克風、佇列與裝置時鐘，熱切換至指定的語音模式（NBTV_PAUSE_MODE_*）。回傳前一段在語音輸出佇列中的結束位置。
    func switchMode(_ mode: Int32) -> Int64? {
        queue.sync {
            guard active, let pauseSender, let output,
                  nbtv_pause_tx_set_mode(pauseSender.handle, mode) == 1 else { return nil }
            if mode == Int32(NBTV_PAUSE_MODE_OFF) { resetMetrics() }
            return output.enqueueVoiceTransition(pauseSender.take())
        }
    }

    /// 保留麥克風、佇列與裝置時鐘。回傳前一個頻帶在語音輸出佇列中的結束位置。
    func switchPauseVoice(standard: Bool) -> Int64? {
        switchMode(standard ? Int32(NBTV_PAUSE_MODE_STANDARD_V2) : Int32(NBTV_PAUSE_MODE_SPLIT_V2))
    }

    /// 發射中從影片音軌熱切到麥克風時，先送完影片音軌的結束標記並回傳佇列結束位置。
    func finishMovieForHotSwitch() -> Int64? {
        queue.sync {
            guard active, let sender, let output else { return nil }
            active = false
            movie = nil
            let tail = sender.finish()
            self.sender = nil
            setLevel(-120)
            return output.enqueueVoiceTransition(tail)
        }
    }

    /// 影片來源用同一個 VoiceSender，完全不開麥克風。播放器的位置只能在主執行緒取一次快照。
    func startMovie(layout: VoiceLayout, modeID: Int, video: VideoFileSource, output: AudioOutput) throws {
        try start(layout: layout, modeID: modeID, microphoneID: nil, output: output, switchOnPause: false)
        let track = video.seeking ? nil : video.audioTrack
        let position = video.position, generation = video.seekGeneration
        try queue.sync {
            let source = MovieVoiceInput()
            _ = try source.pull(track: track, position: position, generation: generation, now: ProcessInfo.processInfo.systemUptime)
            movie = source
        }
    }

    func updateMovie(_ video: VideoFileSource?, onError: @escaping (Error) -> Void) {
        let track = video?.seeking == true ? nil : video?.audioTrack
        let position = video?.position ?? 0, generation = video?.seekGeneration ?? -1
        let now = ProcessInfo.processInfo.systemUptime
        queue.async {
            guard self.active, let movie = self.movie else { return }
            do {
                let pcm = try movie.pull(track: track, position: position, generation: generation, now: now)
                self.feed(pcm, source: .video)
            } catch {
                self.movie = nil
                DispatchQueue.main.async { onError(error) }
            }
        }
    }

    /// 這一次發射快結束了：不再收麥克風，把剩下的語音與「結束」的標記排進去。
    func finish() {
        microphone.stop()
        queue.sync {
            guard active else { return }
            active = false
            movie = nil
            if let pauseSender {
                nbtv_pause_tx_finish(pauseSender.handle)
                output?.finishVoice(pauseSender.take())
            } else if let sender {
                output?.finishVoice(sender.finish())
            }
        }
    }

    /// 立刻停下來（發射結束或中止）。
    func stop() {
        microphone.stop()
        queue.sync {
            active = false
            movie = nil
            sender = nil
            pauseSender = nil
            output = nil
            resetMetrics()
        }
    }

    private func resetMetrics() {
        levelLock.lock()
        level = -120
        waveform.reset()
        levelLock.unlock()
    }

    private func setLevel(_ value: Double) {
        levelLock.lock()
        level = value
        levelLock.unlock()
    }

    private func recordWaveform(_ samples: [Float]) {
        levelLock.lock()
        waveform.push(samples)
        levelLock.unlock()
    }

    private func feed(_ samples: [Float], source: VoiceSource = .microphone) {
        guard active, !samples.isEmpty else { return }
        let voice: [Float]
        let mutedPause = pauseSender.map { nbtv_pause_tx_mode($0.handle) == Int32(NBTV_PAUSE_MODE_OFF) } ?? false
        if let pauseSender {
            nbtv_pause_tx_push(pauseSender.handle, samples, Int32(samples.count))
            voice = pauseSender.take()
        } else if let sender {
            voice = sender.process(samples, source: source)
        } else {
            return
        }
        if !mutedPause {
            recordWaveform(samples)
            switch source {
            case .video:
                guard let sender else { return }
                setLevel(20 * log10(max(Double(sender.takeMoviePeak()), 1e-6)))
            case .microphone:
                var energy = 0.0
                for v in samples where v.isFinite { energy += Double(v) * Double(v) }
                setLevel(10 * log10(max(energy / Double(samples.count), 1e-12)))
            }
        }
        if !voice.isEmpty { output?.enqueueVoice(voice) }
    }

    private final class PauseVoiceSender {
        let handle: OpaquePointer

        init?() {
            guard let handle = nbtv_pause_tx_create() else { return nil }
            self.handle = handle
        }

        deinit { nbtv_pause_tx_destroy(handle) }

        func take() -> [Float] {
            let count = nbtv_pause_tx_available(handle)
            guard count > 0 else { return [] }
            var samples = [Float](repeating: 0, count: Int(count))
            let n = Int(nbtv_pause_tx_read(handle, &samples, count))
            if n < samples.count { samples.removeLast(samples.count - n) }
            return samples
        }
    }
}
