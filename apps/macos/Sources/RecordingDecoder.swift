// 解錄音檔：把錄下來的空中訊號（電台 SD 卡裡的錄音、網路 SDR 錄的 WAV…）當成收到的音訊，交給平常接收用的那一套
// （RadioEngine.beginRecording／pushRecording／finishRecording）。流程與介面見 AppModel 的「解錄音檔」。
import AVFoundation
import Foundation
import UniformTypeIdentifiers

/// 一個錄音檔：讀成 48 kHz 單聲道，一段一段交出來。系統讀得了的聲音檔都可以（WAV、AIFF、CAF、M4A、MP3、FLAC…），
/// 取樣率、聲道數、位元數不拘（立體聲的兩個聲道合成一個）。只在一條佇列上使用。
final class RecordingReader {
    /// 這個檔案是不是聲音檔。只看副檔名對應到的類型，不開檔。
    static func isRecording(_ url: URL) -> Bool {
        guard let type = UTType(filenameExtension: url.pathExtension) else { return false }
        return type.conforms(to: .audio)
    }

    /// 使用者選的（或拖進來的）東西 → 要解的錄音檔，照順序排好。選到的資料夾換成它裡面的聲音檔
    /// （只看那一層，隱藏的不算）；不是聲音檔的略過；同一個檔案只算一次。順序照檔名，數字照大小排（和 Finder 一樣）。
    static func files(from selection: [URL]) -> [URL] {
        let manager = FileManager.default
        var found: [URL] = []
        for url in selection {
            var isDirectory: ObjCBool = false
            guard manager.fileExists(atPath: url.path, isDirectory: &isDirectory) else { continue }
            if isDirectory.boolValue {
                let children = (try? manager.contentsOfDirectory(at: url, includingPropertiesForKeys: [.isDirectoryKey],
                                                                 options: [.skipsHiddenFiles])) ?? []
                found += children.filter { isRecording($0) && (try? $0.resourceValues(forKeys: [.isDirectoryKey]))?.isDirectory != true }
            } else if isRecording(url) {
                found.append(url)
            }
        }
        var seen = Set<String>()
        return found.map(\.standardizedFileURL)
            .filter { seen.insert($0.path).inserted }
            .sorted { $0.path.localizedStandardCompare($1.path) == .orderedAscending }
    }

    /// 檔名裡記著的錄音開始時刻：電台 SD 卡的「20261127_113349.wav」（年月日_時分秒，當地時間），
    /// 或網路 SDR（KiwiSDR）的「…_2026-11-25T12_48_26Z_…」（UTC）。檔名裡沒有（或不是合理的日期）時是 nil。
    static func startTime(fromName name: String) -> Date? {
        func match(_ pattern: String) -> [Int]? {
            guard let regex = try? NSRegularExpression(pattern: pattern),
                  let found = regex.firstMatch(in: name, range: NSRange(name.startIndex..., in: name)) else { return nil }
            return (1..<found.numberOfRanges).compactMap { Range(found.range(at: $0), in: name).flatMap { Int(name[$0]) } }
        }
        func date(_ v: [Int], _ zone: TimeZone) -> Date? {
            guard v.count == 6, (2000...2099).contains(v[0]), (1...12).contains(v[1]), (1...31).contains(v[2]),
                  (0...23).contains(v[3]), (0...59).contains(v[4]), (0...59).contains(v[5]) else { return nil }
            var calendar = Calendar(identifier: .gregorian)
            calendar.timeZone = zone
            let parts = DateComponents(year: v[0], month: v[1], day: v[2], hour: v[3], minute: v[4], second: v[5])
            guard let date = calendar.date(from: parts), calendar.component(.day, from: date) == v[2] else { return nil }   // 2 月 30 日這種不算
            return date
        }
        if let v = match(#"(\d{4})-(\d{2})-(\d{2})T(\d{2})[_:](\d{2})[_:](\d{2})Z"#), let utc = TimeZone(identifier: "UTC") { return date(v, utc) }
        if let v = match(#"(?<!\d)(\d{4})(\d{2})(\d{2})[_-](\d{2})(\d{2})(\d{2})(?!\d)"#) { return date(v, .current) }
        return nil
    }

    let url: URL
    /// 錄音的長度（秒）、原本的取樣率與聲道數
    let duration: Double
    let sampleRate: Double
    let channels: Int
    private let file: AVAudioFile
    private let converter: AVAudioConverter
    private let output: AVAudioFormat
    private let chunk: AVAudioFrameCount
    private var ended = false

    /// 測試用：每次開檔之前先呼叫（在開檔的那條佇列上）。可以在裡面等，用來做出「開檔卡在系統裡回不來」的情形。平常是 nil。
    static var debugBeforeOpen: ((URL) -> Void)?

    /// 可能要一點時間（檔案在網路磁碟上時更久），不要在主執行緒上呼叫。
    init(url: URL) throws {
        self.url = url
        // 只開一般的檔案：名字像聲音檔的具名管線，系統開檔那一步會一直等（等另一頭有人寫），不會回報錯誤
        var info = stat()
        guard stat(url.path, &info) == 0, info.st_mode & S_IFMT == S_IFREG else {
            throw NSError(domain: "NBTV.recording", code: 1, userInfo: [NSLocalizedDescriptionKey: L("讀不懂這個檔案裡的聲音")])
        }
        file = try AVAudioFile(forReading: url)   // 讀出來是 32 位元浮點、各聲道分開
        let format = file.processingFormat
        sampleRate = format.sampleRate
        channels = Int(format.channelCount)
        duration = format.sampleRate > 0 ? Double(file.length) / format.sampleRate : 0
        guard format.sampleRate > 0, file.length > 0,
              let output = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: Double(NBTV.sampleRate), channels: 1, interleaved: false),
              let converter = AVAudioConverter(from: format, to: output) else {
            throw NSError(domain: "NBTV.recording", code: 1, userInfo: [NSLocalizedDescriptionKey: L("讀不懂這個檔案裡的聲音")])
        }
        converter.downmix = true   // 立體聲：兩個聲道合起來（不設的話只取第一個聲道）
        converter.sampleRateConverterQuality = AVAudioQuality.max.rawValue
        self.output = output
        self.converter = converter
        chunk = AVAudioFrameCount(max(1024, (format.sampleRate / 4).rounded()))   // 一次讀 0.25 秒
    }

    /// 讀到哪裡了（0–1）
    var progress: Double { file.length > 0 ? min(1, Double(file.framePosition) / Double(file.length)) : 1 }

    /// 下一段音訊（48 kHz 單聲道）；讀完了回傳 nil。
    func next() throws -> [Float]? {
        guard !ended else { return nil }
        guard let input = AVAudioPCMBuffer(pcmFormat: file.processingFormat, frameCapacity: chunk) else { return nil }
        if file.framePosition < file.length { try file.read(into: input, frameCount: chunk) }
        // 讀完了：告訴轉換器到此為止，它把濾波器裡剩下的那一小段吐出來
        let atEnd = input.frameLength == 0
        let capacity = AVAudioFrameCount((Double(input.frameLength) * output.sampleRate / file.processingFormat.sampleRate).rounded(.up)) + 4096
        guard let converted = AVAudioPCMBuffer(pcmFormat: output, frameCapacity: capacity) else { return nil }
        var supplied = false
        var error: NSError?
        converter.convert(to: converted, error: &error) { _, status in
            if atEnd {
                status.pointee = .endOfStream
                return nil
            }
            if supplied {
                status.pointee = .noDataNow
                return nil
            }
            supplied = true
            status.pointee = .haveData
            return input
        }
        if let error { throw error }
        if atEnd { ended = true }
        return Array(UnsafeBufferPointer(start: converted.floatChannelData![0], count: Int(converted.frameLength)))
    }
}

/// 讀檔的那條佇列看的「停下來」旗號（主執行緒設、佇列讀）。
final class RecordingStopFlag {
    private let lock = NSLock()
    private var value = false
    var isSet: Bool {
        lock.lock()
        defer { lock.unlock() }
        return value
    }
    func set() {
        lock.lock()
        value = true
        lock.unlock()
    }
}

/// 解錄音檔的進度與結果（給介面顯示；見 AppModel.decodeRecordings）。
struct RecordingDecode {
    /// 一個錄音檔解出來的東西
    struct Result {
        let name: String
        /// 錄音的長度（秒）
        var seconds = 0.0
        /// 進了「最近收到」的畫面張數
        var pictures = 0
        /// 解出來的語音（有收語音、而且真的解出來時才有）；存成 WAV 見 ReceivedSpeechArchive.writeWAV
        var voice: ReceivedSpeechArchive?
        /// 讀不了這個檔案、或讀到一半出錯的原因
        var error: String?
        var voiceSeconds: Double { Double(voice?.spokenSamples ?? 0) / Double(ReceivedSpeechWindow.sampleRate) }
    }

    /// 還沒開始解的
    var pending: [URL]
    /// 正在解的那一個的檔名；全部解完（或停了）之後是 nil
    var current: String?
    /// 正在解的是第幾個（1 起算）、一共幾個
    var number = 0
    var total: Int
    /// 正在解的那一個解到哪裡（0–1）
    var progress = 0.0
    var results: [Result] = []
    /// 停下來的原因（按了停止、定時發射開始）；照常解完是 nil
    var stopped: String?

    var running: Bool { current != nil }
    var pictures: Int { results.reduce(0) { $0 + $1.pictures } }
    var voiceSeconds: Double { results.reduce(0) { $0 + $1.voiceSeconds } }
    var voices: [Result] { results.filter { $0.voice != nil } }
}
