// Outbound-only personal device, following the Meta Muse Gadget SDK (Apache 2.0).
// No network activity on launch, at idle or during a status display.
import Foundation
import Security

enum MuseError: Error, Equatable {
    case bluetooth, pairing, timeout, token, credentials, network, server, rejected
    case uncertain, storage, cancelled, sleeping
    case pictureEncoding, invalidNotification, chatRejected(Int), destinationChanged
}

struct MuseCredentials: Codable, Sendable, Equatable {
    var accessToken: String
    var refreshToken: String
    var deviceID: String
    var apiURL: String
    var noiseHost: String
    var preferredVMID: String?
    var savedAt: TimeInterval
    var sdkToken: String = ""
    // Dedicated chat, independent of the paired device and its VM. The first
    // message creates it. A deleted chat cannot be reused (Muse SDK #898).
    var sessionID = UUID().uuidString.lowercased()
    var refreshHoldUntil: TimeInterval = 0
}

// A saved value means opted in. Image and callsign permissions are always
// session-only and deliberately absent from this type.
struct MuseNotificationSettings: Codable, Equatable {
    let includeSignal: Bool
    let waitForHQ: Bool
    let interval: Int
}

// Public attributes only. Consent and opt-in belong to one Keychain item.
// Removing the pairing removes both, even on a shared Mac.
struct MusePairingInfo {
    static let currentDisclosure = "NBeeTV Muse disclosure v1"
    let deviceID: String
    let disclosure: String?
    let notifications: MuseNotificationSettings?
}

protocol MuseVault {
    func pairingInfo() throws -> MusePairingInfo?
    func recordConsent() throws
    func setNotifications(_ settings: MuseNotificationSettings?, deviceID: String) throws
    func load() throws -> MuseCredentials
    func store(_ credentials: MuseCredentials, replacing previous: MuseCredentials?) throws
    func remove() throws
}

struct MuseKeychain: MuseVault {
    private let service = (Bundle.main.bundleIdentifier ?? "tw.hf-nbtv.mac") + ".muse.personal.v1"
    // If a locked Keychain refuses a change, never resume the old opt-in
    // on a later launch. This local flag can only suppress notifications.
    private let preventRestore = "museSuppressRestoreAfterWriteFailure"
    private var query: [String: Any] {
        [kSecClass as String: kSecClassGenericPassword,
         kSecAttrService as String: service, kSecAttrAccount as String: "device"]
    }

    func pairingInfo() throws -> MusePairingInfo? {
        var request = query
        request[kSecReturnAttributes as String] = true
        var value: CFTypeRef?
        let status = SecItemCopyMatching(request as CFDictionary, &value)
        if status == errSecItemNotFound { return nil }
        guard status == errSecSuccess, let attributes = value as? [String: Any],
              let id = attributes[kSecAttrLabel as String] as? String, !id.isEmpty else { throw MuseError.storage }
        let options = (attributes[kSecAttrGeneric as String] as? Data).flatMap {
            try? JSONDecoder().decode(MuseNotificationSettings.self, from: $0)
        }
        return MusePairingInfo(deviceID: id, disclosure: attributes[kSecAttrComment as String] as? String,
                               notifications: UserDefaults.standard.bool(forKey: preventRestore) ? nil : options)
    }

    func recordConsent() throws {
        // A new disclosure requires a fresh opt-in. Old items without the
        // generic attribute are also off until the user enables notifications.
        let update: [String: Any] = [kSecAttrComment as String: MusePairingInfo.currentDisclosure,
                                     kSecAttrGeneric as String: Data()]
        guard SecItemUpdate(query as CFDictionary, update as CFDictionary) == errSecSuccess else {
            throw MuseError.storage
        }
    }

    func setNotifications(_ settings: MuseNotificationSettings?, deviceID: String) throws {
        var request = query
        request[kSecAttrLabel as String] = deviceID
        request[kSecAttrComment as String] = MusePairingInfo.currentDisclosure
        let update = [kSecAttrGeneric as String: try settings.map { try JSONEncoder().encode($0) } ?? Data()]
        guard SecItemUpdate(request as CFDictionary, update as CFDictionary) == errSecSuccess else {
            UserDefaults.standard.set(true, forKey: preventRestore)
            throw MuseError.storage
        }
        UserDefaults.standard.removeObject(forKey: preventRestore)
    }

    func load() throws -> MuseCredentials {
        var request = query
        request[kSecReturnData as String] = true
        var value: CFTypeRef?
        guard SecItemCopyMatching(request as CFDictionary, &value) == errSecSuccess, let data = value as? Data,
              let saved = try? JSONDecoder().decode(MuseCredentials.self, from: data) else { throw MuseError.storage }
        return saved
    }

    func store(_ credentials: MuseCredentials, replacing previous: MuseCredentials?) throws {
        let data = try JSONEncoder().encode(credentials)
        let result: OSStatus
        if let previous {
            // A refresh or chat change may only update the pairing it started
            // with. Never recreate a deleted item or overwrite a newer chat.
            guard previous.deviceID == credentials.deviceID, try load() == previous else {
                throw MuseError.destinationChanged
            }
            result = SecItemUpdate(query as CFDictionary, [kSecValueData as String: data] as CFDictionary)
        } else {
            let values: [String: Any] = [kSecAttrLabel as String: credentials.deviceID,
                                         kSecAttrComment as String: MusePairingInfo.currentDisclosure,
                                         kSecValueData as String: data]
            result = SecItemAdd(query.merging(values, uniquingKeysWith: { _, v in v }) as CFDictionary, nil)
        }
        guard result == errSecSuccess else { throw MuseError.storage }
    }

    func remove() throws {
        let result = SecItemDelete(query as CFDictionary)
        guard result == errSecSuccess || result == errSecItemNotFound else {
            UserDefaults.standard.set(true, forKey: preventRestore)
            throw MuseError.storage
        }
        UserDefaults.standard.removeObject(forKey: preventRestore)
    }
}

final class MuseNoRedirect: NSObject, URLSessionTaskDelegate {
    func urlSession(_ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse,
                    newRequest request: URLRequest, completionHandler: @escaping (URLRequest?) -> Void) {
        completionHandler(nil)
    }
}

struct MuseAccount {
    struct VM {
        let id: String
        let auth: String
        let preferred: Bool
    }
    typealias Request = (URLRequest) async throws -> (Int, Data)
    typealias Send = (String, String, String, String, String, Data?) async throws -> Void
    typealias Update = @MainActor (MuseCredentials) throws -> Void
    var request: Request = networkRequest
    var send: Send = MuseLink.send
    var wakeDelay: UInt64 = 6_000_000_000

    private static func networkRequest(_ request: URLRequest) async throws -> (Int, Data) {
        let config = URLSessionConfiguration.ephemeral
        config.urlCache = nil
        config.urlCredentialStorage = nil
        config.httpShouldSetCookies = false
        config.httpCookieStorage = nil
        config.timeoutIntervalForResource = 18
        let session = URLSession(configuration: config, delegate: MuseNoRedirect(), delegateQueue: nil)
        defer { session.invalidateAndCancel() }
        do {
            let (data, response) = try await session.data(for: request)
            guard let response = response as? HTTPURLResponse, data.count <= 1024 * 1024 else { throw MuseError.server }
            return (response.statusCode, data)
        } catch let error as URLError where error.code == .timedOut { throw MuseError.timeout }
        catch let error as MuseError { throw error }
        catch { throw MuseError.network }
    }

    private static func safe(_ value: String) -> Bool {
        (1...32768).contains(value.utf8.count) && value.utf8.allSatisfy { $0 > 32 && $0 < 127 }
    }

    // Never derive a destination from a VM URL or an arbitrary Bluetooth value.
    private func call(_ saved: MuseCredentials, _ path: String, token: String,
                      body: [String: String]? = nil) async throws -> (Int, Data) {
        let root = saved.apiURL.isEmpty ? "https://api.muse.ai" : saved.apiURL
        guard ["https://api.muse.ai", "https://hatch-api.meta.ai"].contains(root),
              saved.noiseHost.isEmpty || saved.noiseHost == "hatch.metaaivm.com",
              Self.safe(token), let url = URL(string: root + path) else { throw MuseError.credentials }
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 15)
        req.setValue("Bearer " + token, forHTTPHeaderField: "Authorization")
        req.setValue("1.0.0", forHTTPHeaderField: "X-API-Version")
        req.setValue("NBeeTV-Muse/1.0 (macOS)", forHTTPHeaderField: "User-Agent")
        if let body {
            req.httpMethod = "POST"
            req.httpBody = try JSONEncoder().encode(body)
            req.setValue("application/json", forHTTPHeaderField: "Content-Type")
        }
        try Task.checkCancellation()
        return try await request(req)
    }

    private func vm(_ credentials: MuseCredentials) async throws -> VM {
        let (status, data) = try await call(credentials, "/fetch_vms", token: credentials.accessToken)
        if status == 401 { throw MuseError.token }
        guard status == 200, let result = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let rows = result["vm_list"] as? [[String: Any]] else { throw MuseError.server }
        let choices: [VM] = rows.compactMap { row in
            guard let auth = row["vm_auth_token"] as? String, Self.safe(auth) else { return nil }
            var id = row["vm_id"] as? String ?? ""
            if id.isEmpty, let value = (row["vm_ws_url"] as? String) ?? (row["vm_url"] as? String),
               let host = URL(string: value)?.host, host.contains(".") {
                id = String(host.prefix { $0 != "." })
            }
            guard Self.safe(id), id.utf8.count <= 64 else { return nil }
            return VM(id: id, auth: auth, preferred: row["default"] as? Bool == true)
        }
        if let id = credentials.preferredVMID {
            guard let chosen = choices.first(where: { $0.id == id }) else { throw MuseError.server }
            return chosen
        }
        guard let chosen = choices.first(where: { $0.preferred }) ?? choices.first else { throw MuseError.server }
        return chosen
    }

    func verify(_ credentials: MuseCredentials) async throws -> MuseCredentials {
        var saved = credentials
        saved.preferredVMID = try await vm(credentials).id
        return saved
    }

    // A failed refresh may already have consumed the old token. Save a hold
    // before the request so cancellation or quitting can't cause a replay loop.
    private func refresh(_ old: MuseCredentials, save: Update) async throws -> MuseCredentials {
        var saved = old
        let now = Date().timeIntervalSince1970
        guard now >= saved.refreshHoldUntil else { throw MuseError.credentials }
        let raw = saved.refreshToken.components(separatedBy: ":").last ?? ""
        guard Self.safe(raw), Self.safe(saved.sdkToken) else { throw MuseError.credentials }
        saved.refreshHoldUntil = now + 300
        try await save(saved)
        let (status, data) = try await call(saved, "/device_token/refresh", token: "hatch_refresh:" + raw,
                                            body: ["device_id": saved.deviceID, "sdk_token": saved.sdkToken])
        guard status == 200, let result = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
            throw MuseError.credentials
        }
        let payload = (result["payload"] as? [String: Any]) ?? result
        guard let access = payload["access_token"] as? String, Self.safe(access),
              let refresh = payload["refresh_token"] as? String, Self.safe(refresh) else { throw MuseError.credentials }
        saved.accessToken = access
        saved.refreshToken = refresh
        saved.savedAt = Date().timeIntervalSince1970
        saved.refreshHoldUntil = 0
        try await save(saved)
        return saved
    }

    func deliver(_ credentials: MuseCredentials, text: String, image: Data?, save: Update) async throws {
        var saved = credentials
        let selected: VM
        do { selected = try await vm(saved) }
        catch MuseError.token {
            saved = try await refresh(saved, save: save)
            selected = try await vm(saved)
        }
        // Pin the first destination for pairings created before this was recorded.
        if saved.preferredVMID == nil {
            saved.preferredVMID = selected.id
            try await save(saved)
        }
        func post(_ destination: VM) async throws {
            try Task.checkCancellation()
            try await send(destination.id, destination.auth, saved.deviceID, saved.sessionID, text, image)
        }
        do { try await post(selected) }
        catch MuseError.sleeping {
            // Only an upgrade failure BEFORE any message permits a wake attempt.
            let (code, _) = try await call(saved, "/vm/wake", token: saved.accessToken, body: ["vm_id": selected.id])
            guard (200..<300).contains(code) else { throw MuseError.sleeping }
            try await Task.sleep(nanoseconds: wakeDelay)
            let fresh = try await vm(saved)
            guard fresh.id == selected.id else { throw MuseError.server }
            try await post(fresh)
        }
    }
}
