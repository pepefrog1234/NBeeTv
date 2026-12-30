// 固定網址的路由由使用者的反向代理管理。只在明確勾選時保存本機設定。
// 在正常結束到下次啟動之間，授權只存於鑰匙圈，不存圖片、呼號或 PIN。
import CNBTV
import Foundation
import Security

struct ClaudeFixedStore {
    struct Route: Codable {
        let origin: String
        let port: Int
        var ticket: UUID?
        var failed = false

        init?(endpoint: String, port: Int) {
            guard (1024...65535).contains(port), let url = URL(string: endpoint),
                  let host = url.host?.lowercased(), endpoint == "https://" + host + "/mcp",
                  host != "trycloudflare.com", !host.hasSuffix(".trycloudflare.com") else { return nil }
            self.origin = "https://" + host
            self.port = port
        }
    }

    let defaults: UserDefaults
    let service: String
    private let key = "claudeFixedRouteV1"
    init(defaults: UserDefaults = .standard,
         service: String = (Bundle.main.bundleIdentifier ?? "tw.hf-nbtv.mac") + ".claude.fixed.v1") {
        self.defaults = defaults
        self.service = service
    }

    private var query: [String: Any] {
        [kSecClass as String: kSecClassGenericPassword, kSecAttrService as String: service,
         kSecAttrAccount as String: "receive", kSecAttrSynchronizable as String: false]
    }

    var route: Route? {
        guard let data = defaults.data(forKey: key),
              let route = try? JSONDecoder().decode(Route.self, from: data),
              Route(endpoint: route.origin + "/mcp", port: route.port) != nil else { return nil }
        return route
    }

    func remember(_ route: Route) {
        defaults.set(try? JSONEncoder().encode(route), forKey: key)
    }

    func forget() {
        guard defaults.object(forKey: key) != nil else { return }
        defaults.removeObject(forKey: key)
        // 撤銷不依賴鑰匙圈是否解鎖。舊項目即使刪不掉，也不再有對應的 ticket。
        SecItemDelete(query as CFDictionary)
    }

    func saveOnQuit(_ receiver: OpaquePointer, route: Route) {
        var route = route
        route.ticket = nil
        route.failed = false
        var state = Data(count: 2048)
        defer { state.resetBytes(in: 0..<state.count) }
        var used = 0
        if state.withUnsafeMutableBytes({ nbtv_mcp_claude_suspend(receiver, $0.baseAddress, $0.count, &used) }) == 1 {
            let ticket = UUID()
            var item = query
            item[kSecAttrAccessible as String] = kSecAttrAccessibleWhenUnlockedThisDeviceOnly
            item[kSecAttrLabel as String] = "NBeeTV Claude MCP"
            item[kSecAttrGeneric as String] = Data(ticket.uuidString.utf8)
            item[kSecValueData as String] = state.prefix(used)
            SecItemDelete(query as CFDictionary)
            if SecItemAdd(item as CFDictionary, nil) == errSecSuccess {
                route.ticket = ticket
            } else {
                route.failed = true
            }
        }
        remember(route)
    }

    enum Result { case authorized, signIn, storageError }

    func restore(_ receiver: OpaquePointer, route: Route) -> Result {
        guard let ticket = route.ticket else { return route.failed ? .storageError : .signIn }
        // 單次取用。下一次結束才寫入最新授權，當機、撤銷或換發後不重播舊權杖。
        var current = route
        current.ticket = nil
        remember(current)
        var request = query
        request[kSecReturnAttributes as String] = true
        request[kSecReturnData as String] = true
        var result: CFTypeRef?
        let status = SecItemCopyMatching(request as CFDictionary, &result)
        guard status == errSecSuccess, let item = result as? [String: Any],
              item[kSecAttrGeneric as String] as? Data == Data(ticket.uuidString.utf8),
              let data = item[kSecValueData as String] as? Data,
              SecItemDelete(query as CFDictionary) == errSecSuccess else { return .storageError }
        let ok = data.withUnsafeBytes {
            nbtv_mcp_claude_resume(receiver, route.origin, Int32(route.port), $0.baseAddress, $0.count)
        }
        return ok == 1 ? .authorized : .signIn
    }
}
