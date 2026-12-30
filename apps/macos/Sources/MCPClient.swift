// A tiny local client for checking an agent setup without installing a runtime.
// It uses exactly the same --mcp path, permissions and notifications as a host.
import Foundation

final class MCPClient {
    typealias Object = [String: Any]
    static let recent = "nbeetv://rx/recent"
    static let updates = "nbeetv://rx/updates"
    struct Failure: Error, CustomStringConvertible {
        let description: String
        init(_ text: String) { description = text }
    }

    private let child = Process()
    private let input = Pipe(), output = Pipe()
    private var buffer = Data()
    private var nextID = 0
    private(set) var pending = Set<String>()

    init(testID: UUID? = nil) throws {
        child.executableURL = Bundle.main.executableURL
        child.arguments = ["--mcp"]
        if let testID {
            var env = ProcessInfo.processInfo.environment
            env["NBTV_MCP_TEST_ID"] = testID.uuidString
            child.environment = env
        }
        child.standardInput = input
        child.standardOutput = output
        try child.run()
        _ = try request("initialize", ["protocolVersion": "2025-11-25", "capabilities": Object(),
                                       "clientInfo": ["name": "nbeetv-monitor", "version": NBTV.version]])
        try send(["jsonrpc": "2.0", "method": "notifications/initialized"])
    }

    deinit { try? input.fileHandleForWriting.close() }

    private func send(_ object: Object) throws {
        var data = try JSONSerialization.data(withJSONObject: object)
        data.append(10)
        try input.fileHandleForWriting.write(contentsOf: data)
    }

    private func read(wait: Bool) throws -> Object {
        while true {
            if let end = buffer.firstIndex(of: 10) {
                let json = try JSONSerialization.jsonObject(with: buffer[..<end])
                buffer.removeSubrange(...end)
                guard let message = json as? Object else { throw Failure("Invalid response") }
                return message
            }
            let fd = output.fileHandleForReading.fileDescriptor
            var item = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
            let ready = poll(&item, 1, wait ? -1 : 8000)
            if ready == -1 && errno == EINTR { continue }
            guard ready > 0 else { throw Failure("No response from NBeeTV") }
            let chunk = output.fileHandleForReading.availableData
            guard !chunk.isEmpty else { throw Failure("Connection closed. Enable local MCP in the running NBeeTV app.") }
            guard buffer.count + chunk.count <= 1_048_576 else { throw Failure("Unexpected response size") }
            buffer.append(chunk)
        }
    }

    private func note(_ message: Object) {
        if message["method"] as? String == "notifications/resources/updated",
           let uri = (message["params"] as? Object)?["uri"] as? String { pending.insert(uri) }
    }

    func request(_ method: String, _ params: Object = [:]) throws -> Object {
        nextID += 1
        try send(["jsonrpc": "2.0", "id": nextID, "method": method, "params": params])
        while true {
            let message = try read(wait: false)
            guard message["id"] as? Int == nextID else { note(message); continue }
            if let result = message["result"] as? Object { return result }
            let error = message["error"] as? Object
            throw Failure(error?["message"] as? String ?? "Invalid MCP response")
        }
    }

    func tool(_ name: String, _ args: Object = [:]) throws -> Object {
        try request("tools/call", ["name": name, "arguments": args])
    }

    func metadata(_ name: String, _ args: Object = [:]) throws -> Object {
        guard let result = try tool(name, args)["structuredContent"] as? Object else { throw Failure("Missing receiver data") }
        return result
    }

    func image(_ id: String) throws -> Data {
        let response = try tool("get_image", ["image_id": id])
        let block = (response["content"] as? [Object])?.first
        guard block?["mimeType"] as? String == "image/png", let b64 = block?["data"] as? String,
              let png = Data(base64Encoded: b64) else { throw Failure(block?["text"] as? String ?? "Image unavailable") }
        return png
    }

    func waitForUpdate(_ uri: String, indefinitely: Bool = false) throws {
        while pending.remove(uri) == nil { note(try read(wait: indefinitely)) }
    }

    // Capture the cursor before subscribing, then catch up once to avoid a window
    // where a frame could arrive between the status request and the subscription.
    private func watch() throws {
        let status = try metadata("get_receiver_status")
        guard status["notifications_enabled"] as? Bool == true, var cursor = status["next_cursor"] as? String else {
            throw Failure("Enable notifications in NBeeTV settings first.")
        }
        _ = try request("resources/subscribe", ["uri": Self.recent])
        try Self.emit(["event": "listening", "uri": Self.recent])
        while true {
            let changes = try metadata("list_received_images", ["after_cursor": cursor])
            if changes["truncated"] as? Bool == true { try Self.emit(["event": "history_gap"]) }
            for row in changes["images"] as? [Object] ?? [] where row["event"] as? String == "image.received" {
                try Self.emit(row)
            }
            guard let next = changes["next_cursor"] as? String else { throw Failure("Missing receiver cursor") }
            cursor = next
            if changes["has_more"] as? Bool != true { try waitForUpdate(Self.recent, indefinitely: true) }
        }
    }

    static func emit(_ object: Object) throws {
        var data = try JSONSerialization.data(withJSONObject: object, options: [.sortedKeys, .withoutEscapingSlashes])
        data.append(10)
        try FileHandle.standardOutput.write(contentsOf: data)
    }

    static func run(_ args: [String]) -> Int32 {
        do {
            guard let option = args.first, args.count == (option == "--mcp-image" ? 2 : 1) else { return 2 }
            let client = try MCPClient()
            switch option {
            case "--mcp-watch": try client.watch()
            case "--mcp-status": try emit(client.metadata("get_receiver_status"))
            case "--mcp-list": try emit(client.metadata("list_received_images"))
            case "--mcp-image": try FileHandle.standardOutput.write(contentsOf: client.image(args[1]))
            default: return 2
            }
            return 0
        } catch {
            FileHandle.standardError.write(Data("NBeeTV MCP: \(error)\n".utf8))
            return 1
        }
    }
}
