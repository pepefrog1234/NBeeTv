#pragma once

#include <map>
#include <string>
#include <vector>

namespace nbtvgui::setup {

// 從系統的裝置資料取得穩定識別碼，供兩次插拔快照比對。查不到或對應不唯一的埠不會列入。
std::map<std::string, std::string> portIdentities(const std::vector<std::string>& currentPorts);

}  // namespace nbtvgui::setup
