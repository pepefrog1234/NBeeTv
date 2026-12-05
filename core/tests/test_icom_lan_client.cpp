#include "nbtv/icom_lan.h"

#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>

using Clock = std::chrono::steady_clock;

static int cancelAfterDeadline(void *context) {
    return Clock::now() >= *static_cast<const Clock::time_point *>(context);
}

int main(int argc, char **argv) {
    std::string password;
    if ((argc != 4 && argc != 5) || !std::getline(std::cin, password))
        return 1;
    auto deadline = Clock::now() + std::chrono::milliseconds(argc == 5 ? std::atoi(argv[4]) : 0);
    double hz = 0;
    const auto status = nbtv_icom_lan_run("127.0.0.1", std::atoi(argv[1]), "wizard",
                                         password.c_str(), std::atoi(argv[2]), std::atoi(argv[3]),
                                         argc == 5 ? cancelAfterDeadline : nullptr, &deadline, &hz);
    std::cout << static_cast<int>(status) << ' ' << std::fixed << std::setprecision(0) << hz << '\n';
}
