// 同時送語音（實驗性）：一邊送畫面，一邊送即時的語音。
//   標準、窄  給 FM 用的模式。通道的音訊頻帶切成兩段，語音在低的一段（360–1220 Hz），畫面放慢之後搬到高的一段（1335 Hz 起）。
//             語音的編解碼器是 FreeDV 的 RADE V2。
//   疊加 V1、V2  給短波的模式（SSB）。語音維持 RADE 原頻率，畫面維持原來的速度；收音雙方要選同一版。
//   短波分頻 V2  模式 8–14 的畫面沿用「窄」的頻帶與速度，低頻留給 RADE V2。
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

/// 版面：語音與畫面怎麼放在同一個音訊通道裡。
enum VoiceLayout: String, CaseIterable {
    case standard   // 畫面放慢 1.5 倍，佔到 2866 Hz
    case narrow     // 畫面放慢 1.8 倍，只佔到 2611 Hz：給音訊上緣比較窄的電台
    case overlay    // 短波 V1 保留舊設定的 rawValue
    case overlayV2 = "overlay-v2"
    case hfSplitV2 = "hf-split-v2"

    var code: Int32 {
        switch self {
        case .standard: return NBTV_DUPLEX_STANDARD
        case .narrow, .hfSplitV2: return NBTV_DUPLEX_NARROW
        case .overlay: return NBTV_DUPLEX_OVERLAY
        case .overlayV2: return NBTV_DUPLEX_OVERLAY_V2
        }
    }
    /// 介面上的名稱
    var title: String {
        switch self {
        case .standard: return L("標準")
        case .narrow: return L("窄")
        case .overlay: return L("疊加 V1")
        case .overlayV2: return L("疊加 V2")
        case .hfSplitV2: return L("短波分頻 V2")
        }
    }
    /// 語音是直接疊在畫面上的（不是分頻）：畫面沒有動過，平常的接收機就收得到，不必另外用一個接收機
    var isOverlay: Bool { self == .overlay || self == .overlayV2 }
    var receiveFamily: ReceiveFamily {
        switch self {
        case .standard, .narrow: return .fm
        case .overlay, .overlayV2, .hfSplitV2: return .shortwave
        }
    }
    /// 這個版面的語音用哪一版的編解碼器（NBTV_VOICE_RADE_V1 或 NBTV_VOICE_RADE_V2）
    var codec: Int32 { nbtv_duplex_voice_codec(code) }
    /// 一幀在空中的時間是原來的幾倍（疊加是 1：沒有放慢）
    var slowFactor: Double { nbtv_duplex_slow_factor(code) }
    /// 畫面佔到多高的頻率（Hz）
    var pictureHighHz: Double { nbtv_duplex_picture_high_hz(code) }
    /// 這個模式能不能照這個版面和語音一起送。
    func supports(_ mode: ModeInfo?) -> Bool {
        guard let mode else { return false }
        return mode.receiveFamily == receiveFamily
    }
    /// 語音排進輸出佇列之後，墊到這麼多才開始送。語音是一段一段編出來的：RADE V2 每段 40 毫秒（墊三段），
    /// V1 每段 120 毫秒（墊兩段）
    var startSeconds: Double { codec == NBTV_VOICE_RADE_V1 ? 0.24 : 0.12 }
    /// 和語音一起送時，結尾留這麼久的靜音（平常是 0.1 秒）：語音的「結束」標記要在放開 PTT 之前送完。
    /// 要放得下墊著的那些、最後不滿一段補滿的、和標記本身（V2 是 120 毫秒，V1 是 144 毫秒）
    var endSeconds: Double { codec == NBTV_VOICE_RADE_V1 ? 0.70 : 0.45 }
    /// 語音的佇列中途空掉之後，輸出要等到停的長度是這麼多個取樣（48 kHz）的整數倍才接回去，對方的接收端才不必重新同步
    /// （見 AudioOutput.voiceGapStep）。RADE V2 是一個符號（960 個，20 毫秒），V1 是一個數據幀（5760 個，120 毫秒）
    var gapSamples: Int { Int(nbtv_voice_gap_samples(codec)) * NBTV.sampleRate / Int(NBTV_VOICE_SIGNAL_RATE) }
}

enum Voice {
    /// 這份 app 有沒有把語音的編解碼器編進來
    static let available = nbtv_voice_available() != 0
    /// 編解碼器的名稱與版本，例如「FreeDV RADE V1 + V2 (rade_c 23c3746)」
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

    init?(layout: VoiceLayout, modeID: Int) {
        guard let encoder = nbtv_voice_tx_create(layout.codec) else { return nil }
        guard let mixer = nbtv_duplex_tx_create(layout.code) else {
            nbtv_voice_tx_destroy(encoder)
            return nil
        }
        self.encoder = encoder
        self.mixer = mixer
        nbtv_duplex_tx_set_voice_gain_db(mixer, nbtv_duplex_app_voice_gain_db(layout.code, Int32(modeID)))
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

/// 接收端：電台收到的音訊（48 kHz）→ 分出語音那一段（疊加的版面是整段音訊）→ 解出語音（48 kHz）。只能在同一條佇列上用。
final class VoiceReceiver {
    private let splitter: OpaquePointer
    private let decoder: OpaquePointer
    private var iq = [Float](repeating: 0, count: 2 * 2048)
    private var speech = [Float](repeating: 0, count: 9600)

    init?(layout: VoiceLayout) {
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
        nbtv_duplex_rx_destroy(splitter)
        nbtv_voice_rx_destroy(decoder)
    }

    /// 回到剛建立的狀態（重新開始接收時）。
    func reset() {
        nbtv_duplex_rx_reset(splitter)
        nbtv_voice_rx_reset(decoder)
    }

    /// 推入收到的音訊，回傳解出來的語音（沒有同步到語音的訊號時是空的）。
    func process(_ samples: [Float]) -> [Float] {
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

    /// 目前是不是同步到語音的訊號、訊雜比的估計（dB），以及到目前為止收到幾次「結束」的標記。
    var status: (synced: Bool, snrDb: Double, oversEnded: Int) {
        var s = nbtv_voice_rx_status()
        nbtv_voice_rx_get_status(decoder, &s)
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

/// 麥克風或影片音軌 → 編碼 → 輸出的語音佇列。解碼檔案與語音編碼都在自己的佇列上做。
final class VoiceTransmitPath {
    private let microphone = AudioInput()
    private let queue = DispatchQueue(label: "nbtv.voice.tx", qos: .userInitiated)
    // 以下只在 queue 上讀寫
    private var sender: VoiceSender?
    private var movie: MovieVoiceInput?
    private weak var output: AudioOutput?
    private var active = false
    private var level = -120.0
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

    /// 開始。microphoneID 是 nil 時不開任何裝置（測試用：語音由 speak 給）。開不了麥克風時丟出錯誤，這條路不會啟動。
    func start(layout: VoiceLayout, modeID: Int, microphoneID: AudioDeviceID?, output: AudioOutput) throws {
        var ready = false
        queue.sync {
            sender = VoiceSender(layout: layout, modeID: modeID)
            self.output = output
            active = sender != nil
            ready = active
            setLevel(-120)
        }
        guard ready else { throw AudioIOError(message: L("語音的編解碼器開不起來")) }
        guard let microphoneID else { return }
        do {
            try microphone.start(deviceID: microphoneID)
        } catch {
            queue.sync { active = false }
            throw error
        }
    }

    /// 測試用：當成麥克風收到了這一段語音（48 kHz）。
    func speak(_ samples: [Float]) {
        queue.async { self.feed(samples) }
    }

    /// 影片來源用同一個 VoiceSender，完全不開麥克風。播放器的位置只能在主執行緒取一次快照。
    func startMovie(layout: VoiceLayout, modeID: Int, video: VideoFileSource, output: AudioOutput) throws {
        try start(layout: layout, modeID: modeID, microphoneID: nil, output: output)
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
            guard active, let sender else { return }
            active = false
            movie = nil
            output?.finishVoice(sender.finish())
        }
    }

    /// 立刻停下來（發射結束或中止）。
    func stop() {
        microphone.stop()
        queue.sync {
            active = false
            movie = nil
            sender = nil
            output = nil
            setLevel(-120)
        }
    }

    private func setLevel(_ value: Double) {
        levelLock.lock()
        level = value
        levelLock.unlock()
    }

    private func feed(_ samples: [Float], source: VoiceSource = .microphone) {
        guard active, let sender, !samples.isEmpty else { return }
        let voice = sender.process(samples, source: source)
        switch source {
        case .video:
            setLevel(20 * log10(max(Double(sender.takeMoviePeak()), 1e-6)))
        case .microphone:
            var energy = 0.0
            for v in samples where v.isFinite { energy += Double(v) * Double(v) }
            setLevel(10 * log10(max(energy / Double(samples.count), 1e-12)))
        }
        if !voice.isEmpty { output?.enqueueVoice(voice) }
    }
}
