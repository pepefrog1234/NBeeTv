// Standalone receiver for claude_connector.py. No GUI, radio or actual account.
#include "receive_mcp.h"
#include "mcp_clock.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>

namespace {
std::atomic<int64_t> seconds{0};
nbtv::mcp::Age cache_time() { return std::chrono::seconds(seconds.load()); }
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--stdio") return nbtv_mcp_stdio(argv[2]);
    if (argc != 4) return 2;
    std::unique_ptr<nbtv_mcp, decltype(&nbtv_mcp_stop)> service(
        nbtv::mcp::start_with_cache_clock(argv[1], 1, 1, 1, cache_time), nbtv_mcp_stop);
    auto* rx = service.get();
    if (!rx || !nbtv_mcp_http_start(rx, std::atoi(argv[3])) || !nbtv_mcp_claude_start(rx, std::atoi(argv[2]))) return 1;
    const uint8_t rgb[] = {255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255};
    nbtv_mcp_status(rx, 1, 2, 4.5);
    nbtv_mcp_receive(rx, "test-claude", 10, 1, 4.5, "N0CALL", 4, 1, 2, 2, rgb, sizeof rgb);
    int sequence = 0;

    // The parent reads stdout through a private pipe. Never print credentials
    // in diagnostics, pass them on the command line or persist them to disk.
    const auto value = [](const char* s) { return s ? s : ""; };
    for (std::string cmd; std::getline(std::cin, cmd);) {
        if (cmd.starts_with("publish ")) std::cout << nbtv_mcp_claude_publish(rx, cmd.c_str() + 8);
        else if (cmd == "url") std::cout << value(nbtv_mcp_claude_url(rx));
        else if (cmd == "pin") std::cout << value(nbtv_mcp_claude_code(rx));
        else if (cmd == "connected") std::cout << nbtv_mcp_claude_connected(rx);
        else if (cmd.starts_with("days ")) std::cout << nbtv_mcp_claude_set_days(rx, std::atoi(cmd.c_str() + 5));
        else if (cmd.starts_with("cache ")) std::cout << nbtv_mcp_claude_set_cache_minutes(rx, std::atoi(cmd.c_str() + 6));
        else if (cmd.starts_with("advance ")) seconds += std::atoi(cmd.c_str() + 8);
        else if (cmd == "remaining") std::cout << nbtv_mcp_claude_remaining_seconds(rx);
        else if (cmd == "last") std::cout << nbtv_mcp_claude_last_response(rx);
        else if (cmd == "renew") std::cout << nbtv_mcp_claude_renew(rx);
        else if (cmd == "token") std::cout << value(nbtv_mcp_http_token(rx));
        else if (cmd == "rotate") std::cout << nbtv_mcp_http_rotate(rx);
        else if (cmd == "waiting") std::cout << nbtv_mcp_claude_waiting(rx);
        else if (cmd == "revision") nbtv_mcp_receive(rx, "test-claude", 10, 2, 5.5, "N0CALL", 4, 2, 2, 2, rgb, sizeof rgb);
        else if (cmd == "new") {
            const auto id = "test-new-" + std::to_string(++sequence);
            nbtv_mcp_receive(rx, id.c_str(), 2, 2 + sequence, 3.5, "N0CALL", 1, 1, 2, 2, rgb, sizeof rgb);
            std::cout << id;
        }
        else if (cmd == "restrict") nbtv_mcp_permissions(rx, 0, 0, 1);
        else if (cmd == "share") nbtv_mcp_permissions(rx, 1, 1, 1);
        else if (cmd == "start") std::cout << nbtv_mcp_claude_start(rx, std::atoi(argv[2]));
#ifdef __APPLE__
        else if (cmd == "restart") {
            // Simulate a private store in memory. Never send the opaque grant to Python.
            unsigned char state[2048]{};
            size_t used = 0;
            if (!nbtv_mcp_claude_suspend(rx, state, sizeof state, &used)) {
                std::cout << 0;
            } else {
                if (used < 2 || used > sizeof state || nbtv_mcp_claude_url(rx)) return 3;
                service.reset();
                service.reset(nbtv_mcp_start(argv[1], 0, 0, 0));
                rx = service.get();
                constexpr auto origin = "https://radio.example.com";
                const int port = std::atoi(argv[2]);
                if (!rx || nbtv_mcp_claude_resume(rx, "https://other.example.com", port, state, used) ||
                    nbtv_mcp_claude_resume(rx, "https://example.trycloudflare.com", port, state, used) ||
                    nbtv_mcp_claude_resume(rx, origin, 0, state, used) ||
                    nbtv_mcp_claude_resume(rx, origin, std::atoi(argv[3]), state, used) ||
                    nbtv_mcp_claude_resume(rx, origin, port, state, used - 1)) return 4;
                state[0] ^= 0xff;
                if (nbtv_mcp_claude_resume(rx, origin, port, state, used)) return 5;
                state[0] ^= 0xff;
                // Version 2 used the same header with a 24-hour maximum.
                // A long grant must not be accepted under that version. An
                // existing short one must not be extended to the new default.
                unsigned char legacy[2048]{};
                if (used != 536) return 7;
                std::memcpy(legacy, state, used);
                const uint64_t version = 2;
                std::memcpy(legacy, &version, sizeof version);
                if (nbtv_mcp_claude_resume(rx, origin, port, legacy, used)) return 8;
                int64_t savedWall;
                std::memcpy(&savedWall, legacy + 8, sizeof savedWall);
                const int64_t deadline = savedWall + 12LL * 3600 * 1000000000;
                std::memcpy(legacy + 32, &deadline, sizeof deadline);
                if (!nbtv_mcp_claude_resume(rx, origin, port, legacy, used)) return 9;
                const auto seconds = nbtv_mcp_claude_remaining_seconds(rx);
                if (seconds < 12 * 3600 - 60 || seconds > 12 * 3600) return 10;
                nbtv_mcp_claude_stop(rx);
                if (!nbtv_mcp_http_start(rx, std::atoi(argv[3])) ||
                    !nbtv_mcp_claude_resume(rx, origin, port, state, used)) return 6;
                std::cout << 1;
            }
        }
#endif
        else if (cmd == "stop") nbtv_mcp_claude_stop(rx);
        else return 2;
        std::cout << std::endl;
    }
    return 0;
}
