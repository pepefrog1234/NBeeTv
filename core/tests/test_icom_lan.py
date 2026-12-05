"""Loopback radio for the Icom CAT client. Run --client for tests or --serve PORT for UI tests.

Wire offsets were checked against prstoetzer/CardSat docs/interfaces/ICOM_LAN_PROTOCOL.md,
nonoo/kappanhang's IC-705 packet captures, and wfview's packettypes.h.
Only test credentials are accepted. No audio, transmitter, or external device is involved.
"""

import argparse
import contextlib
from dataclasses import dataclass
import select
import socket
import struct
import subprocess
import threading


# Known on-wire encodings of the fixed test credentials, independent of the client.
USER = bytes.fromhex("31 25 51 50 44 37").ljust(16, b"\0")
PASSWORD = bytes.fromhex("70 2b 3f 24 69 6c 77 3b 51 29").ljust(16, b"\0")
GUID = bytes.fromhex("b9677c81408c471788e492562a6d7810")
MODELS = {3085: (b"IC-705", 0xa4), 3078: (b"IC-7610", 0x98), 3081: (b"IC-9700", 0xa2)}
FREQ_REPLY = bytes.fromhex("03 00 40 07 14 00")  # 14.074 MHz, low digit pair first.


@dataclass
class Channel:
    client: bytes
    radio: bytes
    ready: bool = False
    token: bytes = b""
    app: bytes = b""
    authorized: bool = False
    claimed: bool = False
    serial_port: int = 0
    opened: bool = False
    seq: int = 0
    inner: int = 0
    previous_ids: bytes = b""
    pending_owner_reply: bytes = b""

    def reply(self, length, kind=0, seq=None):
        if seq is None:
            self.seq += 1
            seq = self.seq
        return bytearray(struct.pack("<IHH", length, kind, seq) + self.radio
                         + self.client + bytes(length - 16))


def listen(port):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind(("127.0.0.1", port))
    except BaseException:
        sock.close()
        raise
    return sock


class Radio:
    def __init__(self, port=0, model=3085, behavior="normal"):
        # Find free, consecutive ports without relying on a hardcoded CI port.
        for attempt in range(32):
            self.control = listen(port)
            self.port = self.control.getsockname()[1]
            try:
                self.serial = listen(0 if behavior == "status-port" else self.port + 1)
                try:
                    self.audio = listen(self.port + 2)
                except BaseException:
                    self.serial.close()
                    raise
                break
            except (OSError, OverflowError):
                self.control.close()
                if port or attempt == 31:
                    raise
        self.name, self.addr = MODELS[3081 if behavior == "wrong-model" else model]
        self.behavior = behavior
        self.sessions = {}
        self.events = []
        self.mode = bytes.fromhex("00 00 02")  # LSB, data disabled, filter 2
        if behavior == "already-usb-d":
            self.mode = bytes.fromhex("01 01 02")
        self.error = None
        self.running = threading.Event()
        self.running.set()

    def stop(self):
        self.running.clear()

    def close(self):
        self.control.close()
        self.serial.close()
        self.audio.close()

    def serve(self):
        while self.running.is_set():
            for sock in select.select([self.control, self.serial, self.audio], [], [], 0.05)[0]:
                data, peer = sock.recvfrom(4096)
                try:
                    assert sock is not self.audio, "unexpected audio channel traffic"
                    self.receive(sock, peer, data)
                except Exception as ex:
                    self.error = ex
                    self.stop()
                    return

    def receive(self, sock, peer, data):
        assert len(data) >= 16, "short LAN header"
        size, kind, seq = struct.unpack_from("<IHH", data)
        assert size == len(data), "wrong LAN length or byte order"
        if self.behavior == "silent":
            return
        key = (sock, peer)
        if kind == 3 and size == 16:
            assert data[12:16] == bytes(4), "discovery must have no destination SID"
            if key not in self.sessions or self.sessions[key].client != data[8:12]:
                radio_id = b"ctrl" if sock is self.control else b"civ!"
                self.sessions[key] = Channel(data[8:12], radio_id)
            sock.sendto(self.sessions[key].reply(16, 4, 0), peer)
            return
        ch = self.sessions[key]
        if data[8:16] == ch.previous_ids and (kind, size) in ((0, 16), (7, 21)):
            # An idle or ping can be in flight while the client learns the new IDs.
            if ch.pending_owner_reply:
                sock.sendto(ch.pending_owner_reply, peer)
                ch.pending_owner_reply = b""
            return
        assert data[8:16] == ch.client + ch.radio, "invalid or cross-stream session IDs"
        if kind == 6 and size == 16:
            ch.ready = True
            sock.sendto(ch.reply(16, 6, 1), peer)
            return
        if kind == 5 or (kind == 0 and size == 16):
            # Clients can send duplicate disconnect datagrams.
            if kind == 5:
                ch.claimed = False
            return
        if kind == 7 and size == 21:
            if data[16] == 0:
                answer = ch.reply(21, 7, seq)
                answer[16:21] = b"\1" + data[17:21]
                sock.sendto(answer, peer)
            return
        assert ch.ready and kind == 0, "data before stream bootstrap"
        if sock is self.control:
            self.control_packet(ch, data, peer)
        else:
            self.serial_packet(ch, data, peer)

    def control_packet(self, ch, data, peer):
        assert int.from_bytes(data[16:20], "big") == len(data) - 16
        assert data[20] == 1, "expected host request"
        if len(data) == 128:
            reply = ch.reply(96)
            reply[19:21] = b"\x50\x02"
            reply[22:24] = data[22:24]
            ch.app = data[96:112]
            ch.token = data[26:28] + b"\x64\x38\x72\xf5"
            ch.authorized = False
            ch.claimed = False
            reply[26:32] = ch.token
            if data[64:80] != USER or data[80:96] != PASSWORD:
                self.events.append("rejected")
                ch.token = b""
                reply[48:52] = bytes.fromhex("ff ff ff fe")
            else:
                self.events.append("login")
                reply[64:67] = b"LAN"
            self.control.sendto(reply, peer)
            return
        assert ch.token and data[26:32] == ch.token, "missing authentication token"
        if len(data) == 64:
            action = data[21]
            if action == 1:
                ch.claimed = False
                return
            assert action in (2, 5), "unknown auth request"
            if action == 2:
                ch.authorized = True
            else:
                assert ch.authorized, "token confirmation before authentication"
            reply = ch.reply(64)
            reply[19:32] = data[19:32]
            reply[20] = 2
            self.control.sendto(reply, peer)
            if action == 2:
                cap = ch.reply(168)
                cap[19:22] = bytes.fromhex("98 02 02")
                cap[26:32] = ch.token
                cap[64:66] = b"\0\1"
                cap[66:82] = GUID
                cap[82:82 + len(self.name)] = self.name
                cap[114:124] = b"ICOM_AUDIO"
                cap[146:156] = bytes.fromhex("3f 3f 00 01 ff 01 ff 01 01 01")
                cap[148] = self.addr
                self.control.sendto(cap, peer)
            return
        assert len(data) == 144 and data[21] == 3 and ch.authorized, "invalid stream claim"
        assert data[32:48] == GUID, "wrong capabilities identifier"
        assert data[96:112] == USER, "incorrect stream owner"
        ch.serial_port = int.from_bytes(data[124:128], "big")
        assert ch.serial_port in range(1, 65536), "invalid client CI-V port"
        # Even CAT-only clients advertise a supported receive format in the claim.
        assert data[112:115] == bytes([1, 0, 4]), "expected receive-only LPCM negotiation"
        assert int.from_bytes(data[116:120], "big") == 16000, "unexpected RX sample rate"
        audio_port = int.from_bytes(data[128:132], "big")
        assert 0 < audio_port <= 65535 and audio_port != ch.serial_port, "invalid audio port"
        self.events.append("claim")
        ch.claimed = True
        # The radio advertises remote ports in status and identifies the stream owner
        # in a separate connection-info broadcast (example captured on IC-705).
        status = ch.reply(80)
        status[19:22] = bytes.fromhex("40 02 03")
        status[26:32] = ch.token
        status[32:48] = GUID
        struct.pack_into(">H", status, 66, self.serial.getsockname()[1])
        struct.pack_into(">H", status, 70, self.port + 2)
        if self.behavior not in ("owner-only", "rotate-owner"):
            self.control.sendto(status, peer)
        if self.behavior == "status-port":
            return
        if self.behavior == "rotate-owner":
            # On a subsequent login the IC-705 can reassign session identifiers
            # in its ownership reply. The request tag still binds that login.
            ch.previous_ids = ch.client + ch.radio
            ch.radio = b"new!"
            ch.client = b"sid!"
            ch.token = ch.token[:2] + b"abcd"
        info = ch.reply(144)
        info[19:21] = b"\x80\x03"
        info[26:32] = ch.token
        info[32:48] = GUID
        info[64:64 + len(self.name)] = self.name
        info[96] = 1
        info[100:116] = ch.app
        info[134:138] = socket.inet_aton("127.0.0.1")
        if self.behavior == "rotate-owner":
            # Wait for an old-ID keepalive so every run exercises the transition.
            ch.pending_owner_reply = bytes(info)
        else:
            self.control.sendto(info, peer)

    def serial_packet(self, ch, data, peer):
        # Control and serial UDP sockets can deliver teardown in either order.
        if len(data) == 22 and data[16:19] == bytes.fromhex("c0 01 00") and data[21] == 0:
            ch.opened = False
            return
        assert any(s.claimed and s.serial_port == peer[1] for s in self.sessions.values()), (
            "serial data before login and claim or from unadvertised client port")
        if len(data) == 22 and data[16:19] == bytes.fromhex("c0 01 00"):
            assert data[21] == 5
            ch.opened = True
            return
        assert ch.opened, "CI-V command before serial open"
        assert data[16:19] == bytes([0xc1, len(data) - 21, 0]), "wrong serial payload length"
        frame = data[21:]
        assert frame.startswith(b"\xfe\xfe") and frame[-1] == 0xfd
        assert frame[2] in (self.addr, 0) and frame[3] == 0xe0
        # Echo the command, then separately send the addressed response.
        def send(frame):
            reply = ch.reply(21 + len(frame))
            reply[16:19] = bytes([0xc1, len(frame), 0])
            struct.pack_into(">H", reply, 19, ch.inner)
            ch.inner = (ch.inner + 1) % 65536
            reply[21:] = frame
            self.serial.sendto(reply, peer)

        send(frame)
        cmd = frame[4:-1]
        if cmd == bytes.fromhex("19 00"):
            self.events.append("id")
            identity = 0x94 if self.behavior == "wrong-id" else self.addr
            answer = cmd + bytes([identity])
        elif cmd == b"\x03":
            self.events.append("frequency")
            # A non-decimal BCD nibble must never become a plausible frequency.
            answer = bytes.fromhex("03 ff 40 07 14 00") if self.behavior == "bad-bcd" else FREQ_REPLY
        elif cmd == b"\x26\0":
            self.events.append("mode-read")
            answer = cmd + self.mode
        elif cmd.startswith(b"\x26\0"):
            # Apply to selected VFO, USB, DATA on; preserve the filter selected by the radio.
            assert cmd == bytes.fromhex("26 00 01 01 02"), "wrong USB-D or filter"
            self.events.append("mode-write")
            if self.behavior != "ignore-mode":
                self.mode = cmd[2:]
            answer = b"\xfb"
        else:
            raise AssertionError("unexpected CI-V command " + cmd.hex(" "))
        send(b"\xfe\xfe" + bytes([frame[3], self.addr]) + answer + b"\xfd")


def check_client(client, *, behavior="normal", password="RadioTest1", model=3085,
                 change=False, expected=0, events=(), cancel_ms=None):
    radio = Radio(model=model, behavior=behavior)
    worker = threading.Thread(target=radio.serve)
    worker.start()
    try:
        command = [client, str(radio.port), str(model), str(int(change))]
        if cancel_ms is not None:
            command.append(str(cancel_ms))
        result = subprocess.run(command, input=password + "\n", capture_output=True, text=True, timeout=25)
    finally:
        radio.stop()
        worker.join()
        radio.close()
    if radio.error:
        raise radio.error
    assert password not in (result.stdout + result.stderr), "credential appeared in output"
    assert result.returncode == 0, "native test driver failed"
    fields = result.stdout.strip().split()
    assert len(fields) == 2, "unexpected native output"
    got = int(fields[0])
    assert got == expected, f"{behavior} model {model} expected status {expected}, got {got}, events {radio.events}"
    if got == 0:
        assert float(fields[1]) == 14074000
    assert radio.events == list(events), f"unexpected wire operations: {radio.events}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--serve", type=int, metavar="PORT")
    mode.add_argument("--client", metavar="TEST_CLIENT")
    args = parser.parse_args()
    if args.serve is not None:
        with contextlib.closing(Radio(args.serve)) as radio:
            print(f"IC-705 test peer ready on 127.0.0.1:{radio.port}", flush=True)
            try:
                radio.serve()
            except KeyboardInterrupt:
                pass
            if radio.error:
                raise radio.error
        return
    probe = ("login", "claim", "id", "frequency")
    for model in MODELS:
        check_client(args.client, model=model, events=probe)
    check_client(args.client, behavior="status-port", events=probe)
    check_client(args.client, behavior="owner-only", events=probe)
    check_client(args.client, behavior="rotate-owner", events=probe)
    mode = probe + ("mode-read", "mode-write", "mode-read")
    check_client(args.client, change=True, events=mode)
    check_client(args.client, change=True, behavior="already-usb-d", events=probe + ("mode-read",))
    check_client(args.client, change=True, behavior="ignore-mode", expected=5, events=mode + ("mode-read",))
    check_client(args.client, behavior="bad-bcd", expected=7, events=probe)
    check_client(args.client, password="Incorrect123", expected=3, events=("rejected",))
    check_client(args.client, behavior="wrong-model", change=True, expected=4, events=("login",))
    check_client(args.client, behavior="wrong-id", change=True, expected=4,
                 events=("login", "claim", "id"))
    check_client(args.client, behavior="silent", expected=2)
    check_client(args.client, behavior="silent", cancel_ms=60, expected=6)
    print("Icom LAN wire tests passed")


if __name__ == "__main__":
    main()
