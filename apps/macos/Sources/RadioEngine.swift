// 音訊裝置與核心之間的橋樑。核心的接收機與頻譜分析都只在 coreQueue 這條序列佇列上使用，
// 不在即時音訊執行緒、也不在主執行緒上做解調（一幀結束時 nbtv_rx_push 可能花幾十毫秒）。
import CNBTV
import CoreAudio
import Foundation

/// 接收端的一次更新，在主佇列上交給介面。
struct RxUpdate {
    /// 第幾次開始接收的結果。重新開始接收（換裝置、發射結束）之後，先前那一次晚到的更新要丟掉。
    var generation = 0
    var receptionRevision = 0
    var synced = false
    var modeID = -1
    var snrValid = false
    var snrDb = 0.0
    var offsetHz = 0.0
    var symbolsDone = 0
    var symbolsTotal = 0
    var inputLevelDb = -120.0
    var frames: [DecodedFrame] = []
    var spectrumRows: [[Float]] = []
    /// RADE 語音那一路的同步狀態與訊雜比估計；編解碼器不可用時是 nil。
    var voiceSynced: Bool?
    var voiceSnrDb = 0.0
    var voiceTuning: VoiceTuning?
    var monitoredVoice: VoiceReport?
    struct HamDVSpot {
        let layout: VoiceLayout
        let callsign: String
        let snr: Double
        let inputTime: DispatchTime
    }
    var hamDVSpot: HamDVSpot?
    var inputTime = DispatchTime.now()
    /// 這一份來自錄音檔（RadioEngine.beginRecording），不是輸入裝置
    var recording = false

    /// 把核心的狀態抄進來。
    mutating func take(_ status: nbtv_rx_status) {
        synced = status.synced != 0
        modeID = Int(status.mode_id)
        snrValid = status.snr_valid != 0
        snrDb = Double(status.snr_db)
        offsetHz = Double(status.freq_offset_hz)
        symbolsDone = Int(status.frame_symbols_done)
        symbolsTotal = Int(status.frame_symbols_total)
        inputLevelDb = Double(status.input_level_db)
    }
}

/// 所有語音的同步範圍都可協助排除誤判的圖片，分頻語音的 SNR 則依實際編解碼器分開統計。
struct VoiceSNRHistory {
    enum SplitCodec { case rade, nora }
    private var observations: [(samples: Range<Int>, db: Double, codec: SplitCodec?)] = []
    private var nextTrim = 120 * NBTV.sampleRate

    mutating func record(synced: Bool, snrDb: Double, samples: Range<Int>, codec: SplitCodec? = .rade) {
        if synced, snrDb.isFinite, !samples.isEmpty {
            observations.append((samples, snrDb, codec))
        }
    }

    private func measurement(in samples: Range<Int>, codec: SplitCodec?) -> (count: Int, total: Double) {
        var count = 0
        var total = 0.0
        for observation in observations.reversed() {
            if observation.samples.upperBound <= samples.lowerBound { break }
            if let codec, codec != observation.codec { continue }
            let overlap = observation.samples.clamped(to: samples).count
            count += overlap
            total += Double(overlap) * observation.db
        }
        return (count, total)
    }

    func average(in samples: Range<Int>, codec: SplitCodec = .rade) -> Double? {
        let (count, total) = measurement(in: samples, codec: codec)
        return count > 0 ? total / Double(count) : nil
    }

    func syncedForMajority(of samples: Range<Int>) -> Bool {
        measurement(in: samples, codec: nil).count > samples.count / 2
    }

    mutating func trim(at end: Int) {
        guard end >= nextTrim else { return }
        // A full HQ picture takes at most 54 seconds. Keep 90 seconds plus the
        // current batch until all its pictures have been assigned their values.
        observations.removeAll { $0.samples.upperBound <= end - 90 * NBTV.sampleRate }
        nextTrim = end + 30 * NBTV.sampleRate
    }
}

final class RadioEngine {
    /// 接收的更新（主佇列）。
    var onRxUpdate: ((RxUpdate) -> Void)?
    /// 發射監看的頻譜列（主佇列）。
    var onMonitorRows: (([[Float]]) -> Void)?

    /// 輸出佇列要放得下開頭的靜音、一整張，再加上提早排進去的下一張；照最長的模式算，至少 14 秒。
    /// （和語音一起送的時候畫面是放慢的，每一張更長。）
    let output = AudioOutput(queueSeconds: max(14, 2 * (Modes.all.map { mode in
        let slow = Voice.available ? VoiceLayout.allCases.filter { $0.supports(mode) }.map(\.slowFactor).max() ?? 1 : 1
        return mode.pictureSeconds(groups: 11) * slow
    }.max() ?? 6) + 2))
    /// 接收端自動解出的語音從這裡播；先累積一小段，讓喇叭能連續播放。
    let speaker: AudioOutput = {
        let speaker = AudioOutput(queueSeconds: 2)
        speaker.startLevel = Int(Voice.speakerStartSeconds * Double(NBTV.sampleRate))
        return speaker
    }()
    let rxSignalRecording = SignalRecording()
    private let input = AudioInput()
    private let coreQueue = DispatchQueue(label: "nbtv.core", qos: .userInitiated)
    private final class PicturePath {
        let receiver: CoreReceiver
        let layout: VoiceLayout?
        var lastHeader: (end: Int, mode: Int, offsetHz: Double)?

        init(layout: VoiceLayout?) {
            self.layout = layout
            receiver = RadioEngine.makeReceiver()
            if layout == .standard { receiver.setReceiveFamily(.fm) }
            receiver.setDuplex(layout)
        }

        var scale: Double { layout?.slowFactor ?? 1 }
    }

    // 短波與 FM 窄版面共用 1.8 倍的畫面。RADE V2 與 NORA V2 共用影像接收機。
    private let picturePaths = [PicturePath(layout: nil), PicturePath(layout: .standard), PicturePath(layout: .narrow)]
    private var receiveMode = ReceiveMode.automatic
    private lazy var voiceReceiver = VoiceReceiver(mode: receiveMode)
    private(set) var receptionRevision = 0  // main queue
    private var activeRevision = 0          // coreQueue
    private var pictureOrigin = 0           // RF input samples when the picture receivers were reset

    func setReceiveMode(_ mode: ReceiveMode) {
        receptionRevision += 1
        let revision = receptionRevision
        coreQueue.async {
            self.activeRevision = revision
            guard mode != self.receiveMode else { return }
            // 自動與影像之間切換也能收完正在解的圖片。只有從純語音回來才有音訊缺口。
            if self.receiveMode.fixedVoice != nil && mode.fixedVoice == nil { self.resetPictures() }
            if mode.fixedVoice != nil { self.voiceSNR = VoiceSNRHistory() }
            self.receiveMode = mode
            self.voiceReceiver = VoiceReceiver(mode: mode)
            self.speechArchive?.endOfSpeech()
            self.pending = RxUpdate()
        }
    }
    private struct SeenHeader {
        let sample: Int
        let rate: Double
        let mode: Int
        let sequence: Int
        let callsign: String
    }
    private var recentHeaders: [SeenHeader] = []
    private let spectrum = CoreSpectrum()
    /// 開始接收了幾次（主執行緒上讀寫）。
    private(set) var generation = 0
    // 以下只在 coreQueue 上讀寫
    private var receiving = false
    private var activeGeneration = 0
    private var inputSamples = 0
    private var inputEpoch = Date()
    private var inputSession = UUID()
    private var speechArchive: ReceivedSpeechArchive?
    private var voiceSNR = VoiceSNRHistory()
    private var pending = RxUpdate()          // 還沒交給介面的更新
    private var lastDelivery: UInt64 = 0      // 上次交給介面的時間（DispatchTime 的奈秒）
    private var rxTap: DebugTap.Stream?       // 除錯用：交給接收機的取樣原樣記到檔案（見 DebugTap）
    private var tapSynced = false             // 上一次記到紀錄檔的同步狀態
    private var recordingMode = false         // 現在交進來的是錄音檔（見 beginRecording）：解出來的語音不排到喇叭
    /// 音訊每 20 毫秒進來一段，但介面不需要更新得那麼勤（整個視窗重排一次並不便宜）：
    /// 攢到這麼久才交一次；解出新的一幀時立刻交。
    private static let deliveryInterval: UInt64 = 80_000_000

    init() {
        input.onSamples = { [weak self] samples in
            guard let self else { return }
            self.rxSignalRecording.push(samples)
            let received = DispatchTime.now()
            self.coreQueue.async { self.process(samples, received: received) }
        }
    }

    var isReceiving: Bool { input.isRunning }

    /// app 接收用的接收機：一律把最近幾幀合起來解（畫面沒變的地方合併前面幾張，訊號弱時比較清楚也比較穩定；
    /// 對方不必配合，畫面有變的地方不受影響）。這原本是設定裡的一個選項，後來固定開著。
    static func makeReceiver() -> CoreReceiver {
        let receiver = CoreReceiver()
        receiver.searchAllFamilies()
        receiver.setMerging(true)
        return receiver
    }

    private func resetPictures() {
        pictureOrigin = inputSamples
        for path in picturePaths {
            path.receiver.reset()
            path.lastHeader = nil
        }
        recentHeaders.removeAll(keepingCapacity: true)
    }

    private func resetReception(keepAllSpeech: Bool = false) {
        inputSamples = 0
        inputEpoch = Date()
        inputSession = UUID()
        resetPictures()
        voiceReceiver?.reset()
        speechArchive = voiceReceiver == nil ? nil : ReceivedSpeechArchive(keepAll: keepAllSpeech)
        voiceSNR = VoiceSNRHistory()
    }

    /// 從指定的輸入裝置開始接收；接收機會先清成初始狀態。
    /// deviceID 是 nil 時不開任何裝置（測試用：收到的音訊由 debugReceive 給）。
    func startReceiving(deviceID: AudioDeviceID?) throws {
        generation += 1
        let current = generation
        coreQueue.sync {
            resetReception()
            spectrum.reset()
            pending = RxUpdate()
            activeGeneration = current
            receiving = true
            recordingMode = false
            rxTap?.close()
            rxTap = DebugTap.Stream(kind: "rx")
            tapSynced = false
        }
        guard let deviceID else { return }
        do {
            try input.start(deviceID: deviceID)
        } catch {
            coreQueue.sync { receiving = false }
            throw error
        }
    }

    /// 換喇叭時避免和 processVoice 同時操作播放佇列。nil 停播，接收和錄音照常。
    func setSpeaker(deviceID: AudioDeviceID?) throws {
        try coreQueue.sync {
            if let deviceID { try speaker.start(deviceID: deviceID) }
            else { speaker.stop() }
        }
    }

    /// 測試用：當成輸入裝置收到了這一段音訊（處理完才回來）。
    func debugReceive(_ samples: [Float]) {
        rxSignalRecording.push(samples)
        coreQueue.sync { process(samples) }
    }

    func stopReceiving() {
        input.stop()
        rxSignalRecording.endStream()
        coreQueue.sync {
            speaker.stop()
            receiving = false
            recordingMode = false
            speechArchive = nil
            rxTap?.close()
            rxTap = nil
        }
    }

    // MARK: 解錄音檔

    /// 開始解一個錄音檔：關掉輸入裝置與喇叭，接收機清成初始狀態、搜尋全部的模式（使用者不必先選對短波或 FM）。
    /// epoch：錄音檔開頭的時刻，收到的畫面的時間從這裡算。音訊由 pushRecording 一段一段交進來。
    /// 回傳這一次的編號（交給 pushRecording、finishRecording）、收到的畫面會帶的 rxSession，以及語音會解到哪裡
    /// （沒有收語音時是 nil；這一次結束、不再有人寫入之後才可以讀）。
    func beginRecording(epoch: Date) -> (generation: Int, session: UUID, voice: ReceivedSpeechArchive?) {
        input.stop()
        rxSignalRecording.endStream()
        generation += 1
        let current = generation
        return coreQueue.sync {
            speaker.stop()
            resetReception(keepAllSpeech: true)
            inputEpoch = epoch
            spectrum.reset()
            pending = RxUpdate()
            activeGeneration = current
            receiving = true
            recordingMode = true
            rxTap?.close()
            rxTap = nil
            tapSynced = false
            return (current, inputSession, speechArchive)
        }
    }

    /// 交一段錄音檔的音訊（48 kHz 單聲道），處理完才回來。不可以在主執行緒上呼叫（會等解碼）。
    /// 這一次已經被別的事取代（開始發射、重新開始接收）時回傳 false。
    func pushRecording(_ samples: [Float], generation: Int) -> Bool {
        coreQueue.sync {
            guard receiving, recordingMode, activeGeneration == generation else { return false }
            process(samples)
            return true
        }
    }

    /// 錄音檔讀完了（或停了）：接收機留著的那一幀交出來，最後的更新立刻交給介面，這一次就結束了（之後要再開始接收）。
    /// 這一次已經被取代時什麼都不做。
    func finishRecording(generation: Int) {
        coreQueue.sync {
            guard receiving, recordingMode, activeGeneration == generation else { return }
            if receiveMode.fixedVoice == nil {
                for path in picturePaths { path.receiver.finish() }
                receivePictures(heardVoice: voiceReceiver?.status.synced == true)
            }
            deliver(force: true)
            receiving = false
            recordingMode = false
            speechArchive = nil
        }
    }

    /// 發射時把送出的音訊交給頻譜分析，瀑布圖顯示送出的訊號。
    func monitor(_ samples: [Float]) {
        coreQueue.async { [self] in
            spectrum.push(samples)
            var rows: [[Float]] = []
            while let row = spectrum.poll() { rows.append(row) }
            if !rows.isEmpty { DispatchQueue.main.async { self.onMonitorRows?(rows) } }
        }
    }

    func resetSpectrum() {
        coreQueue.sync { spectrum.reset() }
    }

    /// 影像模式只把自動跟隨選中的一路交給喇叭、錄音和訊雜比統計。
    private func processVoice(_ samples: [Float]) -> Bool {
        guard let voiceReceiver else { return false }
        var heardVoice = voiceReceiver.status.synced
        let quantum = NBTV.sampleRate / 50
        for start in stride(from: 0, to: samples.count, by: quantum) {
            let end = min(start + quantum, samples.count)
            let block = start == 0 && end == samples.count ? samples : Array(samples[start..<end])
            let wasSplitNora = voiceReceiver.monitoredVoice == .splitNoraV2
            let speech = voiceReceiver.process(block)
            let status = voiceReceiver.status
            let radioEnd = inputSamples - samples.count + end
            pending.monitoredVoice = voiceReceiver.monitoredVoice
            // 介面每 80 ms 才收一次更新。結束標記解除同步前就複製呼號與這一批語音的訊雜比。
            if !recordingMode, receiveMode != .image {
                if !status.synced, let final = voiceReceiver.finalHamDVSpot(at: pending.inputTime) {
                    pending.hamDVSpot = final
                } else if status.synced, !speech.isEmpty, status.snrDb.isFinite {
                    if let pure = receiveMode.fixedVoice ?? pending.monitoredVoice?.pureLayout {
                        pending.hamDVSpot = .init(layout: pure, callsign: voiceReceiver.heardCallsign,
                                                  snr: status.snrDb, inputTime: pending.inputTime)
                    } else {
                        pending.hamDVSpot = nil
                    }
                }
            }
            if receiveMode.fixedVoice == nil, status.synced {
                // 固定影像和自動接收都採用已確認的分頻路徑。剛捕獲、尚未確定編解碼器時不猜成 RADE。
                let codec: VoiceSNRHistory.SplitCodec?
                switch pending.monitoredVoice {
                case .nbeeTV?: codec = .rade
                case .splitNoraV2?: codec = .nora
                default: codec = nil
                }
                voiceSNR.record(synced: true, snrDb: status.snrDb, samples: (radioEnd - block.count)..<radioEnd, codec: codec)
            }
            // 依 48 kHz 電台取樣時鐘補償數據機延遲。NORA V2 最後一批語音與結束標記
            // 一起出來，此時已解除同步，仍需沿用前一批的分頻延遲。
            let splitNora = pending.monitoredVoice == .splitNoraV2 || (!status.synced && wasSplitNora)
            let delayMS = splitNora ? 330 : 80
            speechArchive?.append(speech, endingAt: radioEnd - NBTV.sampleRate * delayMS / 1000)
            if !status.synced { speechArchive?.endOfSpeech() }
            if !recordingMode, !speech.isEmpty, speaker.isRunning, speaker.queuedSamples < Int(Voice.speakerLimitSeconds * Double(NBTV.sampleRate)) {
                speaker.enqueue(speech)
            }
            heardVoice = heardVoice || status.synced
            pending.voiceSynced = status.synced
            pending.voiceSnrDb = status.snrDb
        }
        pending.voiceTuning = nil
        if !recordingMode, receiveMode != .voiceV1, pending.monitoredVoice?.pureLayout != .voiceOnlyV1 {
            pending.voiceTuning = VoiceTuning(voiceReceiver.tuning, synced: pending.voiceSynced == true)
        }
        return heardVoice
    }

    private func receivePictures(heardVoice: Bool) {
        for path in picturePaths {
            while var frame = path.receiver.pollFrame() {
                // A return from voice-only starts a fresh picture receiver on the same RF/recording clock.
                let scale = path.scale * Double(NBTV.sampleRate) / Double(NBTV_DUPLEX_PICTURE_RATE)
                let origin = Int64((Double(pictureOrigin) / scale).rounded())
                frame.startSample += origin
                frame.pictureStartSample += origin
                frame.airtimeFactor = path.scale
                frame.offsetHz /= path.scale
                let start = Int((Double(frame.startSample) * scale).rounded())
                let frameSamples = Modes.find(frame.modeID)?.frameSamples ?? 0
                let end = Int((Double(frame.startSample + Int64(frameSamples)) * scale).rounded())
                // 分頻影像暫停或恢復時，原速接收機可能把語音和下一組影像誤認成另一幀。
                // 只排除大半幀都與語音同步重疊的無標頭原速畫面，分頻及有效標頭照收。
                if path.layout == nil, frame.decoded, !frame.headerOK, start < end,
                   voiceSNR.syncedForMajority(of: start..<end) { continue }
                if frame.headerOK {
                    // Retransmissions and progressive groups are distinct pictures on air.
                    // Collapse only the same header at the same onset on another clock.
                    if recentHeaders.contains(where: {
                        $0.rate != path.scale && $0.mode == frame.modeID && $0.sequence == frame.sequence
                            && $0.callsign == frame.callsign && abs(start - $0.sample) < NBTV.sampleRate / 4
                    }) { continue }
                    recentHeaders.append(SeenHeader(sample: start, rate: path.scale, mode: frame.modeID,
                                                    sequence: frame.sequence, callsign: frame.callsign))
                    if end >= (path.lastHeader?.end ?? Int.min) { path.lastHeader = (end, frame.modeID, frame.offsetHz) }
                }
                record(frame, withSpeech: path.layout != nil)
            }
        }
        recentHeaders.removeAll { inputSamples - $0.sample > 20 * NBTV.sampleRate }

        // Just after a verified group, its last few symbols or noise can briefly
        // appear to be a different mode. A newer valid header wins immediately.
        let newest = picturePaths.max { ($0.lastHeader?.end ?? Int.min) < ($1.lastHeader?.end ?? Int.min) }
        let hold = newest?.lastHeader.map { inputSamples - $0.end <= NBTV.sampleRate * 3 / 2 } ?? false
        var bestScore = -1.0
        pending.synced = false
        pending.snrValid = false
        pending.modeID = -1
        var inputLevel = -120.0
        for path in picturePaths {
            let status = path.receiver.status()
            if path.layout == nil { inputLevel = Double(status.input_level_db) }
            guard status.synced != 0 else { continue }
            let offset = Double(status.freq_offset_hz) / path.scale
            if hold, let header = newest?.lastHeader,
               path !== newest || Int(status.mode_id) != header.mode || abs(offset - header.offsetHz) > 30 { continue }
            let recent = path.lastHeader.map { inputSamples - $0.end < 8 * NBTV.sampleRate } ?? false
            if path.layout == nil, heardVoice, !recent { continue }
            let progress = Double(status.frame_symbols_done) / Double(max(1, status.frame_symbols_total))
            let score = (recent ? 2.0 : 0) + (status.snr_valid != 0 ? 1.0 : 0) + progress
            if score > bestScore {
                bestScore = score
                pending.take(status)
                pending.offsetHz = offset
            }
        }
        pending.inputLevelDb = inputLevel
    }

    private func record(_ received: DecodedFrame, withSpeech: Bool) {
        var frame = received
        if let mode = Modes.find(frame.modeID), frame.decoded || (frame.headerOK && !frame.callsign.isEmpty) {
            let start = Double(frame.pictureStartSample) / Double(NBTV_DUPLEX_PICTURE_RATE) * frame.airtimeFactor
            if frame.decoded {
                frame.airStart = inputEpoch.addingTimeInterval(start)
                frame.rxSession = inputSession
            }
            if withSpeech {
                if frame.decoded, let speechArchive {
                    let duration = mode.pictureSeconds(groups: frame.hqGroups) * frame.airtimeFactor
                    frame.receivedSpeech = speechArchive.window(startSeconds: start,
                        seconds: duration + AppModel.sequenceGapSeconds)
                }
                // For HQ, the start belongs to the entire picture but the end belongs
                // to this particular group, even if a later group hasn't arrived yet.
                let scale = Double(NBTV.sampleRate) * frame.airtimeFactor / Double(NBTV_DUPLEX_PICTURE_RATE)
                let first = Int((Double(frame.pictureStartSample) * scale).rounded())
                let end = Int((Double(frame.startSample + Int64(mode.frameSamples)) * scale).rounded())
                if first < end {
                    frame.noraV2SnrDb = voiceSNR.average(in: first..<end, codec: .nora)
                    if frame.noraV2SnrDb == nil { frame.radeV2SnrDb = voiceSNR.average(in: first..<end) }
                }
            }
        }
        pending.frames.append(frame)
    }

    private func process(_ samples: [Float], received: DispatchTime = .now()) {
        guard receiving else { return }
        pending.inputTime = received
        inputSamples += samples.count
        speechArchive?.advance(to: inputSamples)
        rxTap?.write(samples)
        spectrum.push(samples)
        let heardVoice = processVoice(samples)
        if receiveMode.fixedVoice != nil {
            let energy = samples.reduce(0.0) { $1.isFinite ? $0 + Double($1) * Double($1) : $0 }
            pending.inputLevelDb = 10 * log10(max(1e-12, energy / Double(max(1, samples.count))))
        } else {
            for path in picturePaths { path.receiver.push(samples) }
            receivePictures(heardVoice: heardVoice)
        }
        voiceSNR.trim(at: inputSamples)
        if pending.synced != tapSynced {
            tapSynced = pending.synced
            DebugTap.log(tapSynced ? String(format: "接收：同步到模式 %d，頻偏 %+.1f Hz，輸入 %.1f dB", pending.modeID, pending.offsetHz, pending.inputLevelDb)
                                   : String(format: "接收：失去同步，輸入 %.1f dB", pending.inputLevelDb))
        }
        while let row = spectrum.poll() { pending.spectrumRows.append(row) }
        deliver(force: false)
    }

    /// 攢著的更新交給介面：有新的幀、或距離上一次夠久了才交（force 一律交）。在 coreQueue 上呼叫。
    private func deliver(force: Bool) {
        let now = DispatchTime.now().uptimeNanoseconds
        guard force || !pending.frames.isEmpty || now - lastDelivery >= RadioEngine.deliveryInterval else { return }
        lastDelivery = now
        var update = pending
        update.generation = activeGeneration
        update.receptionRevision = activeRevision
        update.recording = recordingMode
        pending = RxUpdate()
        DispatchQueue.main.async { self.onRxUpdate?(update) }
    }
}
