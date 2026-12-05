#include "setup_radio.hpp"

#include "nbtv/icom_lan.h"

namespace nbtvgui::setup {
namespace {

std::pair<std::string, std::string> icomEndpoint(const std::string& host, const std::string& port) {
    auto endpoint = normalizedNetworkEndpoint(host, port);
    if (endpoint.first.find(':') != std::string::npos || endpoint.second == "65535") return {};
    return endpoint;
}

CatStatus statusOf(nbtv_icom_lan_status status) {
    switch (status) {
    case NBTV_ICOM_OK: return CatStatus::Success;
    case NBTV_ICOM_INVALID: return CatStatus::InvalidEndpoint;
    case NBTV_ICOM_TIMEOUT: return CatStatus::NoReply;
    case NBTV_ICOM_AUTH: return CatStatus::AuthenticationFailed;
    case NBTV_ICOM_MODEL_MISMATCH: return CatStatus::ModelMismatch;
    case NBTV_ICOM_MODE_UNCONFIRMED: return CatStatus::ModeUnconfirmed;
    case NBTV_ICOM_CANCELLED: return CatStatus::Cancelled;
    case NBTV_ICOM_PROTOCOL_ERROR: return CatStatus::ProtocolError;
    }
    return CatStatus::ProtocolError;
}

CatResult directOperation(const RadioProfile& rig, const std::string& host, const std::string& port,
                          const std::string& user, const std::string& password, bool setMode,
                          const std::atomic<bool>& cancel) {
    CatResult result;
    result.canSetPtt = false;
    const auto [name, service] = icomEndpoint(host, port);
    if (name.empty()) {
        result.code = CatStatus::InvalidEndpoint;
        return result;
    }
    const auto* stop = &cancel;
    const auto isCancelled = [](void* context) -> int { return (*static_cast<const std::atomic<bool>**>(context))->load(); };
    const auto status = nbtv_icom_lan_run(name.c_str(), std::stoi(service), user.c_str(), password.c_str(),
                                          rig.hamlibId, setMode, isCancelled, &stop, &result.frequencyHz);
    result.code = statusOf(status);
    result.success = status == NBTV_ICOM_OK;
    if (result.success) {
        result.port = name + ":" + service;
        result.supportsDataMode = true;
        result.remoteModelId = rig.hamlibId;
    }
    return result;
}
} // namespace

bool supportsIcomNetwork(const RadioProfile& profile) {
    return nbtv_icom_lan_supported(profile.hamlibId) != 0;
}

bool validIcomEndpoint(const std::string& host, const std::string& port) {
    return !icomEndpoint(host, port).first.empty();
}

CatResult testIcomNetwork(const RadioProfile& rig, const std::string& host, const std::string& port,
                          const std::string& user, const std::string& password, const std::atomic<bool>& cancel) {
    return directOperation(rig, host, port, user, password, false, cancel);
}

CatResult setIcomNetworkMode(const RadioProfile& rig, const std::string& host, const std::string& port,
                             const std::string& user, const std::string& password, const std::atomic<bool>& cancel) {
    return directOperation(rig, host, port, user, password, true, cancel);
}
} // namespace nbtvgui::setup
