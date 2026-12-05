#include "setup_discovery.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <set>
#include <tuple>

#include "setup_radio.hpp"
#include "setup_port_ids.hpp"

namespace nbtvgui::setup {
namespace {

std::string searchKey(const std::string& text) {
    std::string key;
    for (const unsigned char byte : text) {
        if (byte >= 0x80) key.push_back(static_cast<char>(byte));
        else if (std::isalnum(byte)) key.push_back(static_cast<char>(std::tolower(byte)));
    }
    return key;
}

int matchRank(const hamlib::Model& radio, const std::string& key) {
    if (key.empty()) return 0;
    const auto model = searchKey(radio.name);
    const auto full = searchKey(radio.manufacturer) + model;
    if (model == key || full == key) return 0;
    if (model.starts_with(key)) return 1;
    if (model.find(key) != std::string::npos) return 2;
    if (full.find(key) != std::string::npos) return 3;
    return -1;
}

using Names = std::vector<std::string>;

Names namesOf(const std::vector<AudioDevice>& devices) {
    Names names;
    for (const auto& device : devices) names.push_back(device.name);
    return names;
}

Names disappeared(Names before, Names after) {
    std::sort(before.begin(), before.end());
    std::sort(after.begin(), after.end());
    Names difference;
    std::set_difference(before.begin(), before.end(), after.begin(), after.end(), std::back_inserter(difference));
    return difference;
}

// 數量最多取「拔掉時少了多少」和「插回時多了多少」的交集；插回時新出現的其他裝置不算。
Names reappeared(const Names& removed, const Names& added) {
    Names matches;
    std::set_intersection(removed.begin(), removed.end(), added.begin(), added.end(), std::back_inserter(matches));
    return matches;
}

std::string portKey(const DeviceInventory& inventory, const std::string& port) {
    const auto entry = inventory.portIdentities.find(port);
    return entry == inventory.portIdentities.end() ? "path:" + port : "id:" + entry->second;
}

Names portKeys(const DeviceInventory& inventory) {
    Names keys;
    for (const auto& port : inventory.ports) keys.push_back(portKey(inventory, port));
    return keys;
}

Names portNames(const DeviceInventory& inventory, const Names& sortedKeys) {
    Names names;
    for (const auto& port : inventory.ports) {
        if (std::binary_search(sortedKeys.begin(), sortedKeys.end(), portKey(inventory, port)))
            names.push_back(port);
    }
    return names;
}

}  // namespace

std::vector<hamlib::Model> searchModels(const std::vector<hamlib::Model>& catalog, const std::string& query) {
    const std::string key = searchKey(query);
    if (key.empty() && query.find_first_not_of(" \t\r\n") != std::string::npos) return {};
    std::vector<std::pair<int, hamlib::Model>> matches;
    std::set<int> ids;
    const auto add = [&](const hamlib::Model& model) {
        if (model.id < 100 || model.name.empty() || ids.contains(model.id)) return;
        const int rank = matchRank(model, key);
        if (rank >= 0) {
            matches.emplace_back(rank, model);
            ids.insert(model.id);
        }
    };
    for (const auto& model : catalog) add(model);
    for (const auto& profile : radioProfiles()) {
        if (!profile.hamlibId) continue;
        const auto space = profile.name.find(' ');
        add({profile.hamlibId, profile.name.substr(0, space), profile.name.substr(space + 1)});
    }
    // 網路連線使用遠端的 rigctld，在本機沒裝 Hamlib 時也能選這些電台。
    add({3078, "Icom", "IC-7610"});
    add({3081, "Icom", "IC-9700"});
    add({2041, "Kenwood", "TS-890S"});
    std::sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
        return std::tie(a.first, a.second.manufacturer, a.second.name, a.second.id) <
               std::tie(b.first, b.second.manufacturer, b.second.name, b.second.id);
    });
    std::vector<hamlib::Model> results;
    results.reserve(matches.size());
    for (auto& match : matches) results.push_back(std::move(match.second));
    return results;
}

DeviceInventory currentInventory() {
    DeviceInventory inventory{rankedPorts(), audio_inputs(), audio_outputs()};
    inventory.portIdentities = portIdentities(inventory.ports);
    return inventory;
}

DeviceMatches removedDevices(const DeviceInventory& connected, const DeviceInventory& unplugged) {
    return {portNames(connected, disappeared(portKeys(connected), portKeys(unplugged))),
            disappeared(namesOf(connected.inputs), namesOf(unplugged.inputs)),
            disappeared(namesOf(connected.outputs), namesOf(unplugged.outputs))};
}

DeviceMatches returnedDevices(const DeviceInventory& connected, const DeviceInventory& unplugged, const DeviceInventory& replugged) {
    const auto returned = [](const Names& before, const Names& absent, const Names& after) {
        return reappeared(disappeared(before, absent), disappeared(after, absent));
    };
    return {portNames(replugged, returned(portKeys(connected), portKeys(unplugged), portKeys(replugged))),
            returned(namesOf(connected.inputs), namesOf(unplugged.inputs), namesOf(replugged.inputs)),
            returned(namesOf(connected.outputs), namesOf(unplugged.outputs), namesOf(replugged.outputs))};
}

}  // namespace nbtvgui::setup
