// Noise_XX_25519_AESGCM_SHA256 for a single Muse WebSocket.
// Protocol reference: facebookincubator/muse-gadget-sdk, linux/src/musegadget/noise
// (Copyright Meta Platforms, Inc. and affiliates, Apache-2.0). Native CryptoKit implementation.
import CryptoKit
import Foundation

struct MuseNoise {
    private var outbound: Cipher
    private var inbound: Cipher

    // All keys, including the initiator's XX static key, live for this connection only.
    // TLS authenticates the endpoint. The VM bearer is already on the WebSocket upgrade.
    static func handshake(_ socket: URLSessionWebSocketTask) async throws -> MuseNoise {
        let ephemeral = Curve25519.KeyAgreement.PrivateKey()
        let first = ephemeral.publicKey.rawRepresentation
        try Task.checkCancellation()
        try await socket.send(.data(first))
        guard case let .data(second) = try await socket.receive(), second.count >= 96 else {
            throw MuseError.server
        }

        var state = Transcript()
        state.mix(first)
        state.mix(Data()) // empty, unkeyed message 1 payload
        let peer = second.prefix(32)
        state.mix(peer)
        var ee = try state.exchange(ephemeral, with: peer)
        let encryptedKey = second.dropFirst(32).prefix(48)
        let peerStatic = try ee.open(encryptedKey, authenticating: state.hash)
        state.mix(encryptedKey)
        var es = try state.exchange(ephemeral, with: peerStatic)
        let payload = second.dropFirst(80)
        _ = try es.open(payload, authenticating: state.hash)
        state.mix(payload)

        let local = Curve25519.KeyAgreement.PrivateKey()
        let key = try es.seal(local.publicKey.rawRepresentation, authenticating: state.hash)
        state.mix(key)
        var se = try state.exchange(local, with: peer)
        let tag = try se.seal(Data(), authenticating: state.hash)
        try Task.checkCancellation()
        try await socket.send(.data(key + tag))
        return state.split()
    }

    // Never resume a session after any error. A send may have consumed a nonce.
    mutating func send(_ frame: Data, to socket: URLSessionWebSocketTask) async throws {
        try Task.checkCancellation()
        try await socket.send(.data(try outbound.seal(frame)))
    }

    mutating func receive(from socket: URLSessionWebSocketTask) async throws -> Data {
        try Task.checkCancellation()
        guard case let .data(frame) = try await socket.receive() else { throw MuseError.server }
        return try inbound.open(frame)
    }

    private struct Transcript {
        private var chain = Data("Noise_XX_25519_AESGCM_SHA256".utf8)
        private(set) var hash = Data()

        init() {
            chain.append(Data(repeating: 0, count: 32 - chain.count))
            hash = Data(SHA256.hash(data: chain)) // empty prologue
        }

        mutating func mix(_ data: Data) {
            hash = Data(SHA256.hash(data: hash + data))
        }

        mutating func exchange(_ local: Curve25519.KeyAgreement.PrivateKey, with remote: Data) throws -> Cipher {
            let peer = try Curve25519.KeyAgreement.PublicKey(rawRepresentation: remote)
            let shared = try local.sharedSecretFromKeyAgreement(with: peer)
            let keys = shared.hkdfDerivedSymmetricKey(using: SHA256.self, salt: chain,
                                                     sharedInfo: Data(), outputByteCount: 64)
            return keys.withUnsafeBytes {
                chain = Data($0.prefix(32))
                return Cipher(key: SymmetricKey(data: $0.suffix(32)))
            }
        }

        func split() -> MuseNoise {
            let keys = HKDF<SHA256>.deriveKey(inputKeyMaterial: SymmetricKey(data: Data()),
                                              salt: chain, info: Data(), outputByteCount: 64)
            return keys.withUnsafeBytes {
                MuseNoise(outbound: Cipher(key: SymmetricKey(data: $0.prefix(32))),
                          inbound: Cipher(key: SymmetricKey(data: $0.suffix(32))))
            }
        }
    }

    private struct Cipher {
        let key: SymmetricKey
        var counter: UInt64 = 0

        private mutating func nonce() throws -> AES.GCM.Nonce {
            guard counter < UInt64.max else { throw MuseError.server }
            var bytes = Data(repeating: 0, count: 4)
            withUnsafeBytes(of: counter.bigEndian) { bytes.append(contentsOf: $0) }
            counter += 1
            return try AES.GCM.Nonce(data: bytes)
        }

        mutating func seal(_ data: Data, authenticating hash: Data = Data()) throws -> Data {
            let box = try AES.GCM.seal(data, using: key, nonce: nonce(), authenticating: hash)
            return box.ciphertext + box.tag
        }

        mutating func open(_ data: Data, authenticating hash: Data = Data()) throws -> Data {
            guard data.count >= 16 else { throw MuseError.server }
            let box = try AES.GCM.SealedBox(nonce: nonce(), ciphertext: data.dropLast(16), tag: data.suffix(16))
            return try AES.GCM.open(box, using: key, authenticating: hash)
        }
    }
}
