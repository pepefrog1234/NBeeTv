#pragma once

#include <map>

#include "audio.hpp"
#include "ptt.hpp"

namespace nbtvgui::setup {

// Hamlib 清單之外，仍可搜尋精靈內建接線指引的型號。
std::vector<hamlib::Model> searchModels(const std::vector<hamlib::Model>& catalog, const std::string& query);

struct DeviceInventory {
    std::vector<std::string> ports;
    std::vector<AudioDevice> inputs;
    std::vector<AudioDevice> outputs;
    // 系統有提供時才記錄。控制埠名稱在拔插後有可能改變。
    std::map<std::string, std::string> portIdentities = {};
};

DeviceInventory currentInventory();

struct DeviceMatches {
    std::vector<std::string> ports;
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    bool empty() const { return ports.empty() && inputs.empty() && outputs.empty(); }
};

// SDL 的裝置編號可能在重插後改變，同一名稱可能代表數個裝置，因此依方向、名稱與數量比對。
DeviceMatches removedDevices(const DeviceInventory& connected, const DeviceInventory& unplugged);
DeviceMatches returnedDevices(const DeviceInventory& connected, const DeviceInventory& unplugged, const DeviceInventory& replugged);

}  // namespace nbtvgui::setup
