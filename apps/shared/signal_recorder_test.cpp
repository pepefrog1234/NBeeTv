#include "signal_recorder.h"
#include "wav.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

int main(int argc, char** argv) try {
    const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path() / ("nbeetv-wave-" + std::to_string(unique));
    fs::create_directory(root);
    struct Cleanup {
        fs::path folder;
        ~Cleanup() { std::error_code ec; fs::remove_all(folder, ec); }
    } cleanup{root};
    std::unique_ptr<nbtv_signal_recorder, decltype(&nbtv_signal_destroy)> r(nbtv_signal_create(), nbtv_signal_destroy);
    check(bool(r), "create recorder");
    std::string path = (root / "record.wav").string();
    std::vector<float> expected{0, 0, .5f, -.25f, 0, .125f, 0, 0};
    int rate = 48000;
    if (argc == 3) {
        check(nbtv::tools::read_wav(argv[1], expected, rate) && rate == 48000, "read 48 kHz reference");
        path = argv[2];
    }
    check(nbtv_signal_start(r.get(), path.c_str()) == NBTV_SIGNAL_RECORDING, "start take");
    nbtv_signal_end_stream(r.get());
    check(nbtv_signal_state(r.get()) == NBTV_SIGNAL_RECORDING, "arm before device start");
    for (size_t at = 0; at < expected.size(); at += 480)
        nbtv_signal_push(r.get(), expected.data() + at, std::min<size_t>(480, expected.size() - at));
    nbtv_signal_end_stream(r.get());
    check(nbtv_signal_finish(r.get()) == NBTV_SIGNAL_SAVED, "complete take");
    std::vector<float> result;
    check(nbtv::tools::read_wav(path, result, rate) && rate == 48000 && expected == result, "sample-exact PCM16 round trip");
    const std::string other = (root / "retained.wav").string();
    { std::ofstream f(other); f << "original"; }
    check(nbtv_signal_start(r.get(), other.c_str()) == NBTV_SIGNAL_RECORDING, "arm empty take");
    check(nbtv_signal_finish(r.get()) == NBTV_SIGNAL_NO_SAMPLES, "stop empty take");
    { std::ifstream f(other); std::string text; f >> text; check(text == "original", "empty take replaced existing file"); }
    check(nbtv_signal_start(r.get(), other.c_str()) == NBTV_SIGNAL_RECORDING, "restart take");
    const float prefix[] = {.125f, -.5f};
    nbtv_signal_push(r.get(), prefix, 2);
    std::vector<float> oversized(48000 * 8 + 1, 0.f);
    nbtv_signal_push(r.get(), oversized.data(), oversized.size());
    check(nbtv_signal_finish(r.get()) == NBTV_SIGNAL_SAVED_OVERRUN, "report partial take on overrun");
    result.clear();
    check(nbtv::tools::read_wav(other, result, rate) && result == std::vector<float>({.125f, -.5f}), "preserve usable prefix");
    const auto invalid = (root / "missing" / "test.wav").string();
    check(nbtv_signal_start(r.get(), invalid.c_str()) == NBTV_SIGNAL_IO, "report open failure");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
