import CNBTV
import Darwin
import Foundation

enum SetupRadioModel: String, CaseIterable, Identifiable {
    case ic7300, ic705, ft891, other

    var id: Self { self }
    var catalogModel: Hamlib.Model? {
        switch self {
        case .ic7300: return Hamlib.Model(id: 3073, manufacturer: "Icom", name: "IC-7300")
        case .ic705: return Hamlib.Model(id: 3085, manufacturer: "Icom", name: "IC-705")
        case .ft891: return Hamlib.Model(id: 1036, manufacturer: "Yaesu", name: "FT-891")
        case .other: return nil
        }
    }
    var name: String { catalogModel?.title ?? L("其他型號") }
    var builtinAudio: Bool { self == .ic7300 || self == .ic705 }
    var hamlibID: Int? { catalogModel?.id }
    var modeLabel: String { self == .ft891 ? "D-U" : "USB-D" }
}

struct SetupRadioLink: Equatable {
    let port: String
    let baud: Int
    let frequency: Double
    let hamlibID: Int
    let hardwareHandshake: Bool
    let supportsDataMode: Bool
}

struct SetupRadioNetworkLink: Equatable {
    let host: String
    let port: Int
    let frequency: Double
    let modelName: String?
    let supportsDataMode: Bool
    let canSetPtt: Bool
    fileprivate let modelID: Int?
}

struct SetupIcomLANLink: Equatable {
    let host: String
    let port: Int
    let modelID: Int
    let frequency: Double
    let isUSBData: Bool
}

enum SetupIcomLANError: Error {
    case invalidEndpoint, credentialsRequired, invalidCredentials, authentication, modelMismatch, noReply, unsupported, modeUnconfirmed, unavailable
}

/// C API 在背景執行時也能收到精靈關閉或返回上一步的取消通知。
private final class IcomSetupCancellation: @unchecked Sendable {
    private let lock = NSLock()
    private var cancelled = false
    func cancel() {
        lock.lock()
        cancelled = true
        lock.unlock()
    }
    var isCancelled: Bool {
        lock.lock()
        defer { lock.unlock() }
        return cancelled
    }
}

struct SetupRadioInventory {
    let ports: [String]
    let audio: [AudioDevice]

    static func capture() -> Self { Self(ports: SetupRadio.ports(), audio: AudioDevices.all()) }
}

struct SetupRadioCandidates {
    let ports: [String]
    let inputs: [String]
    let outputs: [String]
}

enum SetupRadioError: Error, Equatable {
    case noPorts, noReply, hamlibMissing, unsupported, modeUnconfirmed, invalidEndpoint
}

enum SetupRadio {
    static let offlineModels = SetupRadioModel.allCases.compactMap(\.catalogModel) + [
        Hamlib.Model(id: 3078, manufacturer: "Icom", name: "IC-7610"),
        Hamlib.Model(id: 3081, manufacturer: "Icom", name: "IC-9700"),
        Hamlib.Model(id: 2041, manufacturer: "Kenwood", name: "TS-890S")
    ]

    static func matches(_ model: Hamlib.Model, query: String) -> Bool {
        func compact(_ text: String) -> String {
            text.folding(options: [.caseInsensitive, .diacriticInsensitive, .widthInsensitive], locale: Locale(identifier: "en_US_POSIX"))
                .filter { $0.isLetter || $0.isNumber }
        }
        let title = compact(model.manufacturer + model.name)
        let words = query.split(whereSeparator: \.isWhitespace).map { compact(String($0)) }
        return words.allSatisfy { $0.isEmpty || title.contains($0) }
    }

    /// 只回傳拔掉時消失、接回後又出現的裝置。CoreAudio 的數字 ID 可以改變，通常應以 UID 比對。
    static func reconnected(before: SetupRadioInventory, unplugged: SetupRadioInventory, replugged: SetupRadioInventory) -> SetupRadioCandidates {
        let missingPorts = Set(before.ports).subtracting(unplugged.ports)
        let returnedPorts = replugged.ports.filter { missingPorts.contains($0) }

        // 錄音和播放分開辨識，有些驅動只有一邊會消失。
        func returnedUIDs(channels: KeyPath<AudioDevice, Int>) -> [String] {
            func devices(in inventory: SetupRadioInventory) -> [AudioDevice] {
                inventory.audio.filter { !$0.uid.isEmpty && $0[keyPath: channels] > 0 }
            }
            func name(_ device: AudioDevice) -> String { device.name.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() }
            let first = devices(in: before), middle = devices(in: unplugged), last = devices(in: replugged)
            let middleIDs = Set(middle.map(\.uid))
            let missingIDs = Set(first.map(\.uid)).subtracting(middleIDs)
            let lastIDs = Set(last.map(\.uid))
            // 有些驅動接回後給新 UID。只有原名在拔掉時完全消失，且前、後各只有一個該名稱才採用。
            let beforeByName = Dictionary(grouping: first, by: name), afterByName = Dictionary(grouping: last, by: name)
            let middleNames = Set(middle.map(name))
            return last.compactMap { device in
                guard !middleIDs.contains(device.uid) else { return nil }
                if missingIDs.contains(device.uid) { return device.uid }
                let key = name(device)
                guard !key.isEmpty, !middleNames.contains(key), let old = beforeByName[key], old.count == 1,
                      afterByName[key]?.count == 1, missingIDs.contains(old[0].uid), !lastIDs.contains(old[0].uid) else { return nil }
                return device.uid
            }
        }
        return SetupRadioCandidates(ports: returnedPorts, inputs: returnedUIDs(channels: \.inputChannels),
                                    outputs: returnedUIDs(channels: \.outputChannels))
    }

    private static func portScore(_ path: String) -> Int {
        let name = path.lowercased()
        if name.contains("enhanced") || name.contains("icom") || name.contains("yaesu") { return 3 }
        if ["slab", "cp210", "ftdi", "usbserial", "usbmodem", "usbtouart", "wchusb"].contains(where: { name.contains($0) }) { return 2 }
        return name.contains("usb") ? 1 : 0
    }

    static func ports() -> [String] {
        SerialPTT.availablePorts().filter { path in
            let name = path.lowercased()
            return !name.contains("bluetooth-incoming-port") && !name.contains("debug-console") && !name.contains("wlan-debug")
        }.sorted { a, b in
            let left = portScore(a), right = portScore(b)
            return left == right ? a.localizedStandardCompare(b) == .orderedAscending : left > right
        }
    }

    static func likelyPorts() -> [String] { ports().filter { portScore($0) > 0 } }

    static func supportsDataMode(_ dump: String) -> Bool {
        // 不看 RX/TX 頻段裡縮排的 Mode list，它們只描述特定頻段；頂層的清單才是後端支援的模式。
        let lines = dump.split(whereSeparator: \.isNewline)
        func values(_ key: String) -> [Substring]? {
            lines.first { $0.hasPrefix(key) }?.dropFirst(key.count).split(whereSeparator: \.isWhitespace)
        }
        return values("Mode list:")?.contains("PKTUSB") == true &&
            values("Can set Mode:")?.first == "Y" && values("Can get Mode:")?.first == "Y"
    }

    /// 沒回覆時換下一個速率。讀到電台的頻率才能用這個埠和速率繼續。
    static func probe(model: SetupRadioModel, ports: [String], baud: Int? = nil, hamlibID: Int? = nil) async throws -> SetupRadioLink {
        try Task.checkCancellation()
        guard let id = model.hamlibID ?? hamlibID, id >= 100 else { throw SetupRadioError.unsupported }
        guard !ports.isEmpty else { throw SetupRadioError.noPorts }
        guard let tool = Hamlib.rigctl else { throw SetupRadioError.hamlibMissing }
        // -u 只查本機 Hamlib 的後端規格，也可排除不支援序列埠的網路或模擬電台。
        let dump = try await run(tool, ["-m", String(id), "-r", "/dev/null", "-u"], timeout: .seconds(3))
        guard let dump, let caps = Hamlib.parseSerialCaps(dump),
              dump.split(whereSeparator: \.isNewline).contains(where: { line in
                  line.hasPrefix("Port type:") && line.dropFirst("Port type:".count).trimmingCharacters(in: .whitespaces) == "RS-232"
              }) else { throw SetupRadioError.unsupported }
        let orderedRates = model == .ft891 ? [4800, 38400, 9600, 19200] : [19200, 9600, 115200, 38400, 4800, 57600, 2400, 1200]
        let rates = (baud.map { [$0] } ?? orderedRates).filter { (caps.minBaud...caps.maxBaud).contains($0) }
        let deadline = ContinuousClock.now + .seconds(45)
        for port in ports {
            for rate in rates {
                try Task.checkCancellation()
                let remaining = ContinuousClock.now.duration(to: deadline)
                guard remaining > .zero else { throw SetupRadioError.noReply }
                let args = arguments(id: id, port: port, rate: rate, hardwareHandshake: caps.hardwareHandshake)
                if let output = try await run(tool, args + ["f"], timeout: min(remaining, .milliseconds(1900))),
                   let hz = Double(output.trimmingCharacters(in: .whitespacesAndNewlines)), hz.isFinite, hz > 0 {
                    return SetupRadioLink(port: port, baud: rate, frequency: hz, hamlibID: id,
                                          hardwareHandshake: caps.hardwareHandshake, supportsDataMode: supportsDataMode(dump))
                }
            }
        }
        throw SetupRadioError.noReply
    }

    static func setDataMode(model: SetupRadioModel, link: SetupRadioLink, hamlibID: Int? = nil) async throws {
        guard let id = model.hamlibID ?? hamlibID, id == link.hamlibID, link.supportsDataMode else { throw SetupRadioError.unsupported }
        guard let tool = Hamlib.rigctl else { throw SetupRadioError.hamlibMissing }
        let args = arguments(id: id, port: link.port, rate: link.baud, hardwareHandshake: link.hardwareHandshake)
        // 另開一次讀模式，避免把 Hamlib 剛寫入時快取的值當成電台的確認。
        guard try await run(tool, args + ["M", "PKTUSB", "0"], timeout: .seconds(4)) != nil,
              let output = try await run(tool, args + ["m"], timeout: .seconds(4)),
              output.split(whereSeparator: \.isWhitespace).first == "PKTUSB" else {
            throw SetupRadioError.modeUnconfirmed
        }
    }

    static func probeNetwork(host: String, port: String, modelID: Int? = nil) async throws -> SetupRadioNetworkLink {
        let (host, port) = try endpoint(host: host, port: port)
        let extended = try await exchange("+f", host: host, port: port)
        var hz = field("Frequency:", in: frame(extended, header: "get_freq:") ?? "").flatMap(Double.init)
        // 只實作基本協定的橋接程式可能不認得 +f，但可以用 f 查頻率。
        if hz == nil {
            let basic = try await exchange("f", host: host, port: port)
            if let first = basic?.split(whereSeparator: \.isNewline).first { hz = Double(first.trimmingCharacters(in: .whitespaces)) }
        }
        guard let hz, hz.isFinite, hz > 0 else { throw SetupRadioError.noReply }
        let caps = frame(try await exchange("+1", host: host, port: port), header: "dump_caps:") ?? ""
        let actualID = field("Caps dump for model:", in: caps).flatMap(Int.init)
        let name = field("Model name:", in: caps) ?? field("Model Name:", in: caps)
        let manufacturer = field("Mfg name:", in: caps) ?? field("Mfg Name:", in: caps)
        let mismatch = modelID != nil && actualID != nil && modelID != actualID
        let receiver = field("Rig type:", in: caps)?.lowercased().hasPrefix("receiver") == true
        let title = name.map { model in [manufacturer, model].compactMap { $0 }.joined(separator: " ") }
        var supportsMode = false
        if let actualID, actualID >= 100, !mismatch, !receiver {
            supportsMode = try await networkModeSupported(caps, id: actualID, host: host, port: port)
        }
        return SetupRadioNetworkLink(host: host, port: port, frequency: hz, modelName: title,
                                     supportsDataMode: supportsMode, canSetPtt: !mismatch && !receiver &&
                                         field("Can set PTT:", in: caps) != "N", modelID: actualID)
    }

    static func supportsIcomLAN(modelID: Int?) -> Bool {
        guard let modelID, let model = Int32(exactly: modelID) else { return false }
        return nbtv_icom_lan_supported(model) != 0
    }

    static func probeIcomLAN(host: String, port: String, username: String, password: String, modelID: Int) async throws -> SetupIcomLANLink {
        try await icomLAN(host: host, port: port, username: username, password: password, modelID: modelID, changeMode: false)
    }

    static func setIcomDataMode(_ link: SetupIcomLANLink, username: String, password: String) async throws -> SetupIcomLANLink {
        try await icomLAN(host: link.host, port: String(link.port), username: username, password: password, modelID: link.modelID, changeMode: true)
    }

    private static func icomLAN(host input: String, port portText: String, username: String, password: String,
                                modelID: Int, changeMode: Bool) async throws -> SetupIcomLANLink {
        guard supportsIcomLAN(modelID: modelID) else { throw SetupIcomLANError.unsupported }
        guard let (host, port) = try? endpoint(host: input, port: portText), port < 65535, !host.contains(":") else {
            throw SetupIcomLANError.invalidEndpoint
        }
        guard !username.isEmpty, !password.isEmpty else { throw SetupIcomLANError.credentialsRequired }
        // Icom 把帳號及密碼分別編為 16 位元組。保留空格及大小寫，不截短使用者輸入。
        for credential in [username, password] {
            guard credential.utf8.count <= 16, credential.utf8.allSatisfy({ (32...126).contains($0) }) else {
                throw SetupIcomLANError.invalidCredentials
            }
        }
        let cancellation = IcomSetupCancellation()
        return try await withTaskCancellationHandler {
            try Task.checkCancellation()
            let link = try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<SetupIcomLANLink, Error>) in
                DispatchQueue.global(qos: .userInitiated).async {
                    var hz = 0.0
                    let status = nbtv_icom_lan_run(host, Int32(port), username, password, Int32(modelID), changeMode ? 1 : 0, { context in
                        guard let context else { return 1 }
                        return Unmanaged<IcomSetupCancellation>.fromOpaque(context).takeUnretainedValue().isCancelled ? 1 : 0
                    }, Unmanaged.passUnretained(cancellation).toOpaque(), &hz)
                    if cancellation.isCancelled {
                        continuation.resume(throwing: CancellationError())
                        return
                    }
                    let error: Error
                    switch status {
                    case NBTV_ICOM_OK where hz.isFinite && hz > 0:
                        continuation.resume(returning: SetupIcomLANLink(host: host, port: port, modelID: modelID,
                                                                        frequency: hz, isUSBData: changeMode))
                        return
                    case NBTV_ICOM_INVALID: error = SetupIcomLANError.invalidEndpoint
                    case NBTV_ICOM_AUTH: error = SetupIcomLANError.authentication
                    case NBTV_ICOM_MODEL_MISMATCH: error = SetupIcomLANError.modelMismatch
                    case NBTV_ICOM_MODE_UNCONFIRMED: error = SetupIcomLANError.modeUnconfirmed
                    case NBTV_ICOM_CANCELLED: error = CancellationError()
                    case NBTV_ICOM_TIMEOUT: error = SetupIcomLANError.noReply
                    default: error = SetupIcomLANError.unavailable
                    }
                    continuation.resume(throwing: error)
                }
            }
            try Task.checkCancellation()
            return link
        } onCancel: {
            cancellation.cancel()
        }
    }

    static func setNetworkDataMode(_ link: SetupRadioNetworkLink) async throws {
        guard link.supportsDataMode, let id = link.modelID else { throw SetupRadioError.unsupported }
        // Wi-Fi 重連時，同一個位址也可能換了電台，寫入前重新核對該端點的型號與能力。
        let caps = frame(try await exchange("+1", host: link.host, port: link.port), header: "dump_caps:") ?? ""
        guard field("Caps dump for model:", in: caps).flatMap(Int.init) == id,
              try await networkModeSupported(caps, id: id, host: link.host, port: link.port) else { throw SetupRadioError.unsupported }
        guard frame(try await exchange("+M PKTUSB 0", host: link.host, port: link.port), header: "set_mode:") != nil else {
            throw SetupRadioError.modeUnconfirmed
        }
        // Hamlib 預設將剛寫入的模式快取 1 秒。另開連線讀回，較慢的網路電台再給一次更新的時間。
        for delay in [1200, 350] {
            try await Task.sleep(for: .milliseconds(delay))
            guard let mode = frame(try await exchange("+m", host: link.host, port: link.port), header: "get_mode:"),
                  let name = field("Mode:", in: mode) else { throw SetupRadioError.modeUnconfirmed }
            if name == "PKTUSB" { return }
        }
        throw SetupRadioError.modeUnconfirmed
    }

    private static func networkModeSupported(_ caps: String, id: Int, host: String, port: Int) async throws -> Bool {
        if field("Rig type:", in: caps)?.lowercased().hasPrefix("receiver") == true { return false }
        if supportsDataMode(caps) { return true }
        // wfview 的能力摘要沒有 Hamlib 的 Mode list / Can set Mode。只辨識已知的 Icom 數據機種，
        // 核對它回報的型號編號、名稱與連線類型，再實際讀一次模式。
        guard field("Mode list:", in: caps) == nil, field("Can set Mode:", in: caps) == nil,
              field("Can get Mode:", in: caps) == nil, field("Rig type:", in: caps) == "Transceiver",
              field("Port type:", in: caps) == "Network link", field("Mfg Name:", in: caps) == "Icom",
              let name = field("Model Name:", in: caps),
              offlineModels.contains(where: { $0.id == id && $0.manufacturer == "Icom" && $0.name == name }) else { return false }
        let reply = frame(try await exchange("+m", host: host, port: port), header: "get_mode:")
        return reply.flatMap { field("Mode:", in: $0) } != nil
    }

    private static func field(_ key: String, in message: String) -> String? {
        guard let line = message.split(whereSeparator: \.isNewline).first(where: { $0.hasPrefix(key) }) else { return nil }
        let value = line.dropFirst(key.count).trimmingCharacters(in: .whitespaces)
        return value.isEmpty ? nil : value
    }

    /// 指令名稱與結尾的成功狀態都要吻合，才使用中間的欄位。
    private static func frame(_ reply: String?, header: String) -> String? {
        guard let reply, reply.hasSuffix("\n") else { return nil }
        let lines = reply.split(whereSeparator: \.isNewline)
        guard let first = lines.first, first == Substring(header) || first.hasPrefix(header + " "),
              let end = lines.firstIndex(where: { $0.hasPrefix("RPRT ") }), lines[end] == "RPRT 0" else { return nil }
        return lines[1..<end].joined(separator: "\n")
    }

    private static func endpoint(host input: String, port text: String) throws -> (String, Int) {
        var host = input.trimmingCharacters(in: .whitespacesAndNewlines)
        let portText = text.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !host.isEmpty, host.utf8.count <= 255, !portText.isEmpty,
              portText.utf8.allSatisfy({ (48...57).contains($0) }), let port = Int(portText), (1...65535).contains(port) else {
            throw SetupRadioError.invalidEndpoint
        }
        if host.hasPrefix("[") && host.hasSuffix("]") {
            host = String(host.dropFirst().dropLast())
            guard host.contains(":") else { throw SetupRadioError.invalidEndpoint }
        }
        if host.contains(":") {
            let parts = host.split(separator: "%", omittingEmptySubsequences: false)
            var ip = in6_addr()
            guard parts.count <= 2, inet_pton(AF_INET6, String(parts[0]), &ip) == 1,
                  parts.count == 1 || (!parts[1].isEmpty && parts[1].allSatisfy({ $0.isLetter || $0.isNumber || $0 == "_" || $0 == "-" || $0 == "." })) else {
                throw SetupRadioError.invalidEndpoint
            }
        } else if host.utf8.allSatisfy({ (48...57).contains($0) || $0 == 46 }) {
            var ip = in_addr()
            guard inet_pton(AF_INET, host, &ip) == 1 else { throw SetupRadioError.invalidEndpoint }
        } else {
            let domain = host.hasSuffix(".") ? String(host.dropLast()) : host
            let labels = domain.split(separator: ".", omittingEmptySubsequences: false)
            guard !labels.isEmpty, labels.allSatisfy({ label in
                !label.isEmpty && label.utf8.count <= 63 && label.first != "-" && label.last != "-" &&
                    label.allSatisfy { $0.isLetter || $0.isNumber || $0 == "-" }
            }) else { throw SetupRadioError.invalidEndpoint }
        }
        return (host, port)
    }

    private static func exchange(_ command: String, host: String, port: Int) async throws -> String? {
        // macOS 內建的 nc，不需要本機安裝 Hamlib。wfview 可能把同批到達的 q 先處理，
        // 因此每條連線只送一個指令，收到完整回覆後由本端關閉。
        let start = ContinuousClock.now, budget = Duration.seconds(3)
        func send(timeout: Duration) async throws -> String? {
            try await run("/usr/bin/nc", ["-w", "2", "--", host, String(port)], timeout: timeout,
                          input: command + "\n", unavailable: .noReply) { data in
                guard data.last == 10 else { return false }
                if command == "f" { return true }
                let text = String(decoding: data, as: UTF8.self)
                return text.split(whereSeparator: \.isNewline).last?.hasPrefix("RPRT ") == true
            }
        }
        let reply = try await send(timeout: budget)
        // 有些 rigctld 偶爾會把接續的查詢連線立即掛掉。只重試唯讀查詢，同一筆查詢共用原來的期限。
        guard command == "+1" || command == "+m", start.duration(to: .now) < .milliseconds(800) else { return reply }
        if let reply, reply.hasSuffix("\n"), let status = reply.split(whereSeparator: \.isNewline).last,
           status.hasPrefix("RPRT "), Int(status.dropFirst(5)) != nil { return reply }
        try await Task.sleep(for: .milliseconds(100))
        let remaining = budget - start.duration(to: .now)
        guard remaining > .zero else { return nil }
        return try await send(timeout: remaining)
    }

    private static func arguments(id: Int, port: String, rate: Int, hardwareHandshake: Bool) -> [String] {
        // 有些介面拿 RTS／DTR 當 PTT。要 RTS/CTS 的型號讓驅動管理 RTS，其他可控的線保持低電位。
        let lines = hardwareHandshake ? "dtr_state=OFF" : "rts_state=OFF,dtr_state=OFF"
        return ["-m", String(id), "-r", port, "-s", String(rate), "-C", lines + ",timeout=350,retry=1"]
    }

    /// 小量文字輸出，用非阻塞管線持續讀取（型號規格可能大於管線容量）。
    /// 超時或取消時收掉子程序並放回序列埠，下一個探測才不會和它搶同一個埠。
    private static func run(_ tool: String, _ args: [String], timeout: Duration, input: String? = nil,
                            unavailable: SetupRadioError = .hamlibMissing, complete: ((Data) -> Bool)? = nil) async throws -> String? {
        try Task.checkCancellation()
        let process = Process(), pipe = Pipe()
        let fd = pipe.fileHandleForReading.fileDescriptor
        let flags = fcntl(fd, F_GETFL)
        guard flags >= 0, fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 else { return nil }
        process.executableURL = URL(fileURLWithPath: tool)
        process.arguments = args
        if let input {
            let commands = Pipe()
            try commands.fileHandleForWriting.write(contentsOf: Data(input.utf8))
            try commands.fileHandleForWriting.close()
            process.standardInput = commands
        } else {
            process.standardInput = FileHandle.nullDevice
        }
        process.standardError = FileHandle.nullDevice
        process.standardOutput = pipe
        do { try process.run() } catch { throw unavailable }
        defer {
            if process.isRunning {
                kill(process.processIdentifier, SIGKILL)
                process.waitUntilExit()
            }
        }
        let deadline = ContinuousClock.now + timeout
        var data = Data(), bytes = [UInt8](repeating: 0, count: 8192)
        while true {
            try Task.checkCancellation()
            guard ContinuousClock.now < deadline else { return nil }
            let running = process.isRunning
            let count = read(fd, &bytes, bytes.count)
            if count > 0 {
                guard data.count + count <= 262_144 else { return nil }
                data.append(contentsOf: bytes.prefix(count))
                if complete?(data) == true { return String(decoding: data, as: UTF8.self) }
            } else if count < 0 && errno == EINTR {
                continue
            } else if count < 0 && errno != EAGAIN && errno != EWOULDBLOCK {
                return nil
            } else if !running {
                return process.terminationStatus == 0 ? String(decoding: data, as: UTF8.self) : nil
            } else {
                try await Task.sleep(for: .milliseconds(30))
            }
        }
    }
}
