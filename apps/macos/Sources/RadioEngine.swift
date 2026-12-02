// 音訊裝置與核心之間的橋樑。核心的接收機與頻譜分析都只在 coreQueue 這條序列佇列上使用，
// 不在即時音訊執行緒、也不在主執行緒上做解調（一幀結束時 nbtv_rx_push 可能花幾十毫秒）。
import CNBTV
import CoreAudio
import Foundation

/// 接收端的一次更新，在主佇列上交給介面。
struct RxUpdate {
    /// 第幾次開始接收的結果。重新開始接收（換裝置、發射結束）之後，先前那一次晚到的更新要丟掉。
    var generation = 0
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
    /// 「同時送語音」開著時：語音那一路目前有沒有同步、訊雜比的估計。沒開著時是 nil
    var voiceSynced: Bool?
    var voiceSnrDb = 0.0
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
    /// 「同時送語音」開著時，解出來的語音從這裡播。語音是一小段一小段解出來的，先墊一點才開始播。
    let speaker: AudioOutput = {
        let speaker = AudioOutput(queueSeconds: 2)
        speaker.startLevel = Int(Voice.speakerStartSeconds * Double(NBTV.sampleRate))
        return speaker
    }()
    private let input = AudioInput()
    private let coreQueue = DispatchQueue(label: "nbtv.core", qos: .userInitiated)
    private let receiver = RadioEngine.makeReceiver()
    private var receiveFamily: ReceiveFamily = .shortwave   // 主佇列上的選取狀態
    private var requestedVoiceLayout: VoiceLayout?
    private var compatibleVoiceLayout: VoiceLayout? {
        guard let layout = requestedVoiceLayout, layout.receiveFamily == receiveFamily else { return nil }
        return layout
    }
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
    private var pending = RxUpdate()          // 還沒交給介面的更新
    private var lastDelivery: UInt64 = 0      // 上次交給介面的時間（DispatchTime 的奈秒）
    // 「同時送語音」開著時（voiceLayout 不是 nil）：另一個接收機收合成訊號裡的畫面，語音那一路解出來排到喇叭。
    // 疊加的版面用不到另一個接收機：畫面沒有動過，上面那個平常的接收機就收到了
    private lazy var duplexReceiver = RadioEngine.makeReceiver()
    private var voiceReceiver: VoiceReceiver?
    private var voiceReceiverLayout: VoiceLayout?   // voiceReceiver 是照哪一種版面建立的
    private var voiceLayout: VoiceLayout?
    private var rxTap: DebugTap.Stream?       // 除錯用：交給接收機的取樣原樣記到檔案（見 DebugTap）
    private var tapSynced = false             // 上一次記到紀錄檔的同步狀態
    private var recordingMode = false         // 現在交進來的是錄音檔（見 beginRecording）：解出來的語音不排到喇叭
    /// 音訊每 20 毫秒進來一段，但介面不需要更新得那麼勤（整個視窗重排一次並不便宜）：
    /// 攢到這麼久才交一次；解出新的一幀時立刻交。
    private static let deliveryInterval: UInt64 = 80_000_000

    init() {
        input.onSamples = { [weak self] samples in
            guard let self else { return }
            self.coreQueue.async { self.process(samples) }
        }
    }

    var isReceiving: Bool { input.isRunning }

    /// app 接收用的接收機：一律把最近幾幀合起來解（畫面沒變的地方合併前面幾張，訊號弱時比較清楚也比較穩定；
    /// 對方不必配合，畫面有變的地方不受影響）。這原本是設定裡的一個選項，後來固定開著。
    static func makeReceiver(family: ReceiveFamily = .shortwave) -> CoreReceiver {
        let receiver = CoreReceiver()
        receiver.setReceiveFamily(family)
        receiver.setMerging(true)
        return receiver
    }

    /// 接收機跟著短波或 FM 類別，同類別內切換發射模式時保留同步。
    @discardableResult
    func setReceiveFamily(_ family: ReceiveFamily) -> Bool {
        let familyChanged = receiveFamily != family
        let previousLayout = compatibleVoiceLayout
        receiveFamily = family
        let layout = compatibleVoiceLayout
        guard familyChanged || previousLayout != layout else { return false }
        generation += 1
        let current = generation
        coreQueue.sync {
            if familyChanged { receiver.setReceiveFamily(family) }
            configureVoice(layout)
            pending = RxUpdate()
            activeGeneration = current
            tapSynced = false
        }
        return true
    }

    // 在 coreQueue 上操作。分頻接收機先還原畫面的頻帶與速度，再搜尋對應類別的導頻。
    // keepAllSpeech：解出來的語音整段留著（解錄音檔），不是只留最近幾頁
    private func configureVoice(_ layout: VoiceLayout?, keepAllSpeech: Bool = false) {
        voiceLayout = layout
        inputSamples = 0
        inputEpoch = Date()
        inputSession = UUID()
        speechArchive = layout == nil ? nil : ReceivedSpeechArchive(keepAll: keepAllSpeech)
        guard let layout else { return }
        if !layout.isOverlay {
            duplexReceiver.setReceiveFamily(layout.receiveFamily)
            duplexReceiver.setDuplex(layout)
        }
        if voiceReceiverLayout == layout, let voiceReceiver {
            voiceReceiver.reset()
        } else {
            voiceReceiver = VoiceReceiver(layout: layout)
            voiceReceiverLayout = layout
        }
    }

    /// 從指定的輸入裝置開始接收；接收機會先清成初始狀態。
    /// voice：「同時送語音」開著時是它的版面——除了平常的訊號，也收和語音一起送的那一種，語音排到喇叭（startSpeaker）。
    /// deviceID 是 nil 時不開任何裝置（測試用：收到的音訊由 debugReceive 給）。
    func startReceiving(deviceID: AudioDeviceID?, voice: VoiceLayout? = nil) throws {
        generation += 1
        let current = generation
        requestedVoiceLayout = voice
        let layout = compatibleVoiceLayout
        coreQueue.sync {
            receiver.reset()
            receiver.setReceiveFamily(receiveFamily)   // 解錄音檔時改成搜尋全部的模式，這裡改回來
            configureVoice(layout)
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

    /// 解出來的語音從這個裝置播。開不了時丟出錯誤：接收照常，只是聽不到語音。
    func startSpeaker(deviceID: AudioDeviceID) throws { try speaker.start(deviceID: deviceID) }

    /// 測試用：當成輸入裝置收到了這一段音訊（處理完才回來）。
    func debugReceive(_ samples: [Float]) {
        coreQueue.sync { process(samples) }
    }

    func stopReceiving() {
        input.stop()
        speaker.stop()
        coreQueue.sync {
            receiving = false
            recordingMode = false
            speechArchive = nil
            rxTap?.close()
            rxTap = nil
        }
    }

    // MARK: 解錄音檔

    /// 開始解一個錄音檔：關掉輸入裝置與喇叭，接收機清成初始狀態、搜尋全部的模式（使用者不必先選對短波或 FM）。
    /// voice：「同時送語音」的版面，也收和語音一起送的那一種、解出語音（整段留著，見 finishRecording）；沒開是 nil。
    /// epoch：錄音檔開頭的時刻，收到的畫面的時間從這裡算。音訊由 pushRecording 一段一段交進來。
    /// 回傳這一次的編號（交給 pushRecording、finishRecording）、收到的畫面會帶的 rxSession，以及語音會解到哪裡
    /// （沒有收語音時是 nil；這一次結束、不再有人寫入之後才可以讀）。
    func beginRecording(voice: VoiceLayout?, epoch: Date) -> (generation: Int, session: UUID, voice: ReceivedSpeechArchive?) {
        input.stop()
        speaker.stop()
        generation += 1
        let current = generation
        return coreQueue.sync {
            receiver.reset()
            receiver.searchAllFamilies()
            configureVoice(voice, keepAllSpeech: true)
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
            receiver.finish()
            while let frame = receiver.pollFrame() { record(frame, withSpeech: voiceLayout?.isOverlay == true) }
            if let layout = voiceLayout, !layout.isOverlay {
                duplexReceiver.finish()
                while var frame = duplexReceiver.pollFrame() {
                    frame.airtimeFactor = layout.slowFactor
                    frame.offsetHz /= layout.slowFactor
                    record(frame, withSpeech: true)
                }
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

    /// 「同時送語音」開著時：同一段音訊也交給收合成訊號的那個接收機，語音那一路解出來排到喇叭。
    private func processVoice(_ samples: [Float], layout: VoiceLayout, plainDecoded: Bool) {
        var duplexStatus = nbtv_rx_status()
        var lastDuplexFrame: DecodedFrame?
        if !layout.isOverlay {
            duplexReceiver.push(samples)
            duplexStatus = duplexReceiver.status()
            while var frame = duplexReceiver.pollFrame() {
                frame.airtimeFactor = layout.slowFactor
                frame.offsetHz /= layout.slowFactor
                lastDuplexFrame = frame
                DebugTap.log("接收（和語音一起送的）：收到一幀，模式 \(frame.modeID)，\(frame.decoded ? "解碼成功" : "沒有畫面")，序號 \(frame.sequence)")
                record(frame, withSpeech: true)
            }
        }
        var voiceSynced = false
        var everVoiceSynced = voiceReceiver?.status.synced ?? false
        if let voiceReceiver {
            // Physical input normally arrives every 20 ms. Use the same timing for queued
            // input and fast WAV replays, including periods with no decoded speech.
            let quantum = NBTV.sampleRate / 50
            if samples.count <= quantum {
                receiveSpeech(voiceReceiver, samples, end: inputSamples, layout: layout)
                everVoiceSynced = everVoiceSynced || voiceReceiver.status.synced
            } else {
                for i in stride(from: 0, to: samples.count, by: quantum) {
                    let end = min(i + quantum, samples.count)
                    receiveSpeech(voiceReceiver, Array(samples[i..<end]), end: inputSamples - samples.count + end, layout: layout)
                    everVoiceSynced = everVoiceSynced || voiceReceiver.status.synced
                }
            }
            let voice = voiceReceiver.status
            voiceSynced = voice.synced
            pending.voiceSynced = voice.synced
            pending.voiceSnrDb = voice.snrDb
        }
        if !layout.isOverlay {
            if !plainDecoded, everVoiceSynced || lastDuplexFrame?.decoded == true {
                receiver.reset()
            }
            if duplexStatus.synced != 0 {
                // 對方是和語音一起送的：同步、模式、進度看這個接收機的；輸入音量還是看整段音訊的
                let level = pending.inputLevelDb
                pending.take(duplexStatus)
                pending.offsetHz /= layout.slowFactor
                pending.inputLevelDb = level
            } else if !plainDecoded, lastDuplexFrame != nil || everVoiceSynced || voiceSynced {
                // 分頻剛交出畫面或語音通道已鎖定時，抑制原速接收機對複合波形的假同步與假頻偏。
                pending.synced = false
                pending.modeID = lastDuplexFrame?.modeID ?? -1
                pending.snrValid = lastDuplexFrame != nil
                pending.snrDb = lastDuplexFrame?.snrDb ?? 0
                pending.offsetHz = lastDuplexFrame?.offsetHz ?? 0
                pending.symbolsDone = 0
                pending.symbolsTotal = 0
            }
        }
    }

    private func receiveSpeech(_ voiceReceiver: VoiceReceiver, _ block: [Float], end: Int, layout: VoiceLayout) {
        let speech = voiceReceiver.process(block)
        // Nominal RADE speech delay, measured against the RF waveform with 20 ms input blocks.
        let delay = NBTV.sampleRate * (layout.codec == NBTV_VOICE_RADE_V1 ? 120 : 80) / 1000
        speechArchive?.append(speech, endingAt: end - delay)
        if !voiceReceiver.status.synced { speechArchive?.endOfSpeech() }
        // 喇叭那邊積太多（兩邊音效卡的快慢不同）就先不排，聲音才不會愈來愈晚。
        // 錄音檔解得比實際的時間快得多，不排到喇叭（整段留在 speechArchive 裡，解完可以存成檔案）
        if !recordingMode, !speech.isEmpty, speaker.isRunning, speaker.queuedSamples < Int(Voice.speakerLimitSeconds * Double(NBTV.sampleRate)) {
            speaker.enqueue(speech)
        }
    }

    private func record(_ received: DecodedFrame, withSpeech: Bool) {
        var frame = received
        if frame.decoded, let mode = Modes.find(frame.modeID) {
            let start = Double(frame.pictureStartSample) / Double(NBTV_DUPLEX_PICTURE_RATE) * frame.airtimeFactor
            frame.airStart = inputEpoch.addingTimeInterval(start)
            frame.rxSession = inputSession
            if withSpeech, let speechArchive {
                let duration = mode.pictureSeconds(groups: frame.hqGroups) * frame.airtimeFactor
                frame.receivedSpeech = speechArchive.window(startSeconds: start,
                    seconds: duration + AppModel.sequenceGapSeconds)
            }
        }
        pending.frames.append(frame)
    }

    private func process(_ samples: [Float]) {
        guard receiving else { return }
        inputSamples += samples.count
        speechArchive?.advance(to: inputSamples)
        rxTap?.write(samples)
        receiver.push(samples)
        spectrum.push(samples)
        pending.take(receiver.status())
        var plainDecoded = false
        while let frame = receiver.pollFrame() {
            plainDecoded = plainDecoded || frame.decoded
            DebugTap.log("接收：收到一幀，模式 \(frame.modeID)，\(frame.decoded ? "解碼成功" : (frame.modelMissing ? "模型不符，沒有畫面" : "沒解出來"))，標頭\(frame.headerOK ? "正確" : "錯誤")，序號 \(frame.sequence)")
            record(frame, withSpeech: voiceLayout?.isOverlay == true)
        }
        if let voiceLayout { processVoice(samples, layout: voiceLayout, plainDecoded: plainDecoded) }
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
        update.recording = recordingMode
        pending = RxUpdate()
        DispatchQueue.main.async { self.onRxUpdate?(update) }
    }
}
