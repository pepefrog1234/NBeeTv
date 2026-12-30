#pragma once

#include <chrono>
#include <ctime>

struct nbtv_mcp;

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace nbtv::mcp {
// Cache entries and authorization deadlines must both age while asleep.
// Do not use the radio timestamp or a user-adjustable wall clock.
using Age = std::chrono::nanoseconds;
// Only picture expiry uses this clock. A connector fixture can advance it
// independently of the real OAuth grant, HTTP and long-poll deadlines.
nbtv_mcp* start_with_cache_clock(const char* instance, int images, int callsigns, int notify, Age (*clock)());

inline Age elapsed() {
#ifdef _WIN32
    return std::chrono::milliseconds(GetTickCount64());
#elif defined(__APPLE__)
    return Age(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW));
#elif defined(CLOCK_BOOTTIME)
    timespec ts{};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0) return std::chrono::seconds(ts.tv_sec) + Age(ts.tv_nsec);
#endif
    return std::chrono::duration_cast<Age>(std::chrono::steady_clock::now().time_since_epoch());
}
} // namespace nbtv::mcp
