#include "setup_port_ids.hpp"

#include <set>

#if defined(_WIN32)
#include <windows.h>
#include <devguid.h>
#include <setupapi.h>
#elif defined(__linux__)
#include <filesystem>
#endif

namespace nbtvgui::setup {
namespace {

using Identities = std::map<std::string, std::string>;

#if defined(_WIN32)
Identities windowsIdentities(const std::vector<std::string>& ports) {
    const std::set<std::string> wanted(ports.begin(), ports.end());
    HDEVINFO devices = SetupDiGetClassDevsW(&GUID_DEVCLASS_PORTS, nullptr, nullptr, DIGCF_PRESENT);
    if (devices == INVALID_HANDLE_VALUE) return {};
    Identities identities;
    SP_DEVINFO_DATA device{};
    device.cbSize = sizeof(device);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(devices, i, &device); ++i) {
        HKEY registry = SetupDiOpenDevRegKey(devices, &device, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_QUERY_VALUE);
        if (registry == INVALID_HANDLE_VALUE) continue;
        char port[64] = {};
        DWORD type = 0, size = sizeof(port);
        const auto query = RegQueryValueExA(registry, "PortName", nullptr, &type, reinterpret_cast<BYTE*>(port), &size);
        RegCloseKey(registry);
        if (query != ERROR_SUCCESS || type != REG_SZ || size == 0 || size >= sizeof(port) || !wanted.contains(port)) continue;
        // 由 Windows PnP 提供的裝置執行個體 ID 與 COM 號碼無關。
        char instance[MAX_PATH] = {};
        if (!SetupDiGetDeviceInstanceIdA(devices, &device, instance, sizeof(instance), nullptr) || !instance[0]) continue;
        std::string id = std::string("win-instance:") + instance;
        auto [at, added] = identities.emplace(port, id);
        if (!added && at->second != id) at->second.clear();  // 兩個不同裝置聲稱用同一個 COM 埠。
    }
    SetupDiDestroyDeviceInfoList(devices);
    return identities;
}
#elif defined(__linux__)
Identities linuxIdentities(const std::vector<std::string>& ports, const std::filesystem::path& udev) {
    Identities identifiers;
    for (const auto* directory : {"by-id", "by-path"}) {
        // 一個裝置有多個 udev 別名時，兩邊快照都選字母排序第一個。先用 by-id，再以 USB 實體插孔補足。
        std::map<std::string, std::string> aliasByDevice;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(udev / directory, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code linkError;
            if (!it->is_symlink(linkError)) continue;
            const auto device = std::filesystem::canonical(it->path(), linkError);
            if (linkError) continue;  // 插拔中已經失效的連結。
            const std::string alias = it->path().filename().string();
            auto [at, inserted] = aliasByDevice.emplace(device.string(), alias);
            if (!inserted && alias < at->second) at->second = alias;
        }
        for (const auto& port : ports) {
            if (identifiers.contains(port)) continue;
            const auto device = std::filesystem::canonical(port, ec);
            if (ec) continue;
            const auto found = aliasByDevice.find(device.string());
            if (found != aliasByDevice.end()) identifiers[port] = std::string("linux-") + directory + ":" + found->second;
        }
    }
    return identifiers;
}
#endif

}  // namespace

std::map<std::string, std::string> portIdentities(const std::vector<std::string>& currentPorts) {
    if (currentPorts.empty()) return {};
#if defined(_WIN32)
    auto ids = windowsIdentities(currentPorts);
#elif defined(__linux__)
    auto ids = linuxIdentities(currentPorts, "/dev/serial");
#else
    Identities ids;
#endif
    std::map<std::string, int> counts;
    for (const auto& entry : ids) ++counts[entry.second];
    std::erase_if(ids, [&](const auto& entry) { return entry.second.empty() || counts.at(entry.second) != 1; });
    return ids;
}

}  // namespace nbtvgui::setup
