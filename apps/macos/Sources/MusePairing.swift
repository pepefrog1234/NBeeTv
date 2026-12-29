// NBeeTV's Swift adaptation of Muse Gadget SDK BLE setup v5.
// https://github.com/meta/muse-gadget-sdk (linux, esp32)
// Copyright (c) Meta Platforms, Inc. and affiliates. Apache License 2.0.
// CoreBluetooth transport informed by https://github.com/wong2/muse-client (Apache 2.0).
// Changes: native CryptoKit, local confirmation, no gadget commands or Wi-Fi setup.
import CoreBluetooth
import CryptoKit
import Foundation
import Network

private typealias SetupJSON = [String: Any]

private extension Data {
    var setupEncoded: String {
        base64EncodedString().replacingOccurrences(of: "+", with: "-")
            .replacingOccurrences(of: "/", with: "_").replacingOccurrences(of: "=", with: "")
    }

    init(setupField value: Any?) throws {
        guard let s = value as? String, !s.isEmpty, s.utf8.count <= 8192 else { throw MuseError.pairing }
        let b64 = s.replacingOccurrences(of: "-", with: "+").replacingOccurrences(of: "_", with: "/")
        let padded = b64 + String(repeating: "=", count: (4 - b64.utf8.count % 4) % 4)
        guard let data = Data(base64Encoded: padded), data.setupEncoded == s else { throw MuseError.pairing }
        self = data
    }
}

private struct SetupPackets {
    private var buffer = Data()
    private var next = 0, total = 0

    mutating func receive(_ packet: Data) throws -> Data? {
        guard !packet.isEmpty, packet.count <= 8192 else { throw MuseError.pairing }
        guard packet.first == 0xfe else {
            self = SetupPackets()
            return packet
        }
        guard packet.count >= 3 else { throw MuseError.pairing }
        let i = Int(packet[packet.startIndex + 1]), n = Int(packet[packet.startIndex + 2])
        if i == 0 { self = SetupPackets(); total = n }
        guard n == total, i == next, i < n, buffer.count + packet.count - 3 <= 8192 else {
            throw MuseError.pairing
        }
        buffer.append(packet.dropFirst(3))
        next += 1
        guard next == total else { return nil }
        defer { self = SetupPackets() }
        return buffer
    }

    static func split(_ data: Data, limit: Int) throws -> [Data] {
        // CoreBluetooth's limit already excludes the three ATT bytes.
        let size = min(limit, 160) - 3
        guard size > 0, !data.isEmpty, data.count <= 8192 else { throw MuseError.pairing }
        let count = (data.count + size - 1) / size
        guard count <= 255 else { throw MuseError.pairing }
        return (0..<count).map { i in
            Data([0xfe, UInt8(i), UInt8(count)]) + data.dropFirst(i * size).prefix(size)
        }
    }
}

private struct GadgetIdentity {
    let mac: String
    let version: String
    var suffix: String { String(mac.replacingOccurrences(of: ":", with: "").suffix(6)) }
    var name: String { "MuseGadget" + suffix.uppercased() }
    var node: String { "gadget-" + suffix }
    var fields: SetupJSON {
        ["node_id": node, "mac": mac, "device_id": "hatch-link:" + mac, "model": "hatch_link",
         "pairing_auth": "none", "pairing_auth_epoch": 0, "pairing_policy": "confirm_press"]
    }

    static func local() -> GadgetIdentity {
        // Only the public, synthetic address persists here. Never use a hardware MAC.
        let key = "MuseGadgetAddress"
        var address = UserDefaults.standard.data(forKey: key) ?? Data()
        if address.count != 6 {
            address = Data((0..<6).map { _ in UInt8.random(in: .min ... .max) })
            address[0] = (address[0] & 0xfc) | 2
            UserDefaults.standard.set(address, forKey: key)
        }
        let version = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String
        return GadgetIdentity(mac: address.map { String(format: "%02x", $0) }.joined(separator: ":"),
                              version: version ?? "1.0.0")
    }
}

// One ephemeral v5 handshake. Community devices have no manufacturer proof.
// The Mac must approve this specific session before pairing_confirmed can carry the SDK token.
private final class GadgetSession {
    private static let label = "hatch-link ble setup v1"
    private let rx: SymmetricKey, tx: SymmetricKey
    private let id: String
    private var received: UInt64 = 0, sent: UInt64 = 0
    let ready: SetupJSON

    init(identity: GadgetIdentity, hello: SetupJSON,
         key: P256.KeyAgreement.PrivateKey = .init(compactRepresentable: false),
         nonce: Data = SymmetricKey(size: .bits128).withUnsafeBytes({ Data($0) })) throws {
        guard hello["version"] as? Int == 5, hello["pairing_auth"] as? String == "none",
              hello["pairing_policy"] as? String == "confirm_press" else { throw MuseError.pairing }
        let mobileKey = try Data(setupField: hello["mobile_pub"])
        let mobileNonce = try Data(setupField: hello["mobile_nonce"])
        guard mobileKey.count == 65, mobileKey.first == 4, mobileNonce.count == 16 else {
            throw MuseError.pairing
        }
        let peer = try P256.KeyAgreement.PublicKey(x963Representation: mobileKey)
        let shared = try key.sharedSecretFromKeyAgreement(with: peer)
        let pub = key.publicKey.x963Representation.setupEncoded
        let transcript = """
        hatch-link-pairing-v5
        version=5
        initiator_role=mobile
        responder_role=link
        device_id=hatch-link:\(identity.mac)
        node_id=\(identity.node)
        mac=\(identity.mac)
        model=hatch_link
        firmware_version=\(identity.version)
        selected_cipher_suite=p256-hkdf-sha256-aes-gcm-v1
        pairing_auth=none
        pairing_auth_epoch=0
        pairing_policy=confirm_press
        confirm_timeout_seconds=60
        mobile_pub=\(mobileKey.setupEncoded)
        device_pub=\(pub)
        mobile_nonce=\(mobileNonce.setupEncoded)
        device_nonce=\(nonce.setupEncoded)
        """
        let hash = Data(SHA256.hash(data: Data(transcript.utf8)))
        let salt = Data(SHA256.hash(data: mobileNonce + nonce + hash))
        let secret = shared.hkdfDerivedSymmetricKey(using: SHA256.self, salt: salt,
                                                   sharedInfo: Data(Self.label.utf8), outputByteCount: 32)
        func expand(_ direction: String) -> SymmetricKey {
            HKDF<SHA256>.expand(pseudoRandomKey: secret, info: Data(direction.utf8), outputByteCount: 32)
        }
        rx = expand("mobile->device")
        tx = expand("device->mobile")
        var digest = SHA256()
        digest.update(data: Data("hatch-link session id v1".utf8) + hash)
        shared.withUnsafeBytes { digest.update(bufferPointer: $0) }
        id = Data(digest.finalize().prefix(16)).setupEncoded
        var reply = identity.fields
        reply["type"] = "pairing_ready"
        reply["version"] = 5
        reply["firmware_version"] = identity.version
        reply["device_pub"] = pub
        reply["device_nonce"] = nonce.setupEncoded
        reply["transcript_hash"] = hash.setupEncoded
        reply["session_id"] = id
        ready = reply
    }

    private func record(_ count: UInt64, outbound: Bool) throws -> (AES.GCM.Nonce, Data) {
        guard count < .max else { throw MuseError.pairing }
        var bytes = Data([outbound ? 1 : 0, 0, 0, 0])
        withUnsafeBytes(of: count.bigEndian) { bytes.append(contentsOf: $0) }
        let arrow = outbound ? "d2m" : "m2d"
        let aad = "\(Self.label)|\(id)|\(arrow)|\(count)"
        return (try AES.GCM.Nonce(data: bytes), Data(aad.utf8))
    }

    func open(_ input: SetupJSON) throws -> SetupJSON {
        guard input["session_id"] as? String == id, input["counter"] as? String == String(received) else {
            throw MuseError.pairing
        }
        let (nonce, aad) = try record(received, outbound: false)
        let box = try AES.GCM.SealedBox(nonce: nonce, ciphertext: Data(setupField: input["ciphertext"]),
                                        tag: Data(setupField: input["tag"]))
        let bytes = try AES.GCM.open(box, using: rx, authenticating: aad)
        guard let object = try JSONSerialization.jsonObject(with: bytes) as? SetupJSON else {
            throw MuseError.pairing
        }
        received += 1
        return object
    }

    func seal(_ object: SetupJSON) throws -> SetupJSON {
        let (nonce, aad) = try record(sent, outbound: true)
        let box = try AES.GCM.seal(JSONSerialization.data(withJSONObject: object), using: tx,
                                   nonce: nonce, authenticating: aad)
        defer { sent += 1 }
        return ["type": "pairing_encrypted", "session_id": id, "counter": String(sent),
                "ciphertext": box.ciphertext.setupEncoded, "tag": box.tag.setupEncoded]
    }
}

// Transport-independent setup. There is exactly one phone, one consent request,
// and one commit per pairing window. A broken or replaced handshake must start over.
private final class GadgetSetup {
    enum Output {
        case reply(SetupJSON)
        case approve(SetupJSON)
        case verify(MuseCredentials)
    }

    private enum Phase { case initial, handshake, confirming, ready, verifying }
    private var phase = Phase.initial
    private var session: GadgetSession?
    private let sdkToken: String
    let identity: GadgetIdentity
    let closes = Date().addingTimeInterval(600)
    private(set) var deadline: Date

    init(token: String, identity: GadgetIdentity) {
        self.sdkToken = token
        self.identity = identity
        deadline = closes
    }

    static func token(_ value: String) throws -> String {
        let token = value.trimmingCharacters(in: .whitespacesAndNewlines)
        guard token.utf8.count == 48, token.hasPrefix("mgst_"),
              (try? Data(setupField: String(token.dropFirst(5))))?.count == 32 else {
            throw MuseError.token
        }
        return token
    }

    private func advance(_ next: Phase, seconds: TimeInterval) {
        phase = next
        deadline = min(Date().addingTimeInterval(seconds), closes)
    }

    func status(_ value: String) throws -> SetupJSON {
        guard let session else { throw MuseError.pairing }
        return try session.seal(["type": "status", "status": value])
    }

    func approve() throws -> SetupJSON {
        guard deadline > Date() else { throw MuseError.timeout }
        guard phase == .confirming, let session else { throw MuseError.pairing }
        advance(.ready, seconds: 120)
        return try session.seal(["type": "status", "status": "pairing_confirmed", "sdk_token": sdkToken])
    }

    func receive(_ raw: Data, online: Bool) throws -> Output {
        guard deadline > Date() else { throw MuseError.timeout }
        guard let command = try JSONSerialization.jsonObject(with: raw) as? SetupJSON,
              let action = command["action"] as? String else { throw MuseError.pairing }
        switch action {
        case "get_device_info":
            var info = identity.fields
            info["type"] = "device_info"
            info["version"] = identity.version
            info["pairing_protocol"] = 5
            info["build_sha"] = ""
            info["network_ready"] = online
            return .reply(info)
        case "pairing_client_hello" where phase == .initial:
            let new = try GadgetSession(identity: identity, hello: command)
            session = new
            advance(.handshake, seconds: 60)
            return .reply(new.ready)
        case "pairing_encrypted": break
        default: throw MuseError.pairing
        }
        guard let session else { throw MuseError.pairing }
        let message = try session.open(command)
        let verb = message["action"] as? String
        if phase == .handshake {
            guard verb == "pairing_client_finished", message.count == 1 else { throw MuseError.pairing }
            advance(.confirming, seconds: 60)
            return .approve(try status("confirm_required"))
        }
        guard phase == .ready else { throw MuseError.pairing }
        switch verb {
        case "wifi_scan":
            let network: SetupJSON = ["ssid": "Use current connection", "rssi": -40, "secure": false]
            return .reply(try session.seal(["type": "wifi_scan_result", "networks": online ? [network] : []]))
        case "provision_v2":
            guard online else { return .reply(try status("wifi_failed")) }
            let credentials = try credentials(from: message)
            advance(.verifying, seconds: 120)
            return .verify(credentials)
        default:
            return .reply(try status("error_unknown_action"))
        }
    }

    func credentials(from message: SetupJSON) throws -> MuseCredentials {
        func printable(_ s: String) -> Bool { !s.isEmpty && s.utf8.allSatisfy { (33...126).contains($0) } }
        guard message["token_type"] as? String == "device",
              message["ssid"] is String, message["password"] is String,
              let access = message["access_token"] as? String, printable(access),
              let refresh = message["refresh_token"] as? String, printable(refresh) else {
            throw MuseError.credentials
        }
        // Linux SDK server_hosts.py. Check both API fields even though only v2 is used.
        func host(_ field: String, allowed: [String]) throws -> String {
            guard let value = message[field] else { return allowed[0] }
            guard let name = value as? String, name.isEmpty || allowed.contains(name) else {
                throw MuseError.server
            }
            return name.isEmpty ? allowed[0] : name
        }
        let apis = ["https://api.muse.ai", "https://hatch-api.meta.ai"]
        _ = try host("api_url", allowed: apis)
        let api = try host("api_url_v2", allowed: apis)
        let noise = try host("noise_host", allowed: ["hatch.metaaivm.com"])
        let vm = (message["preferred_vm_id"] as? String).flatMap { printable($0) && $0.utf8.count <= 64 ? $0 : nil }
        // Do not retain SSID, Wi-Fi password, or account name.
        return MuseCredentials(accessToken: access, refreshToken: refresh, deviceID: identity.node,
                               apiURL: api, noiseHost: noise, preferredVMID: vm,
                               savedAt: Date().timeIntervalSince1970, sdkToken: sdkToken)
    }
}

// All delegate calls, timers, UI decisions and credential commits run on the main queue.
// Creating this object by itself must never request Bluetooth access.
final class MusePairing: NSObject, CBPeripheralManagerDelegate {
    enum Stage { case connected, deviceInfo, handshake, allowed }

    private let serviceID = CBUUID(string: "7fdd3d1c-38ea-46cf-8b46-314ecf5f240c")
    private let rxID = CBUUID(string: "4d593029-28a2-4a6e-a1f0-3c2d5e8f9b01")
    private let txID = CBUUID(string: "d75dc4ca-7b2b-4e9c-8f0a-1d2e3f4a5b6c")
    private let approve: (@escaping (Bool) -> Void) -> Void
    private let provision: (MuseCredentials, @escaping (Result<Void, MuseError>) -> Void) -> Void
    private let progress: (Stage) -> Void
    private var onName: ((String) -> Void)?
    private var completion: ((Result<MuseCredentials, MuseError>) -> Void)?
    private var outcome: Result<MuseCredentials, MuseError>?
    private var manager: CBPeripheralManager?
    private var network: NWPathMonitor?
    private var setup: GadgetSetup?
    private var peer: CBCentral?
    private var tx: CBMutableCharacteristic?
    private var timeout: DispatchWorkItem?
    private var rotateAdvertisement: DispatchWorkItem?
    private var advertiseServiceNext = true
    private var packets = SetupPackets()
    private var queue = [(packet: Data, stage: Stage?)]()
    private var last = Data()
    private var sending = false
    private var afterSend: (() -> Void)?

    init(progress: @escaping (Stage) -> Void = { _ in },
         approve: @escaping (@escaping (Bool) -> Void) -> Void,
         provision: @escaping (MuseCredentials, @escaping (Result<Void, MuseError>) -> Void) -> Void) {
        self.progress = progress
        self.approve = approve
        self.provision = provision
    }

    func start(sdkToken: String, onName: @escaping (String) -> Void,
               completion: @escaping (Result<MuseCredentials, MuseError>) -> Void) {
        guard setup == nil else { completion(.failure(.pairing)); return }
        guard let token = try? GadgetSetup.token(sdkToken) else { completion(.failure(.token)); return }
        let setup = GadgetSetup(token: token, identity: .local())
        self.setup = setup
        self.onName = onName
        self.completion = completion
        armTimeout(setup)
        network = NWPathMonitor()
        network?.start(queue: .main)
        manager = CBPeripheralManager(delegate: self, queue: .main)
    }

    func cancel() { stop(.cancelled) }

    private func armTimeout(_ setup: GadgetSetup) {
        timeout?.cancel()
        let work = DispatchWorkItem { [weak self, weak setup] in
            guard let self, let setup, self.setup === setup else { return }
            self.stop(.timeout)
        }
        timeout = work
        DispatchQueue.main.asyncAfter(wallDeadline: .now() + max(0, setup.deadline.timeIntervalSinceNow),
                                      execute: work)
    }

    private func stop(_ error: MuseError) {
        let callback = completion
        let result = outcome ?? .failure(error)
        completion = nil
        outcome = nil
        onName = nil
        timeout?.cancel()
        timeout = nil
        rotateAdvertisement?.cancel()
        rotateAdvertisement = nil
        network?.cancel()
        network = nil
        manager?.delegate = nil
        if manager?.state == .poweredOn {
            manager?.stopAdvertising()
            manager?.removeAllServices()
        }
        manager = nil
        setup = nil
        tx = nil
        peer = nil
        packets = SetupPackets()
        afterSend = nil
        queue.removeAll()
        last = Data()
        sending = false
        callback?(result)
    }

    func peripheralManagerDidUpdateState(_ peripheral: CBPeripheralManager) {
        guard peripheral === manager else { return }
        if peripheral.state == .unknown && tx == nil { return }
        guard peripheral.state == .poweredOn else { stop(.bluetooth); return }
        guard tx == nil else { return }
        let service = CBMutableService(type: serviceID, primary: true)
        let rx = CBMutableCharacteristic(type: rxID, properties: [.write, .writeWithoutResponse],
                                         value: nil, permissions: [.writeable])
        let notify = CBMutableCharacteristic(type: txID, properties: [.read, .notify],
                                             value: nil, permissions: [.readable])
        tx = notify
        service.characteristics = [rx, notify]
        peripheral.add(service)
    }

    private func nextAdvertisement(name: String) -> [String: Any] {
        // Muse iOS needs to see the setup UUID in the scan as well as in GATT.
        // macOS can omit the name if both are in one advertisement (SDK #754).
        // Send the service first so it is visible before the user taps the name.
        defer { advertiseServiceNext.toggle() }
        if advertiseServiceNext { return [CBAdvertisementDataServiceUUIDsKey: [serviceID]] }
        return [CBAdvertisementDataLocalNameKey: name]
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, didAdd service: CBService, error: Error?) {
        guard peripheral === manager, let setup, peer == nil else { return }
        guard error == nil else { stop(.bluetooth); return }
        advertiseServiceNext = true
        peripheral.startAdvertising(nextAdvertisement(name: setup.identity.name))
    }

    func peripheralManagerDidStartAdvertising(_ peripheral: CBPeripheralManager, error: Error?) {
        guard peripheral === manager, let setup, peer == nil else { return }
        guard error == nil else { stop(.bluetooth); return }
        onName?(setup.identity.name)
        onName = nil
        // Only during the explicitly opened pairing window. Re-arm on successful
        // start, never during a connection, and never on an old manager.
        rotateAdvertisement?.cancel()
        let work = DispatchWorkItem { [weak self, weak peripheral, weak setup] in
            guard let self, let peripheral, let setup, self.manager === peripheral,
                  self.setup === setup, self.peer == nil, peripheral.state == .poweredOn else { return }
            guard Date() < setup.deadline else { self.stop(.timeout); return }
            peripheral.stopAdvertising()
            peripheral.startAdvertising(self.nextAdvertisement(name: setup.identity.name))
        }
        rotateAdvertisement = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.5, execute: work)
    }

    private func usePeer(_ central: CBCentral) {
        let firstContact = peer == nil
        peer = central
        guard firstContact else { return }
        rotateAdvertisement?.cancel()
        rotateAdvertisement = nil
        manager?.stopAdvertising()
        progress(.connected)
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, central: CBCentral,
                           didSubscribeTo characteristic: CBCharacteristic) {
        guard peripheral === manager, characteristic.uuid == txID,
              peer == nil || peer?.identifier == central.identifier else { return }
        usePeer(central)
        flush()
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, central: CBCentral,
                           didUnsubscribeFrom characteristic: CBCharacteristic) {
        guard peripheral === manager, central.identifier == peer?.identifier else { return }
        stop(.pairing)
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, didReceiveRead request: CBATTRequest) {
        guard peripheral === manager, request.characteristic.uuid == txID,
              peer == nil || peer?.identifier == request.central.identifier else {
            peripheral.respond(to: request, withResult: .readNotPermitted)
            return
        }
        guard request.offset <= last.count else {
            peripheral.respond(to: request, withResult: .invalidOffset)
            return
        }
        request.value = Data(last.dropFirst(request.offset))
        peripheral.respond(to: request, withResult: .success)
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, didReceiveWrite requests: [CBATTRequest]) {
        guard let first = requests.first else { return }
        guard peripheral === manager, outcome == nil, let setup,
              peer == nil || peer?.identifier == first.central.identifier,
              requests.allSatisfy({ $0.characteristic.uuid == rxID && $0.offset == 0 &&
                  $0.central.identifier == first.central.identifier && $0.value != nil }) else {
            peripheral.respond(to: first, withResult: .writeNotPermitted)
            return
        }
        let payloads = requests.compactMap(\.value)
        usePeer(first.central)
        peripheral.respond(to: first, withResult: .success)
        do {
            for packet in payloads {
                guard let raw = try packets.receive(packet) else { continue }
                switch try setup.receive(raw, online: network?.currentPath.status == .satisfied) {
                case .reply(let message):
                    let type = message["type"] as? String
                    if type == "pairing_ready" { progress(.handshake) }
                    try send(message, stage: type == "device_info" ? .deviceInfo : nil)
                case .approve(let required):
                    // Arm the Mac prompt only after confirm_required has gone out.
                    afterSend = { [weak self, weak setup] in
                        guard let self, let setup, self.setup === setup else { return }
                        self.approve { [weak self, weak setup] allowed in
                            guard let self, let setup, self.setup === setup else { return }
                            guard allowed else { self.stop(.cancelled); return }
                            do {
                                try self.send(setup.approve(), stage: .allowed)
                                self.armTimeout(setup)
                            } catch { self.stop(error as? MuseError ?? .pairing) }
                        }
                    }
                    try send(required)
                case .verify(let credentials):
                    try send(setup.status("wifi_connecting"))
                    try send(setup.status("wifi_connected"))
                    armTimeout(setup)
                    provision(credentials) { [weak self, weak setup] result in
                        guard let self, let setup, self.setup === setup, self.outcome == nil else { return }
                        switch result {
                        case .success: self.end(setup, .success(credentials), status: "auth_ok")
                        case .failure(let error):
                            self.end(setup, .failure(error), status: error == .storage ? "error_storage" : "auth_failed")
                        }
                    }
                    return
                }
                armTimeout(setup)
            }
        } catch MuseError.server {
            end(setup, .failure(.server), status: "error_invalid_host")
        } catch MuseError.credentials {
            end(setup, .failure(.credentials), status: "error_missing_credentials")
        } catch { stop(error as? MuseError ?? .pairing) }
    }

    private func end(_ setup: GadgetSetup, _ result: Result<MuseCredentials, MuseError>, status: String) {
        outcome = result
        afterSend = { [weak self, weak setup] in
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { [weak self, weak setup] in
                guard let self, let setup, self.setup === setup else { return }
                self.stop(.pairing)
            }
        }
        do { try send(setup.status(status)) } catch { stop(.bluetooth) }
    }

    private func send(_ message: SetupJSON, stage: Stage? = nil) throws {
        guard let peer else { throw MuseError.bluetooth }
        let json = try JSONSerialization.data(withJSONObject: message)
        let parts = try SetupPackets.split(json, limit: peer.maximumUpdateValueLength)
        guard queue.count + parts.count <= 256 else { throw MuseError.pairing }
        for (index, packet) in parts.enumerated() {
            queue.append((packet, index == parts.count - 1 ? stage : nil))
        }
        flush()
    }

    func peripheralManagerIsReady(toUpdateSubscribers peripheral: CBPeripheralManager) {
        if peripheral === manager { flush() }
    }

    private func flush() {
        guard !sending, let manager, let tx, let peer else { return }
        guard let next = queue.first else {
            let done = afterSend
            afterSend = nil
            done?()
            return
        }
        guard tx.subscribedCentrals?.contains(where: { $0.identifier == peer.identifier }) == true,
              manager.updateValue(next.packet, for: tx, onSubscribedCentrals: [peer]) else { return }
        last = queue.removeFirst().packet
        sending = true
        if let stage = next.stage { progress(stage) }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) { [weak self, weak manager] in
            guard let self, let manager, self.manager === manager else { return }
            self.sending = false
            self.flush()
        }
    }
}

extension MusePairing {
    /// Offline interoperability test. Only public synthetic values from the SDK's
    /// linux/tests/vectors/link_pairing_v5.json (community_gadget_v5) are used.
    static func selfTest() throws {
        let identity = GadgetIdentity(mac: "02:00:00:00:00:01", version: "1.0.0")
        // Inspect the exact advertisement dictionaries without starting Bluetooth.
        let adapter = MusePairing(approve: { $0(false) }, provision: { _, done in done(.failure(.cancelled)) })
        let link = CBUUID(string: "7fdd3d1c-38ea-46cf-8b46-314ecf5f240c")
        for _ in 0..<2 {
            let service = adapter.nextAdvertisement(name: identity.name)
            let name = adapter.nextAdvertisement(name: identity.name)
            guard service.count == 1, service[CBAdvertisementDataServiceUUIDsKey] as? [CBUUID] == [link],
                  name.count == 1, name[CBAdvertisementDataLocalNameKey] as? String == "MuseGadget000001"
            else { throw MuseError.bluetooth }
        }
        let hello: SetupJSON = [
            "version": 5, "pairing_auth": "none", "pairing_policy": "confirm_press",
            "mobile_pub": "BGsX0fLhLEJH-Lzm5WOkQPJ3A32BLeszoPShOUXYmMKWT-NC4v4af5uO5-tKfA-eFivOM1drMV7Oy7ZAaDe_UfU",
            "mobile_nonce": "AAECAwQFBgcICQoLDA0ODw"
        ]
        let fixture = try P256.KeyAgreement.PrivateKey(rawRepresentation: Data(repeating: 0, count: 31) + [2])
        let session = try GadgetSession(identity: identity, hello: hello, key: fixture, nonce: Data(16..<32))
        let id = "4HPQsju8Cl8H-rU0oos3rw"
        let finished: SetupJSON = [
            "session_id": id, "counter": "0", "tag": "9Ifpr5gEbjdFkOvsRGpRfQ",
            "ciphertext": "bLVRZ2fU0Hc0Ba2sHkwIn3LFPqIkJxf1dQbSpmWDdYV2iq89"
        ]
        let bytes = try JSONSerialization.data(withJSONObject: finished)
        var assembler = SetupPackets(), restored: Data?
        for packet in try SetupPackets.split(bytes, limit: 20) { restored = try assembler.receive(packet) }
        guard identity.node == "gadget-000001", restored == bytes,
              session.ready["transcript_hash"] as? String == "2NckJ0IGsxPQ4g9th7FFUq1oIVXDozG6etaBUNs62CY",
              session.ready["session_id"] as? String == id,
              try session.open(finished)["action"] as? String == "pairing_client_finished",
              (try? session.open(finished)) == nil else { throw MuseError.pairing }

        let token = "mgst_" + String(repeating: "A", count: 43)
        let setup = GadgetSetup(token: try GadgetSetup.token(token), identity: identity)
        let unsafe: SetupJSON = ["token_type": "device", "access_token": "test", "refresh_token": "test",
                                 "ssid": "", "password": "", "api_url_v2": "https://api.muse.ai.example"]
        guard (try? GadgetSetup.token(String(token.dropLast()) + "B")) == nil,
              (try? setup.approve()) == nil, (try? setup.credentials(from: unsafe)) == nil else {
            throw MuseError.pairing
        }
    }
}
