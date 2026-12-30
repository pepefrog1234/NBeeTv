// One outbound chat request per connection. Protocol reference: Meta's
// muse-gadget-sdk (Apache-2.0), link_client.py and noise/{envelope,framing}.py.
import Foundation

enum MuseLink {
    static func send(vmID: String, authToken: String, deviceID: String, sessionID: String,
                     message: String, png: Data?) async throws {
        guard !Task.isCancelled else { throw MuseError.cancelled }
        let safe = CharacterSet.alphanumerics.union(CharacterSet(charactersIn: "-_.!~*'()"))
        guard !vmID.isEmpty, !authToken.isEmpty, authToken.utf8.allSatisfy({ (33...126).contains($0) }),
              let id = vmID.addingPercentEncoding(withAllowedCharacters: safe),
              let url = URL(string: "wss://hatch.metaaivm.com/v1/noise?vm_id=\(id)") else {
            throw MuseError.credentials
        }
        let body = try chat(deviceID: deviceID, sessionID: sessionID, message: message, png: png)
        var request = URLRequest(url: url, timeoutInterval: 20)
        request.setValue("Bearer \(authToken)", forHTTPHeaderField: "Authorization")
        request.setValue("NBeeTV-Muse/1.0 (macOS)", forHTTPHeaderField: "User-Agent")
        let config = URLSessionConfiguration.ephemeral
        config.httpShouldSetCookies = false
        config.httpCookieStorage = nil
        config.urlCredentialStorage = nil
        config.urlCache = nil
        let session = URLSession(configuration: config, delegate: MuseNoRedirect(), delegateQueue: nil)
        let socket = session.webSocketTask(with: request)
        socket.maximumMessageSize = 128 * 1024
        defer {
            socket.cancel(with: .normalClosure, reason: nil)
            session.invalidateAndCancel()
        }

        try await withTaskCancellationHandler {
            guard !Task.isCancelled else { throw MuseError.cancelled }
            socket.resume()
            var connection: MuseNoise
            do {
                connection = try await bounded(socket, seconds: 20) {
                    try await MuseNoise.handshake(socket)
                }
            } catch {
                if Task.isCancelled { throw MuseError.cancelled }
                // A wake is safe only when the edge refused the initial upgrade.
                switch (socket.response as? HTTPURLResponse)?.statusCode {
                case 502, 503, 504: throw MuseError.sleeping
                case 401, 403: throw MuseError.token
                case let status? where status != 101: throw MuseError.server
                default: break
                }
                if let failure = error as? MuseError { throw failure }
                if let failure = error as? URLError {
                    throw failure.code == .timedOut ? MuseError.timeout : MuseError.network
                }
                throw MuseError.server
            }
            guard !Task.isCancelled else { throw MuseError.cancelled }
            do {
                try await bounded(socket, seconds: 60) {
                    try await upload(body, via: &connection, socket: socket)
                    var reply = Reply()
                    while true {
                        let frame = try await connection.receive(from: socket)
                        if try reply.accept(frame) { return }
                    }
                }
            } catch let failure as MuseError {
                if case .chatRejected = failure { throw failure }
                throw MuseError.uncertain
            } catch {
                // The request may have reached Muse. Never retry a missing or partial ACK.
                throw MuseError.uncertain
            }
        } onCancel: {
            socket.cancel()
        }
    }

    // URLRequest.timeoutInterval alone does not bound a WebSocket receive.
    private static func bounded<T>(_ socket: URLSessionWebSocketTask, seconds: Int,
                                   _ operation: () async throws -> T) async throws -> T {
        let deadline = ContinuousClock.now + .seconds(seconds)
        let timer = Task {
            try await Task.sleep(until: deadline, clock: .continuous)
            socket.cancel()
        }
        defer { timer.cancel() }
        do {
            return try await operation()
        } catch {
            if ContinuousClock.now >= deadline { throw MuseError.timeout }
            throw error
        }
    }

    private static func chat(deviceID: String, sessionID: String, message: String, png: Data?) throws -> Data {
        guard !deviceID.isEmpty, !sessionID.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
            throw MuseError.credentials
        }
        let hasText = !message.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        guard hasText || png != nil else { throw MuseError.invalidNotification }
        var body: [String: Any] = ["device_id": deviceID, "session_id": sessionID,
                                   "message": message, "output_modality": "text"]
        if let png {
            guard !png.isEmpty, png.count <= 2 * 1024 * 1024 else { throw MuseError.invalidNotification }
            // Muse reads only items when present. Keep the caption and picture in one turn.
            var items: [[String: String]] = []
            if hasText { items.append(["type": "text", "text": message]) }
            items.append(["type": "image", "mime_type": "image/png", "filename": "NBeeTV.png",
                          "data_base64": png.base64EncodedString()])
            body["items"] = items
        }
        guard let data = try? JSONSerialization.data(withJSONObject: body, options: .withoutEscapingSlashes),
              data.count <= 4 * 1024 * 1024 else { throw MuseError.invalidNotification }
        return data
    }

    // ServiceRequest with the default daemon service. Stream 1 is the only stream.
    // Keep every outgoing envelope within a single 65,489-byte Noise frame.
    private static func upload(_ body: Data, via connection: inout MuseNoise,
                               socket: URLSessionWebSocketTask) async throws {
        let inline = body.count <= 60 * 1024
        var request = Proto.text(1, "POST") + Proto.text(2, "/chat/stream")
        for (name, value) in [("Content-Type", "application/json"),
                              ("x-request-id", UUID().uuidString.lowercased()), ("x-app-id", "musegadget")] {
            request += Proto.bytes(3, Proto.text(1, name) + Proto.text(2, value))
        }
        if inline { request += Proto.bytes(4, body) + Proto.int(5, 1) }
        try await connection.send(frame(2, request), to: socket)
        if inline { return }

        let chunk = 16 * 1024
        for start in stride(from: 0, to: body.count, by: chunk) {
            let end = min(start + chunk, body.count)
            var part = Proto.bytes(1, body[start..<end])
            if end == body.count { part += Proto.int(2, 1) }
            try await connection.send(frame(4, part), to: socket)
        }
    }

    private static func frame(_ kind: UInt8, _ data: Data) -> Data {
        let service = Proto.bytes(2, Proto.int(1, 1) + Proto.bytes(kind, data))
        return Proto.int(1, UInt64.random(in: .min ... .max)) + Proto.int(3, 1) + Proto.bytes(4, service)
    }

    private struct Reply {
        private var fragments: [UInt64: Data] = [:]
        private var chunkID: UInt64 = 0
        private var total: UInt64 = 0
        private var received = 0
        private var hasStatus = false
        private var body = Data()

        mutating func accept(_ frame: Data) throws -> Bool {
            let noise = try Proto(frame, numbers: [1, 2, 3], blobs: [4])
            let id = noise.numbers[1] ?? 0
            let index = noise.numbers[2] ?? 0
            let count = noise.numbers[3] ?? 1
            guard (1...256).contains(count), index < count, let part = noise.blobs[4],
                  part.count <= 65_489 else { throw MuseError.uncertain }
            received += part.count
            guard received <= 2 * 1024 * 1024 else { throw MuseError.uncertain }
            if fragments.isEmpty {
                chunkID = id
                total = count
            }
            guard id == chunkID, count == total, fragments[index] == nil else { throw MuseError.uncertain }
            fragments[index] = part
            guard fragments.count == count else { return false }

            var envelope = Data()
            for i in 0..<count {
                guard let payload = fragments[i] else { throw MuseError.uncertain }
                envelope += payload
            }
            fragments.removeAll()
            let service = try Proto(envelope, blobs: [1])
            guard let payload = service.blobs[1] else { throw MuseError.uncertain }
            let stream = try Proto(payload, numbers: [1], blobs: [2, 3, 4, 5])
            guard stream.numbers[1] == 1, stream.blobs.count == 1 else { throw MuseError.uncertain }
            let ended: UInt64
            if !hasStatus, let header = stream.blobs[3] {
                let response = try Proto(header, numbers: [1, 4], blobs: [3])
                guard let status = response.numbers[1], (100...599).contains(status) else {
                    throw MuseError.uncertain
                }
                // Keep only the status of POST /chat/stream, never the server's
                // response text. Upgrade and VM errors have different meanings.
                guard (200..<300).contains(status) else { throw MuseError.chatRejected(Int(status)) }
                hasStatus = true
                body = response.blobs[3] ?? Data()
                ended = response.numbers[4] ?? 0
            } else if hasStatus, let chunk = stream.blobs[4] {
                let data = try Proto(chunk, numbers: [2], blobs: [1])
                if let bytes = data.blobs[1] { body += bytes }
                ended = data.numbers[2] ?? 0
            } else {
                throw MuseError.uncertain
            }
            guard body.count <= 1024 * 1024, ended <= 1 else { throw MuseError.uncertain }
            guard ended == 1 else { return false }
            guard let json = try? JSONSerialization.jsonObject(with: body) as? [String: Any] else {
                throw MuseError.uncertain
            }
            let result = json["result"] == nil ? json : json["result"] as? [String: Any]
            guard json["ok"] as? Bool != false, let messageID = result?["message_id"] as? String,
                  !messageID.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
                throw MuseError.uncertain
            }
            return true
        }
    }

    // Only singular varint and length-delimited fields are needed for the reply.
    // Skip unrelated fields (including repeated headers) without retaining them.
    private struct Proto {
        private(set) var numbers: [UInt64: UInt64] = [:]
        private(set) var blobs: [UInt64: Data] = [:]

        init(_ input: Data, numbers: Set<UInt64> = [], blobs: Set<UInt64> = []) throws {
            var rest = input
            while !rest.isEmpty {
                let tag = try Self.read(&rest)
                let field = tag >> 3, wire = tag & 7
                guard (1...0x1fffffff).contains(field), !(19000...19999).contains(field),
                      !numbers.contains(field) || wire == 0, !blobs.contains(field) || wire == 2,
                      self.numbers[field] == nil, self.blobs[field] == nil else { throw MuseError.uncertain }
                switch wire {
                case 0:
                    let value = try Self.read(&rest)
                    if numbers.contains(field) { self.numbers[field] = value }
                case 1, 2, 5:
                    let size = wire == 2 ? try Self.read(&rest) : (wire == 1 ? 8 : 4)
                    guard size <= rest.count else { throw MuseError.uncertain }
                    if blobs.contains(field) { self.blobs[field] = rest.prefix(Int(size)) }
                    rest = rest.dropFirst(Int(size))
                default: throw MuseError.uncertain
                }
            }
        }

        private static func read(_ data: inout Data) throws -> UInt64 {
            var result: UInt64 = 0
            for shift in stride(from: 0, through: 63, by: 7) {
                guard let byte = data.popFirst(), shift < 63 || byte <= 1 else { throw MuseError.uncertain }
                result |= UInt64(byte & 127) << shift
                if byte < 128 { return result }
            }
            throw MuseError.uncertain
        }

        private static func encode(_ value: UInt64) -> Data {
            var n = value
            var data = Data()
            while n >= 128 {
                data.append(UInt8(n & 127) | 128)
                n >>= 7
            }
            data.append(UInt8(n))
            return data
        }

        static func int(_ field: UInt8, _ value: UInt64) -> Data {
            Data([field << 3]) + encode(value)
        }

        static func bytes(_ field: UInt8, _ data: Data) -> Data {
            Data([field << 3 | 2]) + encode(UInt64(data.count)) + data
        }

        static func text(_ field: UInt8, _ value: String) -> Data { bytes(field, Data(value.utf8)) }
    }

    // Plaintext fixtures produced by the SDK's encode_response_envelope + encode_noise_frames.
    static func selfTest() throws {
        let data = try chat(deviceID: "test", sessionID: "side", message: "測試", png: Data([1, 2, 3]))
        guard let json = try JSONSerialization.jsonObject(with: data) as? [String: Any],
              json["session_id"] as? String == "side", let items = json["items"] as? [[String: String]],
              items.count == 2, items[0]["text"] == "測試", items[1]["data_base64"] == "AQID",
              let header = Data(base64Encoded: "CCoYASIWChQIARoQCMgBGgt7InJlc3VsdCI6ew=="),
              let chunk = Data(base64Encoded: "CCoYASIdChsIASIXChMibWVzc2FnZV9pZCI6Im9rIn19EAE="),
              let empty = Data(base64Encoded: "CCoYASIPCg0IARoJCMgBGgJ7fSAB"),
              let denial = Data(base64Encoded: "CCoYASILCgkIARoFCJkDIAE=") else { throw MuseError.server }
        var reply = Reply()
        guard try !reply.accept(header), try reply.accept(chunk) else { throw MuseError.server }
        var missing = Reply(), refused = Reply()
        do {
            _ = try missing.accept(empty)
            throw MuseError.server
        } catch MuseError.uncertain {}
        do {
            _ = try refused.accept(denial)
            throw MuseError.server
        } catch MuseError.chatRejected(409) {}
        var missingChat = Reply()
        let notFound = Proto.int(1, 404) + Proto.int(4, 1)
        let stream = Proto.int(1, 1) + Proto.bytes(3, notFound)
        do {
            _ = try missingChat.accept(Proto.bytes(4, Proto.bytes(1, stream)))
            throw MuseError.server
        } catch MuseError.chatRejected(404) {}
        do {
            _ = try chat(deviceID: "test", sessionID: "side", message: "TEST", png: Data())
            throw MuseError.server
        } catch MuseError.invalidNotification {}
    }
}
