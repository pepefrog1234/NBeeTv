// Decoded RADE voice is band-limited to 8 kHz. Keep 16 kHz mono PCM on the
// radio input clock, independent of the speaker queue and the UI refresh rate.
import Darwin
import Foundation

// Remove the private spool on normal exit even if SwiftUI still owns history views.
private enum SpeechScratch {
    static let folder = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-voice-" + UUID().uuidString, isDirectory: true)
    static let ready: Result<Void, Error> = Result {
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
        atexit { try? FileManager.default.removeItem(at: SpeechScratch.folder) }
    }
}

private final class SpeechPage {
    static let length = 30 * ReceivedSpeechWindow.sampleRate
    let start: Int
    private let url = SpeechScratch.folder.appendingPathComponent("\(UUID().uuidString).pcm")
    private let lock = NSLock()
    private var coverage: [Range<Int>] = []
    private var writeError: Error?

    init(index: Int) { start = index * Self.length }
    deinit { try? FileManager.default.removeItem(at: url) }

    func write(_ samples: ArraySlice<Int16>, at offset: Int) {
        lock.lock()
        defer { lock.unlock() }
        let interval = offset..<(offset + samples.count)
        if let last = coverage.last, last.upperBound >= offset {
            coverage[coverage.count - 1] = min(last.lowerBound, offset)..<max(last.upperBound, interval.upperBound)
        } else {
            coverage.append(interval)
        }
        guard writeError == nil else { return }
        do {
            try SpeechScratch.ready.get()
            let fd = open(url.path, O_WRONLY | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR)
            guard fd >= 0 else { throw Self.fileError() }
            defer { close(fd) }
            try samples.withUnsafeBytes { buffer in
                var written = 0
                while written < buffer.count {
                    let n = pwrite(fd, buffer.baseAddress!.advanced(by: written), buffer.count - written,
                                   off_t(offset * 2 + written))
                    if n < 0 && errno == EINTR { continue }
                    guard n > 0 else { throw Self.fileError() }
                    written += n
                }
            }
        } catch { writeError = error }
    }

    func hasAudio(_ range: Range<Int>) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return coverage.contains { $0.overlaps(range) }
    }

    func read(_ range: Range<Int>, into output: UnsafeMutableRawBufferPointer) throws {
        lock.lock()
        defer { lock.unlock() }
        guard coverage.contains(where: { $0.overlaps(range) }) else { return }
        if let writeError { throw writeError }
        let fd = open(url.path, O_RDONLY | O_CLOEXEC)
        guard fd >= 0 else { throw Self.fileError() }
        defer { close(fd) }
        var read = 0
        while read < output.count {
            let n = pread(fd, output.baseAddress!.advanced(by: read), output.count - read,
                          off_t(range.lowerBound * 2 + read))
            if n == 0 { break }  // A partial last page: the caller already supplied silence.
            if n < 0 && errno == EINTR { continue }
            guard n > 0 else { throw Self.fileError() }
            read += n
        }
    }

    private static func fileError() -> NSError { NSError(domain: NSPOSIXErrorDomain, code: Int(errno)) }
}

struct ReceivedSpeechWindow {
    static let sampleRate = 16_000
    fileprivate let start: Int
    fileprivate var count: Int
    fileprivate let pages: [SpeechPage]

    func prefix(seconds: Double) -> Self {
        var window = self
        window.count = min(count, max(0, Int((seconds * Double(Self.sampleRate)).rounded())))
        return window
    }

    private func available(_ range: Range<Int>) -> Range<Int> {
        let clipped = range.clamped(to: 0..<count)
        return (start + clipped.lowerBound)..<(start + clipped.upperBound)
    }

    func hasAudio(in range: Range<Int>) -> Bool {
        let interval = available(range)
        return pages.contains { page in
            let part = interval.clamped(to: page.start..<(page.start + SpeechPage.length))
            return !part.isEmpty && page.hasAudio((part.lowerBound - page.start)..<(part.upperBound - page.start))
        }
    }

    func samples(in range: Range<Int>) throws -> [Int16] {
        let interval = available(range)
        var result = [Int16](repeating: 0, count: range.count)
        try result.withUnsafeMutableBytes { buffer in
            for page in pages {
                let part = interval.clamped(to: page.start..<(page.start + SpeechPage.length))
                guard !part.isEmpty else { continue }
                let byteOffset = (part.lowerBound - start - range.lowerBound) * 2
                try page.read((part.lowerBound - page.start)..<(part.upperBound - page.start),
                              into: .init(rebasing: buffer[byteOffset..<(byteOffset + part.count * 2)]))
            }
        }
        return result
    }
}

// Only the RX queue writes. History and exports hold the pages for their own
// pictures; other pages expire once they can no longer belong to an incoming frame.
final class ReceivedSpeechArchive {
    private var pages: [Int: SpeechPage] = [:]
    private var newestPage = -1
    private var previousEnd: Int?
    /// 一頁都不丟：解錄音檔時整個檔案解完要能存下全部的語音。即時接收時只留最近幾頁。
    private let keepAll: Bool
    /// 寫進來的語音一共幾個取樣（16 kHz），以及最後一段結束在哪裡（從開始接收算起，16 kHz 的取樣）
    private(set) var spokenSamples = 0
    private(set) var spokenEnd = 0

    init(keepAll: Bool = false) { self.keepAll = keepAll }

    private func page(_ index: Int) -> SpeechPage {
        if let existing = pages[index] { return existing }
        let page = SpeechPage(index: index)
        pages[index] = page
        return page
    }

    func advance(to inputSample: Int) {
        let index = (inputSample / 3) / SpeechPage.length
        guard index > newestPage else { return }
        newestPage = index
        if !keepAll { pages = pages.filter { $0.key >= index - 3 } }  // Up to 54 s per HQ picture, plus receiver look-ahead.
    }

    func endOfSpeech() { previousEnd = nil }

    func append(_ decoded: [Float], endingAt inputSample: Int) {
        guard !decoded.isEmpty else { return }
        // The voice API returned the 16 kHz decoder output interpolated to 48 kHz.
        // Anchor the first modem block to the radio input and keep successive blocks contiguous.
        let pcm = stride(from: 0, to: decoded.count, by: 3).map { i in
            Int16(clamping: Int((min(1, max(-1, decoded[i])) * 32767).rounded()))
        }
        let estimate = inputSample / 3 - pcm.count
        var start = estimate
        if let previousEnd {
            if abs(estimate - previousEnd) <= ReceivedSpeechWindow.sampleRate / 32 { start = previousEnd }
            else { start = max(previousEnd, estimate) }
        }
        var i = max(0, -start)
        spokenSamples += max(0, pcm.count - i)
        while i < pcm.count {
            let pos = start + i
            let offset = pos % SpeechPage.length
            let end = min(pcm.count, i + SpeechPage.length - offset)
            page(pos / SpeechPage.length).write(pcm[i..<end], at: offset)
            i = end
        }
        previousEnd = start + pcm.count
        spokenEnd = max(spokenEnd, start + pcm.count)
    }

    /// 從開始接收到最後一段語音結束再多半秒，存成 WAV（16 kHz、單聲道、16 位元）。中間沒有語音的地方是靜音，
    /// 所以檔案裡的時間和錄音檔對得上。只在接收這一份的那條佇列不再寫入之後呼叫（解錄音檔：解完之後）。
    func writeWAV(to url: URL) throws {
        let rate = ReceivedSpeechWindow.sampleRate
        let count = spokenEnd + rate / 2
        let window = self.window(startSeconds: 0, seconds: Double(count) / Double(rate))
        var data = Data()
        func put32(_ value: UInt32) { withUnsafeBytes(of: value.littleEndian) { data.append(contentsOf: $0) } }
        func put16(_ value: UInt16) { withUnsafeBytes(of: value.littleEndian) { data.append(contentsOf: $0) } }
        data.append(contentsOf: Array("RIFF".utf8)); put32(UInt32(36 + count * 2))
        data.append(contentsOf: Array("WAVEfmt ".utf8)); put32(16)
        put16(1); put16(1); put32(UInt32(rate)); put32(UInt32(rate * 2)); put16(2); put16(16)
        data.append(contentsOf: Array("data".utf8)); put32(UInt32(count * 2))
        guard FileManager.default.createFile(atPath: url.path, contents: data) else {
            throw NSError(domain: NSCocoaErrorDomain, code: NSFileWriteUnknownError, userInfo: [NSFilePathErrorKey: url.path])
        }
        let handle = try FileHandle(forWritingTo: url)
        defer { try? handle.close() }
        try handle.seekToEnd()
        // 一次讀寫 30 秒
        var position = 0
        while position < count {
            let n = min(SpeechPage.length, count - position)
            let samples = try window.samples(in: position..<(position + n)).map { $0.littleEndian }
            try handle.write(contentsOf: samples.withUnsafeBytes { Data(bytes: $0.baseAddress!, count: $0.count) })
            position += n
        }
    }

    func window(startSeconds: Double, seconds: Double) -> ReceivedSpeechWindow {
        let rate = Double(ReceivedSpeechWindow.sampleRate)
        let start = Int((startSeconds * rate).rounded())
        let n = max(1, Int((seconds * rate).rounded()))
        let first = max(0, start) / SpeechPage.length
        let last = max(0, start + n - 1) / SpeechPage.length
        return ReceivedSpeechWindow(start: start, count: n, pages: (first...last).map(page))
    }
}
