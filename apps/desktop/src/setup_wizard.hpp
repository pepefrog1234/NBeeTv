#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "imgui.h"

namespace nbtvgui {

class App;
struct Settings;
namespace hamlib {
struct Model;
}

class SetupWizard {
  public:
    enum class Result { None, Later, Finished };
    SetupWizard();
    ~SetupWizard();
    void open(const Settings& settings);
    bool active() const;
    Result draw(App& app, float scale, ImFont* bold);
    void apply(Settings& settings) const;
    // 螢幕座標與大小；供離線示範與操作測試點擊實際的元件。
    std::optional<ImVec4> hit(const char* id) const;
    void setTestIcomPort(const std::string& port) { testIcomPort_ = port; }
    void setTestNetworkPort(const std::string& port) { testNetworkPort_ = port; }
    void setTestModels(const std::vector<hamlib::Model>& models);

  private:
    struct State;
    std::unique_ptr<State> state_;
    std::map<std::string, ImVec4> hits_;
    std::vector<hamlib::Model> testModels_;
    std::string testNetworkPort_, testIcomPort_;
};

} // namespace nbtvgui
