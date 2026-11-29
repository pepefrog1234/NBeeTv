#include "update.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace update = nbtvgui::updates;

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    try {
        if (args.size() == 3 && args[0] == "--version" && args[1] == "--report") {
            const auto base = fs::absolute(argv[0]).parent_path();
            std::ofstream(args[2]) << "nbtv-gui " << (fs::exists(base / "wrong-version.txt") ? "0.0.1" : "9.8.7") << '\n';
            return 0;
        }
        if (args.size() >= 2 && args[args.size() - 2] == "--update-handoff") {
            const auto root = fs::absolute(argv[0]).parent_path().parent_path();
            if (std::find(args.begin(), args.end(), "no-handoff") != args.end())
                return 73;
            std::ofstream report(root / "arguments.txt");
            for (const auto& arg : args)
                report << arg << '\n';
            report.close();
            const auto request = root / args.back();
            fs::rename(request / "waiting", request / "ready");
            return 0;
        }
        if (args.size() == 2 && args[0] == "check-consent") {
            using Clock = std::chrono::steady_clock;
            const auto deadline = Clock::now() + std::chrono::seconds(30);
            std::optional<std::string> notice;
            update::Check check;
            auto poll_offer = [&] {
                check.start("0.0.1", true);
                while (Clock::now() < deadline && !check.offering()) {
                    if (check.tick(true, {}, notice))
                        return false;
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                return check.offering() && check.ready() == args[1];
            };
            if (!poll_offer())
                throw std::runtime_error(notice.value_or("No offer"));
            if (check.tick(true, false, notice) || check.offering())
                throw std::runtime_error("Decline failed");
            if (!poll_offer())
                throw std::runtime_error(notice.value_or("No second offer"));
            if (check.tick(false, true, notice) || !check.offering())
                throw std::runtime_error("Busy consent gate failed");
            if (check.tick(true, true, notice))
                throw std::runtime_error("Restart before download");
            const auto staged = update::store() / args[1] / ".archive-sha256";
            while (Clock::now() < deadline && !fs::exists(staged)) {
                if (check.tick(false, {}, notice))
                    throw std::runtime_error("Restart while busy");
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (check.tick(false, {}, notice))
                throw std::runtime_error("Restart during radio activity");
            while (Clock::now() < deadline) {
                if (check.tick(true, {}, notice))
                    return 0;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            throw std::runtime_error(notice.value_or("Update timed out"));
        }
        if (args.size() == 3 && args[0] == "version")
            return update::newer(args[1], args[2]) ? 0 : 1;
        if (args.size() == 3 && args[0] == "manifest") {
            std::ifstream in(args[1]);
            std::cout << update::checksum({std::istreambuf_iterator<char>(in), {}}, args[2]);
            return 0;
        }
        if (args.size() == 6 && args[0] == "install") {
            update::install(args[1], args[2], args[3], args[4], args[5]);
            return 0;
        }
        if (args.size() >= 4 && args[0] == "handoff")
            return update::handoff(args[1], args[2], args[3], {args.begin() + 4, args.end()}) ? 0 : 1;
        if (args.size() >= 2 && args[0] == "activate")
            return update::activate(args[1], {args.begin() + 2, args.end()}) ? 0 : 1;
        if (args.size() == 1 && args[0] == "store") {
            std::cout << update::store().string();
            return 0;
        }
        if (args.size() == 2 && args[0] == "source")
            return update::official_asset_url(args[1]) ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 2;
}
