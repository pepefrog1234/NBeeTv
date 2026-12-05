// Icom's LAN control and virtual CI-V serial streams. Wire layout reference:
// https://github.com/prstoetzer/CardSat/blob/main/docs/interfaces/ICOM_LAN_PROTOCOL.md
#include "icom_civ.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <future>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace nbtv::icom {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Status = nbtv_icom_lan_status;
using Bytes = Frame;

struct Operation {
    int (*cancelled)(void*);
    void* context;
    Clock::time_point deadline = Clock::now() + 16s;
    void check() const {
        if (cancelled && cancelled(context)) throw NBTV_ICOM_CANCELLED;
        if (Clock::now() >= deadline) throw NBTV_ICOM_TIMEOUT;
    }
};

uint16_t le16(const Bytes& p, size_t i) { return uint16_t(p[i]) | uint16_t(p[i+1]) << 8; }
uint16_t be16(const Bytes& p, size_t i) { return uint16_t(p[i]) << 8 | p[i+1]; }
uint32_t be32(const Bytes& p, size_t i) { return uint32_t(be16(p,i)) << 16 | be16(p,i+2); }
void putLE(Bytes& p, size_t i, uint16_t v) { p[i] = uint8_t(v); p[i+1] = uint8_t(v >> 8); }
void putBE(Bytes& p, size_t i, uint16_t v) { p[i] = uint8_t(v >> 8); p[i+1] = uint8_t(v); }
void putBE32(Bytes& p, size_t i, uint32_t v) { putBE(p,i,uint16_t(v >> 16)); putBE(p,i+2,uint16_t(v)); }

bool validCredential(std::string_view value) {
    return !value.empty() && value.size() <= 16 && std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 32 && c <= 126; });
}

void encodeCredential(Bytes& packet, size_t offset, std::string_view value) {
    // Protocol-defined substitution alphabet for printable ASCII (32 through 126).
    static constexpr uint8_t alphabet[]{
        0x47,0x5d,0x4c,0x42,0x66,0x20,0x23,0x46,0x4e,0x57,0x45,0x3d,0x67,0x76,0x60,0x41,
        0x62,0x39,0x59,0x2d,0x68,0x7e,0x7c,0x65,0x7d,0x49,0x29,0x72,0x73,0x78,0x21,0x6e,
        0x5a,0x5e,0x4a,0x3e,0x71,0x2c,0x2a,0x54,0x3c,0x3a,0x63,0x4f,0x43,0x75,0x27,0x79,
        0x5b,0x35,0x70,0x48,0x6b,0x56,0x6f,0x34,0x32,0x6c,0x30,0x61,0x6d,0x7b,0x2f,0x4b,
        0x64,0x38,0x2b,0x2e,0x50,0x40,0x3f,0x55,0x33,0x37,0x25,0x77,0x24,0x26,0x74,0x6a,
        0x28,0x53,0x4d,0x69,0x22,0x5c,0x44,0x31,0x36,0x58,0x3b,0x7a,0x51,0x5f,0x52};
    for (size_t i = 0; i < value.size(); ++i) {
        unsigned c = static_cast<unsigned char>(value[i]) + static_cast<unsigned>(i);
        if (c > 126) c = 32 + c % 127;
        packet[offset+i] = alphabet[c-32];
    }
}

bool hostname(std::string_view name) {
    if (name.empty() || name.size() > 253 || name.find_first_not_of(".0123456789") == name.npos) return false;
    if (name.ends_with('.')) name.remove_suffix(1);
    while (!name.empty()) {
        const auto dot = name.find('.');
        const auto label = name.substr(0,dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        for (const char c : label) if (!(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '-') return false;
        if (dot == name.npos) return true;
        name.remove_prefix(dot+1);
    }
    return false;
}

in_addr resolve(const std::string& host, const Operation& op) {
#if defined(_WIN32)
    static const bool started = [] { WSADATA data{}; return WSAStartup(MAKEWORD(2,2), &data) == 0; }();
    if (!started) throw NBTV_ICOM_PROTOCOL_ERROR;
#endif
    in_addr ip{};
    if (inet_pton(AF_INET, host.c_str(), &ip) == 1) return ip;
    if (!hostname(host)) throw NBTV_ICOM_INVALID;
    // Resolver owns all its inputs. A cancelled DNS lookup cannot open a socket or send credentials.
    static std::atomic<int> active{0};
    if (active.fetch_add(1) >= 4) { --active; throw NBTV_ICOM_TIMEOUT; }
    std::promise<std::optional<in_addr>> done;
    auto future = done.get_future();
    try {
        std::thread([host, done=std::move(done)]() mutable {
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            addrinfo* list = nullptr;
            std::optional<in_addr> found;
            if (getaddrinfo(host.c_str(), nullptr, &hints, &list) == 0 && list) {
                found = reinterpret_cast<const sockaddr_in*>(list->ai_addr)->sin_addr;
                freeaddrinfo(list);
            }
            done.set_value(found);
            --active;
        }).detach();
    } catch (...) { --active; throw; }
    const auto limit = Clock::now()+2500ms;
    while (future.wait_for(15ms) != std::future_status::ready) {
        op.check();
        if (Clock::now() >= limit) throw NBTV_ICOM_TIMEOUT;
    }
    op.check();
    if (auto found = future.get()) return *found;
    throw NBTV_ICOM_TIMEOUT;
}

#if defined(_WIN32)
using Socket = SOCKET;
constexpr Socket invalidSocket = INVALID_SOCKET;
void closeSocket(Socket fd) { closesocket(fd); }
#else
using Socket = int;
constexpr Socket invalidSocket = -1;
void closeSocket(Socket fd) { close(fd); }
#endif

class Channel {
public:
    Channel() = default;
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;
    ~Channel() { if (fd_ != invalidSocket) closeSocket(fd_); }
    void open(in_addr address) {
        fd_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (fd_ == invalidSocket) throw NBTV_ICOM_PROTOCOL_ERROR;
#if defined(_WIN32)
        u_long on = 1;
        if (ioctlsocket(fd_, FIONBIO, &on) != 0) throw NBTV_ICOM_PROTOCOL_ERROR;
#else
        if (fcntl(fd_, F_SETFL, O_NONBLOCK) != 0 || fcntl(fd_, F_SETFD, FD_CLOEXEC) != 0) throw NBTV_ICOM_PROTOCOL_ERROR;
#endif
        sockaddr_in local{};
        local.sin_family = AF_INET;
        if (bind(fd_, reinterpret_cast<const sockaddr*>(&local), sizeof local) != 0) throw NBTV_ICOM_PROTOCOL_ERROR;
        socklen_t n = sizeof local;
        if (getsockname(fd_, reinterpret_cast<sockaddr*>(&local), &n) != 0) throw NBTV_ICOM_PROTOCOL_ERROR;
        localPort = ntohs(local.sin_port);
        peer_.sin_family = AF_INET;
        peer_.sin_addr = address;
        localId = (uint32_t(std::random_device{}()) & 0xffff0000u) | localPort;
    }
    void target(uint16_t port) {
        peer_.sin_port = htons(port);
        if (connect(fd_, reinterpret_cast<const sockaddr*>(&peer_), sizeof peer_) != 0) throw NBTV_ICOM_TIMEOUT;
    }
    Bytes header(size_t size, uint16_t type = 0, uint16_t seq = 0) const {
        Bytes p(size, 0);
        putLE(p,0,static_cast<uint16_t>(size)); putLE(p,4,type); putLE(p,6,seq);
        putBE32(p,8,localId); putBE32(p,12,remoteId);
        return p;
    }
    void sendPacket(const Bytes& p) const {
        const auto n = send(fd_, reinterpret_cast<const char*>(p.data()), static_cast<int>(p.size()), 0);
        if (n < 0 || static_cast<size_t>(n) != p.size()) throw NBTV_ICOM_TIMEOUT;
    }
    void tracked(Bytes p) {
        putLE(p,6,nextSeq_++);
        sendPacket(p);
        if (history_.size() == 64) history_.pop_front();
        history_.push_back(std::move(p));
    }
    void repeatHandshake(uint16_t type) const {
        const auto p = header(16,type,type == 6 ? 1 : 0);
        sendPacket(p); sendPacket(p);
    }
    void forgetLogin() {
        std::erase_if(history_, [](const Bytes& p) { return p.size() == 128; });
    }
    bool receive(Bytes& p, bool waitingForOwner = false) {
        std::array<uint8_t,4096> bytes;
        const auto n = recv(fd_,reinterpret_cast<char*>(bytes.data()),static_cast<int>(bytes.size()),0);
        if (n < 16 || size_t(n) == bytes.size()) return false;
        p.assign(bytes.begin(), bytes.begin()+n);
        // A few radios leave the first length byte zero on ping packets.
        const bool shortPing = n == 21 && p[0] == 0 && le16(p,4) == 7;
        if ((!shortPing && le16(p,0) != n) || le16(p,2) || !be32(p,8) || !be32(p,12)) return false;
        // An ownership response may renegotiate both session IDs. Its consumer verifies the
        // radio GUID/model, unique client name and authentication correlation before accepting it.
        if (waitingForOwner && p.size() == 144 && le16(p,4) == 0 && p[96] == 1) return true;
        if (be32(p,12) != localId || (remoteId && be32(p,8) != remoteId)) return false;
        return true;
    }
    void recoverSerialGap(const Bytes& p) {
        if (le16(p,4) != 0) return;
        const uint16_t seq = le16(p,6);
        if (lastReceived_) {
            const uint16_t gap = static_cast<uint16_t>(seq-*lastReceived_);
            if (!gap || gap >= 0x8000) return; // duplicate or late delivery
            // A lost CI-V reply is usually followed by an idle packet. Request the missing UDP
            // sequence instead of issuing a second radio command (especially after a mode write).
            if (gap <= 8) {
                for (uint16_t i=1; i<gap; ++i) sendPacket(header(16,1,static_cast<uint16_t>(*lastReceived_+i)));
            }
        }
        lastReceived_ = seq;
    }
    bool maintenance(const Bytes& p) {
        const auto type = le16(p,4);
        if (type == 7 && p.size() == 21) {
            if (!p[16]) {
                auto answer = header(21,7,le16(p,6));
                answer[16] = 1; std::copy(p.begin()+17,p.end(),answer.begin()+17);
                sendPacket(answer);
            }
            return true;
        }
        if (type == 1 && p.size() >= 16) {
            // Resend only sequence numbers still in the negotiated stream's short history.
            auto resend = [&](uint16_t start, uint16_t end) {
                for (const auto& saved : history_) {
                    const auto seq = le16(saved,6);
                    if (uint16_t(seq-start) <= uint16_t(end-start)) sendPacket(saved);
                }
            };
            if (p.size() == 16) resend(le16(p,6), le16(p,6));
            else for (size_t i=16; i+4<=std::min<size_t>(p.size(),48); i+=4) resend(le16(p,i),le16(p,i+2));
            return true;
        }
        return p.size() == 16 && type == 0;
    }
    void keepAlive() {
        if (!established) return;
        const auto now = Clock::now();
        if (now >= nextIdle_) { tracked(header(16)); nextIdle_ = now+150ms; }
        if (now >= nextPing_) {
            auto p = header(21,7,pingSeq_++);
            putBE32(p,17,static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count()));
            sendPacket(p); nextPing_ = now+500ms;
        }
    }
    uint16_t localPort = 0;
    uint32_t localId = 0, remoteId = 0;
    bool established = false;
    void started() { established = true; nextIdle_ = Clock::now()+150ms; nextPing_ = Clock::now()+500ms; }
private:
    Socket fd_ = invalidSocket;
    sockaddr_in peer_{};
    uint16_t nextSeq_ = 1, pingSeq_ = 0;
    std::deque<Bytes> history_;
    std::optional<uint16_t> lastReceived_;
    Clock::time_point nextIdle_, nextPing_;
};

std::string fieldText(const Bytes& p, size_t offset, size_t width) {
    auto begin = p.begin()+offset;
    const auto end = std::find(begin,begin+width,0);
    return {begin,end};
}

class Session {
public:
    Session(const Operation& op, Radio radio) : op_(op), radio_(radio) {
        char label[16];
        std::snprintf(label,sizeof label,"NBeeTV-%08x",static_cast<unsigned>(std::random_device{}()));
        clientName_ = label;
    }
    ~Session() {
        // Even a failed identity check must release an authenticated station.
        try { if (serialOpen_) serialCommand(false); } catch (...) {}
        try { if (serial_.remoteId) serial_.repeatHandshake(5); } catch (...) {}
        try {
            if (authenticated_) {
                token(1);
                // Give the radio a short opportunity to acknowledge or request retransmission of logout.
                const auto until = Clock::now()+350ms;
                Bytes answer;
                while (Clock::now() < until && !(op_.cancelled && op_.cancelled(op_.context))) {
                    if (control_.receive(answer)) {
                        if (answer.size() == 64 && answer[21] == 1 && authenticatedPacket(answer)) break;
                        control_.maintenance(answer);
                    } else std::this_thread::sleep_for(8ms);
                }
            }
        } catch (...) {}
        try { if (control_.remoteId) control_.repeatHandshake(5); } catch (...) {}
    }

    void login(in_addr ip, int port, std::string_view username, std::string_view password) {
        op_.check();
        control_.open(ip);
        control_.target(static_cast<uint16_t>(port));
        handshake(control_);
        const auto tag = static_cast<uint16_t>(std::random_device{}());
        auto request = controlPacket(128,0);
        putBE(request,26,tag);
        encodeCredential(request,64,username);
        encodeCredential(request,80,password);
        std::copy(clientName_.begin(),clientName_.end(),request.begin()+96);
        control_.tracked(std::move(request));
        wait(control_,[&](const Bytes& p) {
            if (p.size() != 96 || le16(p,4) != 0 || be16(p,26) != tag) return false;
            if (be32(p,48)) throw NBTV_ICOM_AUTH;
            if (be32(p,28) == 0) throw NBTV_ICOM_PROTOCOL_ERROR;
            std::copy_n(p.begin()+26,auth_.size(),auth_.begin());
            authenticated_ = true;
            return true;
        });
        control_.forgetLogin();
        token(2);
        token(5);
        bool confirmed = false, identified = false;
        wait(control_,[&](const Bytes& p) {
            if (le16(p,4) != 0 || p.size() < 32 || !authenticatedPacket(p)) return false;
            if (p.size() == 64 && p[21] == 5) {
                if (be32(p,48) != 0) throw NBTV_ICOM_AUTH;
                confirmed = true;
            }
            if (p.size() >= 168 && (p.size()-66) % 102 == 0) {
                // Capabilities contain one 102-byte entry per radio. Use exactly one matching model/CI-V address.
                int matches = 0;
                for (size_t at = 66; at + 102 <= p.size(); at += 102) {
                    if (fieldText(p,at+16,32) == radio_.name && p[at+82] == radio_.address) {
                        std::copy_n(p.begin()+at,guid_.size(),guid_.begin());
                        ++matches;
                    }
                }
                if (matches != 1) throw NBTV_ICOM_MODEL_MISMATCH;
                identified = true;
            }
            return confirmed && identified;
        });

        // A LAN server may report an existing owner immediately after capabilities.
        // checkControl rejects a station occupied by another client before requesting its stream.
        try { wait(control_,[](const Bytes& p) { return p.size() == 144; },80ms); }
        catch (Status e) { if (e != NBTV_ICOM_TIMEOUT) throw; }
        op_.check();
        // ConnInfo requires valid local stream ports and a receive format even for CAT-only clients.
        // Reserve the advertised audio port for the duration of login; never connect to the radio's audio port.
        serial_.open(ip);
        audioReservation_.open(ip);
        auto stream = controlPacket(144,3);
        std::copy(guid_.begin(),guid_.end(),stream.begin()+32);
        std::copy_n(radio_.name,std::strlen(radio_.name),stream.begin()+64);
        encodeCredential(stream,96,username);
        stream[112] = 1; // RX format negotiated, TX disabled. Only CI-V will be opened.
        stream[114] = 4;
        putBE32(stream,116,16000);
        putBE32(stream,124,serial_.localPort);
        putBE32(stream,128,audioReservation_.localPort);
        putBE32(stream,132,100);
        stream[136] = 1;
        control_.tracked(std::move(stream));
        uint16_t serialPort = 0;
        auto claimReply = [&](const Bytes& p) {
            if (le16(p,4) != 0) return false;
            if (p.size() == 80 && authenticatedPacket(p) && !be32(p,48) && !p[64]) {
                serialPort = be16(p,66);
                return serialPort != 0;
            }
            if (p.size() == 144 && p[96] == 1 && p[20] == 3 && be32(p,28) &&
                std::equal(guid_.begin(),guid_.end(),p.begin()+32) && fieldText(p,64,32) == radio_.name &&
                fieldText(p,100,16) == clientName_ && std::equal(auth_.begin(), auth_.begin()+2, p.begin()+26)) {
                control_.remoteId = be32(p,8); control_.localId = be32(p,12);
                std::copy_n(p.begin()+26,auth_.size(),auth_.begin());
                if (!serialPort) serialPort = static_cast<uint16_t>(port+1);
                return true;
            }
            return false;
        };
        wait(control_,claimReply,2400ms,true);
        // Status (negotiated port) and ownership (possibly rotated token) can arrive separately, in either order.
        try { wait(control_,claimReply,90ms,true); } catch (Status e) { if (e != NBTV_ICOM_TIMEOUT) throw; }
        op_.check();
        serial_.target(serialPort);
        handshake(serial_);
        serialCommand(true);
        serialOpen_ = true;
    }

    Frame transact(const Frame& command) {
        op_.check();
        if (command.size() < 6 || command.size() > 80 || command[2] != radio_.address || command[3] != 0xe0) throw NBTV_ICOM_PROTOCOL_ERROR;
        auto p = serial_.header(21+command.size());
        p[16] = 0xc1;
        putLE(p,17,static_cast<uint16_t>(command.size()));
        putBE(p,19,civSeq_++);
        std::copy(command.begin(),command.end(),p.begin()+21);
        serial_.tracked(std::move(p));
        Frame result, pending;
        try {
            wait(serial_,[&](const Bytes& packet) {
                if (le16(packet,4) != 0 || packet.size() < 22 || packet[16] != 0xc1 || le16(packet,17) != packet.size()-21) return false;
                const auto seq = le16(packet,6);
                if (std::find(received_.begin(),received_.end(),seq) != received_.end()) return false;
                received_.push_back(seq);
                if (received_.size() > 64) received_.pop_front();
                pending.insert(pending.end(),packet.begin()+21,packet.end());
                for (auto end = std::find(pending.begin(),pending.end(),0xfd); end != pending.end(); end = std::find(pending.begin(),pending.end(),0xfd)) {
                    Frame frame(pending.begin(),end+1);
                    pending.erase(pending.begin(),end+1);
                    if (frame.size() < 6 || frame[0] != 0xfe || frame[1] != 0xfe || frame[2] != command[3] || frame[3] != command[2]) continue;
                    const bool writingMode = command[4] == 0x26 && command.size() > 8;
                    const bool ack = frame.size() == 6 && (frame[4] == 0xfa || (writingMode && frame[4] == 0xfb));
                    if (ack || (!writingMode && frame[4] == command[4])) { result = std::move(frame); return true; }
                }
                if (pending.size() > 512) pending.clear();
                return false;
            },1800ms);
        } catch (Status error) {
            if (error != NBTV_ICOM_TIMEOUT) throw;
            op_.check(); // run_civ may still confirm the radio's mode after a missing ACK.
        }
        return result;
    }
private:
    bool authenticatedPacket(const Bytes& p) const {
        return p.size() >= 32 && std::equal(auth_.begin(),auth_.end(),p.begin()+26);
    }
    template<typename Accept>
    void wait(Channel& stream, Accept accept, std::chrono::milliseconds duration = 2400ms, bool waitingForOwner = false) {
        const auto until = Clock::now()+duration;
        Bytes p;
        for (;;) {
            op_.check();
            if (Clock::now() >= until) throw NBTV_ICOM_TIMEOUT;
            control_.keepAlive();
            serial_.keepAlive();
            // Control pings and disconnects keep arriving while the serial stream is active.
            if (&stream == &serial_) {
                for (int i=0; i<12 && control_.receive(p); ++i) checkControl(control_,p);
            }
            for (int i=0; i<16 && stream.receive(p,waitingForOwner); ++i) {
                if (&stream == &serial_ && serial_.established) serial_.recoverSerialGap(p);
                if (!checkControl(stream,p) && accept(p)) return;
            }
            std::this_thread::sleep_for(6ms);
        }
    }
    bool checkControl(Channel& channel, const Bytes& p) {
        if (p.size() == 16 && le16(p,4) == 5) throw NBTV_ICOM_PROTOCOL_ERROR;
        if (&channel == &control_ && p.size() == 144 && le16(p,4) == 0 && p[20] == 3 && p[96] != 0 &&
            authenticated_ && authenticatedPacket(p) && fieldText(p,64,32) == radio_.name && fieldText(p,100,16) != clientName_) {
            throw NBTV_ICOM_PROTOCOL_ERROR;
        }
        if (&channel == &control_ && p.size() == 80 && le16(p,4) == 0 && authenticated_ && authenticatedPacket(p)) {
            if (be32(p,48)) throw NBTV_ICOM_PROTOCOL_ERROR;
            if (p[64] == 1) throw NBTV_ICOM_PROTOCOL_ERROR;
        }
        return channel.maintenance(p);
    }
    void handshake(Channel& ch) {
        for (const uint16_t type : {3,6}) {
            bool received = false;
            for (int n=0; n<3 && !received; ++n) {
                op_.check();
                ch.repeatHandshake(type);
                try {
                    wait(ch,[&](const Bytes& p) {
                        if (p.size() != 16 || le16(p,4) != (type == 3 ? 4 : 6)) return false;
                        if (type == 3) ch.remoteId = be32(p,8);
                        return true;
                    },550ms);
                    received = true;
                } catch (Status error) {
                    if (error != NBTV_ICOM_TIMEOUT || n == 2) throw;
                }
            }
        }
        ch.started();
    }
    Bytes controlPacket(size_t size, uint8_t kind) {
        auto p = control_.header(size);
        putBE32(p,16,static_cast<uint32_t>(size-16));
        p[20] = 1; p[21] = kind;
        putBE(p,22,authSeq_++);
        std::copy(auth_.begin(),auth_.end(),p.begin()+26);
        return p;
    }
    void token(uint8_t action) {
        auto p = controlPacket(64,action);
        putBE(p,36,0x0798);
        control_.tracked(std::move(p));
    }
    void serialCommand(bool open) {
        auto p = serial_.header(22);
        p[16] = 0xc0; p[17] = 1;
        putBE(p,19,civSeq_++);
        p[21] = open ? 5 : 0;
        serial_.tracked(std::move(p));
    }
    const Operation& op_;
    Radio radio_;
    Channel control_, serial_, audioReservation_;
    std::string clientName_;
    std::array<uint8_t,6> auth_{};
    std::array<uint8_t,16> guid_{};
    uint16_t authSeq_ = 0, civSeq_ = 0;
    bool authenticated_ = false, serialOpen_ = false;
    std::deque<uint16_t> received_;
};
} // namespace
} // namespace nbtv::icom

extern "C" nbtv_icom_lan_status nbtv_icom_lan_run(const char* host, int port, const char* username, const char* password,
                                                  int model, int change_mode, int (*should_cancel)(void*), void* context, double* frequency_hz) {
    using namespace nbtv::icom;
    if (frequency_hz) *frequency_hz = 0;
    if (!host || !username || !password || port < 1 || port > 65534 || (change_mode != 0 && change_mode != 1) ||
        !validCredential(username) || !validCredential(password)) return NBTV_ICOM_INVALID;
    try {
        const auto radio = selectedRadio(model);
        Operation op{should_cancel,context};
        op.check();
        const auto ip = resolve(host,op);
        Session session(op,radio);
        session.login(ip,port,username,password);
        double hz = 0;
        const auto status = run_civ(model,change_mode != 0,[&](const Frame& cmd) { return session.transact(cmd); },hz);
        if (status == NBTV_ICOM_OK && frequency_hz) *frequency_hz = hz;
        return status;
    } catch (Status status) { return status; }
      catch (...) { return NBTV_ICOM_PROTOCOL_ERROR; }
}
