#include "usb_host_bridge.h"

#include <driver/usb_serial_jtag.h>
#include <cJSON.h>

#include <chrono>
#include <utility>

#include "mcp_server.h"

void UsbHostBridge::RegisterMcpTools() {
    auto& server = McpServer::GetInstance();
    Property action_prop("action", kPropertyTypeString);
    action_prop.SetMaxLength(48);
    Property arg_prop("arg", kPropertyTypeString, std::string(""));
    arg_prop.SetMaxLength(256);

    server.AddTool(
        "self.pc.run_action",
        "Control the user's USB-connected computer via allowlisted host bridge actions. "
        "Supported actions: "
        "`lock_screen` (lock display/screen), "
        "`media_play_pause` (play/pause media), `media_next` (next track), `media_prev` (prev "
        "track), "
        "`set_volume` (set system volume, arg=0..100), `mute`, `unmute`, "
        "`codex_status` (query current Codex task progress and token usage), "
        "`next_meeting` (query next calendar meeting), "
        "`quick_note` (append a note, arg=text), "
        "`dark_mode` (toggle dark mode, arg=on/off/toggle), "
        "`pomodoro_start` (start focus timer, arg=minutes default 25), `pomodoro_stop`, "
        "`focus_sign` (desk do-not-disturb banner, arg=text or off), "
        "`run_shortcut` (run host shortcut by name, arg=name).",
        PropertyList({action_prop, arg_prop}),
        [this](const PropertyList& properties) -> std::expected<ReturnValue, std::string> {
            auto res = ExecuteRemoteAction(properties["action"].value<std::string>(),
                                           properties["arg"].value<std::string>());
            if (!res) {
                return std::unexpected(std::move(res.error()));
            }
            return *res;
        });
}

std::expected<std::string, std::string> UsbHostBridge::ExecuteRemoteAction(
    const std::string& action, const std::string& arg) {
    if (!usb_serial_jtag_is_connected()) {
        return std::unexpected("USB host is not connected");
    }
    if (action.empty()) {
        return std::unexpected("action must not be empty");
    }

    std::unique_lock<std::mutex> lock(rpc_mutex_);
    if (pending_rpc_id_ != 0) {
        return std::unexpected("previous host action is still pending");
    }
    const int req_id = static_cast<int>(next_rpc_id_++);
    if (next_rpc_id_ == 0) {
        next_rpc_id_ = 1;
    }
    pending_rpc_id_ = req_id;
    pending_rpc_done_ = false;
    pending_rpc_ok_ = false;
    pending_rpc_result_.clear();

    cJSON* req = cJSON_CreateObject();
    if (req == nullptr) {
        pending_rpc_id_ = 0;
        return std::unexpected("out of memory");
    }
    cJSON_AddStringToObject(req, "type", "mcp_req");
    cJSON_AddNumberToObject(req, "id", req_id);
    cJSON_AddStringToObject(req, "action", action.c_str());
    cJSON_AddStringToObject(req, "arg", arg.c_str());
    char* printed = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (printed == nullptr) {
        pending_rpc_id_ = 0;
        return std::unexpected("failed to serialize host action");
    }
    std::string line(printed);
    cJSON_free(printed);
    if (!SendJsonLine(line)) {
        pending_rpc_id_ = 0;
        return std::unexpected("failed to write USB host action");
    }

    const bool completed = rpc_cv_.wait_for(lock, std::chrono::milliseconds(3000),
                                            [this]() { return pending_rpc_done_; });
    const bool ok = pending_rpc_ok_;
    std::string result = std::move(pending_rpc_result_);
    pending_rpc_id_ = 0;
    pending_rpc_done_ = false;

    if (!completed) {
        return std::unexpected("USB host bridge timed out; ensure host console is running");
    }
    if (!ok) {
        return std::unexpected(result.empty() ? "host action failed" : result);
    }
    return result.empty() ? std::string("ok") : result;
}

void UsbHostBridge::HandleMcpResponse(int req_id, bool ok, const std::string& result) {
    {
        std::lock_guard<std::mutex> lock(rpc_mutex_);
        if (pending_rpc_id_ == 0 || pending_rpc_id_ != req_id) {
            return;
        }
        pending_rpc_ok_ = ok;
        pending_rpc_result_ = result;
        pending_rpc_done_ = true;
    }
    rpc_cv_.notify_all();
}
