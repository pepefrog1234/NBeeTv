#pragma once

#include "nbtv/icom_lan.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace nbtv::icom {

using Frame = std::vector<std::uint8_t>;
using Transact = std::function<Frame(const Frame&)>;
struct Radio {
    const char* name;
    std::uint8_t address;
};
Radio selectedRadio(int model);
nbtv_icom_lan_status run_civ(int model, bool set_mode, const Transact& transact, double& hz);

} // namespace nbtv::icom
