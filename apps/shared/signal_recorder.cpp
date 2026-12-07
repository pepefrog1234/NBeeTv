#include "signal_recorder.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <new>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {
namespace fs = std::filesystem;
constexpr size_t capacity = 48000 * 8; // eight seconds between capture and disk
constexpr uint64_t max_samples = (uint64_t(UINT32_MAX) - 36) / 2;
std::atomic<unsigned> serial{0};

void put32(unsigned char* p, uint32_t n) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<unsigned char>(n >> (i * 8));
}

bool header(FILE* f, uint32_t bytes) {
    std::array<unsigned char, 44> h{};
    std::memcpy(h.data(), "RIFF", 4);
    put32(&h[4], bytes + 36);
    std::memcpy(&h[8], "WAVEfmt ", 8);
    put32(&h[16], 16);
    h[20] = 1; h[22] = 1;
    put32(&h[24], 48000); put32(&h[28], 96000);
    h[32] = 2; h[34] = 16;
    std::memcpy(&h[36], "data", 4);
    put32(&h[40], bytes);
    return std::fwrite(h.data(), 1, h.size(), f) == h.size();
}

bool publish(const fs::path& from, const fs::path& to) {
#ifdef _WIN32
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
#else
    std::error_code ec;
    fs::rename(from, to, ec);
    return !ec;
#endif
}
}

struct nbtv_signal_recorder {
    std::atomic<int> state{NBTV_SIGNAL_IDLE}, pushes{0};
    std::atomic<uint64_t> consumed{0}, produced{0};
    std::atomic<unsigned> generation{0};
    std::atomic<bool> overrun{false};
    std::vector<float> ring;
    fs::path target, staging;
    std::thread writer;

    void run(FILE* file) {
        uint64_t pos = 0;
        std::array<unsigned char, 8192> pcm{};
        int result = NBTV_SIGNAL_SAVED;
        while (result == NBTV_SIGNAL_SAVED) {
            // Once disabled, old producers must finish publishing before the final drain.
            const bool finished = state.load() != NBTV_SIGNAL_RECORDING && pushes.load() == 0;
            const uint64_t ready = produced.load();
            if (pos == max_samples && ready > pos) { result = NBTV_SIGNAL_SIZE; break; }
            const auto n = static_cast<size_t>(std::min({ready - pos, uint64_t(pcm.size() / 2), max_samples - pos}));
            if (n == 0) {
                if (finished) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
                continue;
            }
            for (size_t i = 0; i < n; ++i) {
                const float x = ring[(pos + i) % capacity];
                const float clipped = std::clamp(std::isfinite(x) ? x : 0.f, -1.f, 32767.f / 32768);
                const auto value = static_cast<uint16_t>(std::lrint(clipped * 32768));
                pcm[2 * i] = static_cast<unsigned char>(value);
                pcm[2 * i + 1] = static_cast<unsigned char>(value >> 8);
            }
            if (std::fwrite(pcm.data(), 2, n, file) != n) { result = NBTV_SIGNAL_IO; break; }
            pos += n;
            consumed.store(pos);
        }
        state.store(NBTV_SIGNAL_FINISHING);
        while (pushes.load() != 0) std::this_thread::yield();
        if (overrun.load() && result == NBTV_SIGNAL_SAVED) result = NBTV_SIGNAL_OVERRUN;
        if (!pos && result == NBTV_SIGNAL_SAVED) result = NBTV_SIGNAL_NO_SAMPLES;
        if (pos && result == NBTV_SIGNAL_OVERRUN) result = NBTV_SIGNAL_SAVED_OVERRUN;
        if (pos && result == NBTV_SIGNAL_SIZE) result = NBTV_SIGNAL_SAVED_LIMIT;
        if (result >= NBTV_SIGNAL_SAVED && (std::fseek(file, 0, SEEK_SET) || !header(file, static_cast<uint32_t>(pos * 2))))
            result = NBTV_SIGNAL_IO;
        if (std::fclose(file) != 0) result = NBTV_SIGNAL_IO;
        if (result >= NBTV_SIGNAL_SAVED && !publish(staging, target)) result = NBTV_SIGNAL_IO;
        if (result < NBTV_SIGNAL_SAVED) { std::error_code ignored; fs::remove(staging, ignored); }
        state.store(result);
    }
};

nbtv_signal_recorder* nbtv_signal_create() { return new(std::nothrow) nbtv_signal_recorder(); }
int nbtv_signal_state(const nbtv_signal_recorder* r) { return r ? r->state.load() : NBTV_SIGNAL_IDLE; }
void nbtv_signal_stop(nbtv_signal_recorder* r) {
    if (!r) return;
    int active = NBTV_SIGNAL_RECORDING;
    r->state.compare_exchange_strong(active, NBTV_SIGNAL_FINISHING);
}
void nbtv_signal_end_stream(nbtv_signal_recorder* r) {
    if (r && r->produced.load() > 0) nbtv_signal_stop(r);
}
int nbtv_signal_finish(nbtv_signal_recorder* r) {
    if (!r) return NBTV_SIGNAL_IDLE;
    nbtv_signal_stop(r);
    if (r->writer.joinable()) r->writer.join();
    return r->state.load();
}
void nbtv_signal_destroy(nbtv_signal_recorder* r) {
    nbtv_signal_finish(r);
    delete r;
}

int nbtv_signal_start(nbtv_signal_recorder* r, const char* path) {
    if (!r || !path || !*path) return NBTV_SIGNAL_IO;
    if (r->state == NBTV_SIGNAL_RECORDING || r->state == NBTV_SIGNAL_FINISHING) return NBTV_SIGNAL_IO;
    if (r->writer.joinable()) r->writer.join();
    FILE* f = nullptr;
    try {
        r->ring.resize(capacity);
        r->target = fs::path(std::u8string(path, path + std::strlen(path)));
        r->staging = r->target;
        r->staging += ".part-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
                    + "-" + std::to_string(serial++);
#ifdef _WIN32
        f = _wfopen(r->staging.c_str(), L"wbx");
#else
        f = std::fopen(r->staging.c_str(), "wbx");
#endif
        if (!f) return NBTV_SIGNAL_IO;
        if (header(f, 0)) {
            ++r->generation;
            r->produced = 0; r->consumed = 0; r->overrun = false;
            r->state = NBTV_SIGNAL_RECORDING;
            r->writer = std::thread([r, f]{ r->run(f); });
            return NBTV_SIGNAL_RECORDING;
        }
    } catch (...) { /* Return a C error, including thread/allocation failures. */ }
    r->state = NBTV_SIGNAL_IO;
    if (f) { std::fclose(f); std::error_code ignored; fs::remove(r->staging, ignored); }
    return NBTV_SIGNAL_IO;
}

void nbtv_signal_push(nbtv_signal_recorder* r, const float* data, size_t count) {
    if (!r || !count || !data) return;
    const unsigned generation = r->generation.load();
    if (r->state.load() != NBTV_SIGNAL_RECORDING) return;
    ++r->pushes;
    if (r->state.load() == NBTV_SIGNAL_RECORDING && r->generation.load() == generation) {
        const uint64_t p = r->produced.load();
        if (count > capacity - (p - r->consumed.load())) {
            r->overrun = true;
            nbtv_signal_stop(r);
        } else {
            const size_t i = static_cast<size_t>(p % capacity);
            const size_t n = std::min(count, capacity - i);
            std::memcpy(&r->ring[i], data, n * sizeof(float));
            if (n < count) std::memcpy(r->ring.data(), data + n, (count - n) * sizeof(float));
            r->produced.store(p + count);
        }
    }
    --r->pushes;
}
