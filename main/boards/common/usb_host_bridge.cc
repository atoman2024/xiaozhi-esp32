#include "usb_host_bridge.h"

#include <driver/usb_serial_jtag.h>
#include <driver/usb_serial_jtag_vfs.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <cJSON.h>
#include <sys/time.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string_view>
#include <utility>

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "device_state_machine.h"
#include "display.h"

namespace {

constexpr char kTag[] = "UsbHostBridge";
constexpr size_t kTaskStackBytes = 8192;
constexpr size_t kMaxLineBytes = 8192;
constexpr uint32_t kUsbRxBufSize = 8192;
constexpr uint32_t kUsbTxBufSize = 2048;
constexpr int64_t kStateTickUs = 500'000;

const char* ResetReasonName(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON:
            return "POWERON";
        case ESP_RST_EXT:
            return "EXT";
        case ESP_RST_SW:
            return "SW_RESET";
        case ESP_RST_PANIC:
            return "PANIC";
        case ESP_RST_INT_WDT:
            return "INT_WDT";
        case ESP_RST_TASK_WDT:
            return "TASK_WDT";
        case ESP_RST_WDT:
            return "WDT";
        case ESP_RST_DEEPSLEEP:
            return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:
            return "BROWNOUT";
        case ESP_RST_SDIO:
            return "SDIO";
        case ESP_RST_USB:
            return "USB_RESET";
        case ESP_RST_JTAG:
            return "JTAG";
        default:
            return "UNKNOWN";
    }
}

std::string ReadJsonString(const cJSON* root, const char* key, size_t max_len = 160) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsString(item) || item->valuestring == nullptr) {
        return {};
    }
    std::string val(item->valuestring);
    if (val.size() > max_len) {
        val.resize(max_len);
    }
    return val;
}

int64_t ReadJsonInt64(const cJSON* root, const char* key, int64_t fallback) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsNumber(item)) {
        return fallback;
    }
    return static_cast<int64_t>(item->valuedouble);
}

}  // namespace

UsbHostBridge::~UsbHostBridge() {
    running_.store(false);
    if (tick_timer_) {
        esp_timer_stop(tick_timer_);
        esp_timer_delete(tick_timer_);
        tick_timer_ = nullptr;
    }
    if (task_ != nullptr && task_exited_ != nullptr) {
        xSemaphoreTake(task_exited_, pdMS_TO_TICKS(500));
        task_ = nullptr;
    }
    if (task_exited_ != nullptr) {
        vSemaphoreDelete(task_exited_);
        task_exited_ = nullptr;
    }
    if (task_stack_ != nullptr) {
        heap_caps_free(task_stack_);
        task_stack_ = nullptr;
    }
    if (task_buffer_ != nullptr) {
        heap_caps_free(task_buffer_);
        task_buffer_ = nullptr;
    }
    CancelAllHttpRequests("bridge_stopped");
    ResetImageUpload();
}

void UsbHostBridge::Start(Options options) {
    if (task_ != nullptr) {
        return;
    }
    on_notify_ = std::move(options.on_notify);
    head_handler_ = std::move(options.head_handler);
    wifi_handlers_ = std::move(options.wifi_handlers);
    on_host_hello_ = std::move(options.on_host_hello);
    on_host_disconnect_ = std::move(options.on_host_disconnect);

    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t cfg = {
            .tx_buffer_size = kUsbTxBufSize,
            .rx_buffer_size = kUsbRxBufSize,
        };
        const esp_err_t err = usb_serial_jtag_driver_install(&cfg);
        if (err != ESP_OK) {
            ESP_LOGW(kTag, "USB Serial/JTAG driver install failed: %s", esp_err_to_name(err));
            return;
        }
        usb_serial_jtag_vfs_use_driver();
    }

    esp_timer_create_args_t timer_args = {
        .callback =
            [](void* arg) {
                auto* self = static_cast<UsbHostBridge*>(arg);
                Application::GetInstance().Schedule([self]() { self->OnTick(); });
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "usb_bridge_tick",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&timer_args, &tick_timer_) == ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_periodic(tick_timer_, kStateTickUs));
    }

    task_exited_ = xSemaphoreCreateBinary();
    task_stack_ = static_cast<StackType_t*>(
        heap_caps_malloc(kTaskStackBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!task_stack_) {
        task_stack_ = static_cast<StackType_t*>(
            heap_caps_malloc(kTaskStackBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    task_buffer_ =
        static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
    if (!task_exited_ || !task_stack_ || !task_buffer_) {
        ESP_LOGE(kTag, "Failed to allocate USB host bridge task memory");
        if (task_exited_) {
            vSemaphoreDelete(task_exited_);
            task_exited_ = nullptr;
        }
        if (task_stack_) {
            heap_caps_free(task_stack_);
            task_stack_ = nullptr;
        }
        if (task_buffer_) {
            heap_caps_free(task_buffer_);
            task_buffer_ = nullptr;
        }
        return;
    }

    running_.store(true);
    const BaseType_t core = portNUM_PROCESSORS > 1 ? 1 : 0;
    task_ = xTaskCreateStaticPinnedToCore(TaskEntry, "usb_host_bridge", kTaskStackBytes, this, 2,
                                          task_stack_, task_buffer_, core);
    if (task_ != nullptr) {
        const auto reason = esp_reset_reason();
        ESP_LOGI(kTag, "USB host bridge started (reset_reason=%s/%d)", ResetReasonName(reason),
                 static_cast<int>(reason));
    } else {
        running_.store(false);
        vSemaphoreDelete(task_exited_);
        task_exited_ = nullptr;
        heap_caps_free(task_stack_);
        task_stack_ = nullptr;
        heap_caps_free(task_buffer_);
        task_buffer_ = nullptr;
    }
    RegisterMcpTools();
}

bool UsbHostBridge::SendBridgeProbe() { return SendJsonLine("{\"type\":\"bridge_probe\"}"); }

void UsbHostBridge::MarkHostActive() {
    const bool first_hello = !host_bridge_active_.exchange(true);
    if (first_hello && on_host_hello_) {
        Application::GetInstance().Schedule([this]() {
            if (on_host_hello_) {
                on_host_hello_();
            }
        });
    }
}

bool UsbHostBridge::SendJsonLine(const std::string& json_line) {
    if (!usb_serial_jtag_is_connected()) {
        return false;
    }
    static constexpr char kFramePrefix[] = "@@DB1 ";
    std::string framed;
    framed.reserve(json_line.size() + sizeof(kFramePrefix) + 1);
    framed.push_back('\n');
    framed.append(kFramePrefix);
    framed.append(json_line);
    if (framed.back() != '\n') {
        framed.push_back('\n');
    }
    std::lock_guard<std::mutex> lock(tx_mutex_);
    const char* ptr = framed.data();
    size_t remaining = framed.size();
    while (remaining > 0) {
        const size_t chunk = std::min<size_t>(remaining, 512);
        const int written = usb_serial_jtag_write_bytes(ptr, chunk, pdMS_TO_TICKS(150));
        if (written <= 0) {
            return false;
        }
        ptr += written;
        remaining -= static_cast<size_t>(written);
    }
    return true;
}

void UsbHostBridge::TaskEntry(void* arg) {
    auto* self = static_cast<UsbHostBridge*>(arg);
    self->Run();
    if (self->task_exited_ != nullptr) {
        xSemaphoreGive(self->task_exited_);
    }
    vTaskDelete(nullptr);
}

void UsbHostBridge::SendAck(bool ok, const char* error) {
    if (!usb_serial_jtag_is_connected()) {
        return;
    }
    const char* state_name =
        DeviceStateMachine::GetStateName(Application::GetInstance().GetDeviceState());
    bool visible = false;
#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
    auto* display = Board::GetInstance().GetDisplay();
    visible = display != nullptr && display->IsAgentHudVisible();
#endif
    char buf[192];
    int len = 0;
    if (ok) {
        len = std::snprintf(buf, sizeof(buf),
                            "{\"type\":\"agent_ack\",\"ok\":true,\"board\":\"%s\",\"state\":\"%s\","
                            "\"hud_visible\":%s}",
                            Board::GetInstance().GetBoardType().c_str(), state_name,
                            visible ? "true" : "false");
    } else {
        len = std::snprintf(buf, sizeof(buf),
                            "{\"type\":\"agent_ack\",\"ok\":false,\"error\":\"%s\"}",
                            error ? error : "invalid");
    }
    if (len > 0) {
        SendJsonLine(std::string(buf, static_cast<size_t>(std::min<int>(len, sizeof(buf) - 1))));
    }
}

void UsbHostBridge::HandleDevInfo() {
    auto& board = Board::GetInstance();
    auto* codec = board.GetAudioCodec();
    WifiStatus wifi;
    if (wifi_handlers_.get_status) {
        wifi = wifi_handlers_.get_status();
    }

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return;
    }
    cJSON_AddStringToObject(root, "type", "dev_info_res");
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "board", board.GetBoardType().c_str());
    cJSON_AddStringToObject(
        root, "state",
        DeviceStateMachine::GetStateName(Application::GetInstance().GetDeviceState()));
    cJSON_AddBoolToObject(root, "usb_host", usb_serial_jtag_is_connected());
    cJSON_AddBoolToObject(root, "host_bridge_active", host_bridge_active_.load());
    cJSON_AddBoolToObject(root, "wifi_enabled", wifi.enabled);
    cJSON_AddBoolToObject(root, "wifi_connected", wifi.connected);
    cJSON_AddStringToObject(root, "wifi_ssid", wifi.ssid.c_str());
    cJSON_AddStringToObject(root, "wifi_ip", wifi.ip.c_str());
    cJSON_AddNumberToObject(root, "wifi_rssi", wifi.rssi);
    cJSON_AddNumberToObject(root, "wifi_channel", wifi.channel);
    cJSON_AddNumberToObject(root, "volume", codec ? codec->output_volume() : 0);
    float temp_c = 0.0f;
    if (board.GetTemperature(temp_c)) {
        cJSON_AddNumberToObject(root, "temp_c", temp_c);
    }
    cJSON_AddNumberToObject(root, "free_sram",
                            static_cast<double>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    cJSON_AddNumberToObject(
        root, "min_sram",
        static_cast<double>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)));
    cJSON_AddNumberToObject(root, "free_psram",
                            static_cast<double>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    cJSON_AddBoolToObject(root, "has_camera", board.GetCamera() != nullptr);
#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
    auto* display = board.GetDisplay();
    cJSON_AddBoolToObject(root, "hud_visible", display != nullptr && display->IsAgentHudVisible());
#else
    cJSON_AddBoolToObject(root, "hud_visible", false);
#endif
    const auto reason = esp_reset_reason();
    cJSON_AddStringToObject(root, "reset_reason", ResetReasonName(reason));
    cJSON_AddNumberToObject(root, "reset_reason_code", static_cast<int>(reason));
    cJSON_AddNumberToObject(root, "uptime_s",
                            static_cast<double>(esp_timer_get_time() / 1'000'000LL));
    time_t now_sec = time(nullptr);
    struct tm local_tm{};
    localtime_r(&now_sec, &local_tm);
    const bool time_synced = (local_tm.tm_year + 1900) >= 2024;
    cJSON_AddBoolToObject(root, "time_synced", time_synced);
    if (time_synced) {
        char time_buf[32];
        std::strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &local_tm);
        cJSON_AddStringToObject(root, "device_time", time_buf);
    } else {
        cJSON_AddStringToObject(root, "device_time", "");
    }
    if (head_handler_) {
        HeadCommand cmd;
        cmd.cmd = "status";
        const std::string hstatus = head_handler_(cmd);
        if (cJSON* hjson = cJSON_Parse(hstatus.c_str())) {
            cJSON_AddItemToObject(root, "head", hjson);
        }
    }
    if (char* printed = cJSON_PrintUnformatted(root)) {
        SendJsonLine(printed);
        cJSON_free(printed);
    }
    cJSON_Delete(root);
}

#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
void UsbHostBridge::ApplyStatus(const AgentStatus& status) {
    auto* display = Board::GetInstance().GetDisplay();
    if (display == nullptr) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    {
        std::lock_guard lock(mutex_);
        has_data_ = true;
        expires_at_us_ = status.ttl_ms > 0 ? now + static_cast<int64_t>(status.ttl_ms) * 1000LL : 0;
    }
    const bool idle = Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
    if (!display->SetAgentStatus(status)) {
        if (idle) {
            std::string summary;
            summary.reserve(status.agent.size() + status.status.size() + status.task.size() + 16);
            summary.append(status.agent);
            summary.append(" · ");
            summary.append(status.status);
            if (status.progress >= 0) {
                summary.push_back(' ');
                summary.append(std::to_string(status.progress));
                summary.push_back('%');
            }
            if (!status.task.empty()) {
                summary.push_back(' ');
                summary.append(status.task);
            }
            display->ShowNotification(summary, std::max(status.ttl_ms, 3000));
        }
    } else {
        display->SetAgentHudVisible(idle);
    }
    if (status.notify && on_notify_) {
        if (status.status == "done" || status.status == "completed" || status.status == "success") {
            on_notify_("happy");
        } else if (status.status == "error" || status.status == "failed") {
            on_notify_("angry");
        }
    }
}
#endif

void UsbHostBridge::ClearStatus() {
    bool clear_img = false;
    {
        std::lock_guard lock(mutex_);
        has_data_ = false;
        clear_img = has_custom_image_;
        has_custom_image_ = false;
        expires_at_us_ = 0;
    }
    if (auto* display = Board::GetInstance().GetDisplay()) {
#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
        display->ClearAgentStatus();
#endif
        if (clear_img) {
            display->SetPreviewRgb565(nullptr, 0, 0, 0, 0, 0);
        }
    }
}

void UsbHostBridge::OnTick() {
    {
        std::lock_guard<std::recursive_mutex> lock(bridge_cb_mutex_);
        if (bridge_callbacks_.on_tick) {
            bridge_callbacks_.on_tick();
        }
    }
    bool expired = false;
    bool active = false;
    bool hide_custom_img = false;
    const bool idle = Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
    {
        std::lock_guard lock(mutex_);
        active = has_data_;
        if (has_data_ && expires_at_us_ > 0 && esp_timer_get_time() >= expires_at_us_) {
            has_data_ = false;
            expires_at_us_ = 0;
            expired = true;
        }
        if (has_custom_image_ && !idle) {
            has_custom_image_ = false;
            hide_custom_img = true;
        }
    }
    auto* display = Board::GetInstance().GetDisplay();
    if (display == nullptr) {
        return;
    }
    if (hide_custom_img) {
        display->SetPreviewRgb565(nullptr, 0, 0, 0, 0, 0);
    }
#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
    if (expired) {
        display->ClearAgentStatus();
        return;
    }
    if (!active) {
        return;
    }
    display->SetAgentHudVisible(idle);
#else
    (void)expired;
    (void)active;
#endif
}

void UsbHostBridge::SetBridgeCallbacks(BridgeCallbacks callbacks) {
    std::lock_guard<std::recursive_mutex> lock(bridge_cb_mutex_);
    bridge_callbacks_ = std::move(callbacks);
}

bool UsbHostBridge::HandleSetTime(int64_t timestamp_ms, int timezone_offset_min) {
    if (timestamp_ms < 1700000000000LL) {
        return false;
    }
    struct timeval tv{};
    tv.tv_sec = static_cast<time_t>(timestamp_ms / 1000LL);
    tv.tv_usec = static_cast<suseconds_t>((timestamp_ms % 1000LL) * 1000LL);
    settimeofday(&tv, nullptr);

    const int clamped_offset = std::clamp(timezone_offset_min, -720, 840);
    const int abs_min = clamped_offset < 0 ? -clamped_offset : clamped_offset;
    char tz[24];
    std::snprintf(tz, sizeof(tz), "UTC%c%02d:%02d", clamped_offset >= 0 ? '-' : '+', abs_min / 60,
                  abs_min % 60);
    setenv("TZ", tz, 1);
    tzset();

    time_t now_sec = time(nullptr);
    struct tm local_tm{};
    localtime_r(&now_sec, &local_tm);
    char time_buf[32];
    std::strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &local_tm);
    ESP_LOGI(kTag, "USB time synced: %s (TZ=%s)", time_buf, tz);
    Application::GetInstance().OnTimeSynced();
    return true;
}

void UsbHostBridge::HandleLine(const std::string& line) {
    std::string_view sv(line);
    while (!sv.empty() &&
           (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    static constexpr std::string_view kFramePrefix = "@@DB1 ";
    if (sv.starts_with(kFramePrefix)) {
        sv.remove_prefix(kFramePrefix.size());
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
            sv.remove_prefix(1);
        }
    }
    if (sv.empty() || sv.front() != '{') {
        return;
    }
    cJSON* root = cJSON_Parse(sv.data());
    if (root == nullptr) {
        SendAck(false, "json_parse");
        return;
    }
    const std::string type = ReadJsonString(root, "type", 32);
    if (type == "bridge_hello") {
        cJSON_Delete(root);
        MarkHostActive();
        SendAck(true);
        return;
    }
    if (type == "agent_ping") {
        cJSON_Delete(root);
        MarkHostActive();
        SendAck(true);
        return;
    }
    if (type == "agent_clear") {
        cJSON_Delete(root);
        Application::GetInstance().Schedule([this]() { ClearStatus(); });
        SendAck(true);
        return;
    }
    if (type == "agent_sound") {
        const std::string sound = ReadJsonString(root, "sound", 32);
        cJSON_Delete(root);
        PlayNamedSound(sound.empty() ? "success" : sound);
        SendAck(true);
        return;
    }
    if (type == "agent_speak") {
        const std::string text = ReadJsonString(root, "text", 160);
        cJSON_Delete(root);
        if (!text.empty()) {
            Application::GetInstance().Schedule(
                [text]() { Application::GetInstance().WakeWordInvoke(text); });
        }
        SendAck(true);
        return;
    }
    if (type == "agent_audio_chunk") {
        const cJSON* data_item = cJSON_GetObjectItemCaseSensitive(root, "data");
        const int rate = static_cast<int>(ReadJsonInt64(root, "rate", 16000));
        if (cJSON_IsString(data_item) && data_item->valuestring != nullptr) {
            HandleAudioChunk(data_item->valuestring, rate);
        }
        cJSON_Delete(root);
        return;
    }
    if (type == "agent_audio_end") {
        cJSON_Delete(root);
        SendAck(true);
        return;
    }
    if (type == "mcp_res") {
        const int req_id = static_cast<int>(ReadJsonInt64(root, "id", 0));
        const bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok"));
        std::string result = ReadJsonString(root, "result", 256);
        if (result.empty()) {
            result = ReadJsonString(root, "error", 256);
        }
        cJSON_Delete(root);
        HandleMcpResponse(req_id, ok, result);
        return;
    }
    if (type == "http_res_begin") {
        HandleHttpResBegin(root);
        cJSON_Delete(root);
        return;
    }
    if (type == "http_res_chunk") {
        HandleHttpResChunk(root);
        cJSON_Delete(root);
        return;
    }
    if (type == "http_res_end") {
        HandleHttpResEnd(root);
        cJSON_Delete(root);
        return;
    }
    if (type == "bridge_rx_json") {
        const cJSON* payload = cJSON_GetObjectItemCaseSensitive(root, "p");
        {
            std::lock_guard<std::recursive_mutex> lock(bridge_cb_mutex_);
            if (bridge_callbacks_.on_rx_json && cJSON_IsObject(payload)) {
                bridge_callbacks_.on_rx_json(payload);
            }
        }
        cJSON_Delete(root);
        return;
    }
    if (type == "bridge_rx_audio") {
        const cJSON* data_item = cJSON_GetObjectItemCaseSensitive(root, "d");
        {
            std::lock_guard<std::recursive_mutex> lock(bridge_cb_mutex_);
            if (bridge_callbacks_.on_rx_audio && cJSON_IsString(data_item) &&
                data_item->valuestring != nullptr) {
                bridge_callbacks_.on_rx_audio(data_item->valuestring);
            }
        }
        cJSON_Delete(root);
        return;
    }
    if (type == "bridge_closed") {
        const std::string reason = ReadJsonString(root, "reason", 160);
        cJSON_Delete(root);
        {
            std::lock_guard<std::recursive_mutex> lock(bridge_cb_mutex_);
            if (bridge_callbacks_.on_closed) {
                bridge_callbacks_.on_closed(reason);
            }
        }
        return;
    }
    if (type == "dev_info") {
        cJSON_Delete(root);
        MarkHostActive();
        Application::GetInstance().Schedule([this]() { HandleDevInfo(); });
        return;
    }
    if (type == "dev_set_time") {
        const int64_t ts_ms = ReadJsonInt64(root, "timestamp_ms", 0);
        const int tz_off = static_cast<int>(ReadJsonInt64(root, "timezone_offset", 480));
        cJSON_Delete(root);
        MarkHostActive();
        const bool ok = HandleSetTime(ts_ms, tz_off);
        SendAck(ok, ok ? nullptr : "invalid_timestamp");
        return;
    }
    if (type == "dev_set_volume") {
        const int vol = std::clamp(static_cast<int>(ReadJsonInt64(root, "volume", 70)), 0, 100);
        cJSON_Delete(root);
        Application::GetInstance().Schedule([vol]() {
            if (auto* codec = Board::GetInstance().GetAudioCodec()) {
                codec->SetOutputVolume(vol);
            }
        });
        SendAck(true);
        return;
    }
    if (type == "dev_wifi_config") {
        const std::string ssid = ReadJsonString(root, "ssid", 64);
        const std::string password = ReadJsonString(root, "password", 64);
        const bool reconnect = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(root, "reconnect"));
        cJSON_Delete(root);
        if (ssid.empty()) {
            SendAck(false, "empty_ssid");
            return;
        }
        if (!wifi_handlers_.configure) {
            SendAck(false, "unsupported");
            return;
        }
        Application::GetInstance().Schedule([this, ssid, password, reconnect]() {
            if (wifi_handlers_.configure) {
                wifi_handlers_.configure(ssid, password, reconnect);
            }
        });
        SendAck(true);
        return;
    }
    if (type == "dev_wifi_power") {
        const bool enabled = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "enabled"));
        cJSON_Delete(root);
        if (!wifi_handlers_.set_power) {
            SendAck(false, "unsupported");
            return;
        }
        Application::GetInstance().Schedule([this, enabled]() {
            if (wifi_handlers_.set_power) {
                wifi_handlers_.set_power(enabled);
            }
        });
        SendAck(true);
        return;
    }
    if (type == "dev_reboot") {
        cJSON_Delete(root);
        SendAck(true);
        Application::GetInstance().Schedule([]() { Application::GetInstance().Reboot(); });
        return;
    }
    if (type == "dev_emotion") {
        const std::string emotion = ReadJsonString(root, "emotion", 32);
        const bool clear_hud = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(root, "clear_hud"));
        cJSON_Delete(root);
        Application::GetInstance().Schedule([this, emotion, clear_hud]() {
            if (clear_hud) {
                ClearStatus();
            }
            if (auto* disp = Board::GetInstance().GetDisplay(); disp && !emotion.empty()) {
                disp->SetEmotion(emotion.c_str());
            }
        });
        SendAck(true);
        return;
    }
    if (type == "dev_head") {
        HeadCommand cmd;
        cmd.cmd = ReadJsonString(root, "cmd", 24);
        cmd.x = static_cast<int>(ReadJsonInt64(root, "x", 90));
        cmd.y = static_cast<int>(ReadJsonInt64(root, "y", 94));
        cmd.duration_ms = static_cast<int>(ReadJsonInt64(root, "duration_ms", 0));
        cmd.action = ReadJsonString(root, "action", 32);
        cmd.recenter = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "recenter"));
        cmd.enabled = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(root, "enabled"));
        cJSON_Delete(root);
        if (!head_handler_) {
            SendAck(false, "no_head");
            return;
        }
        if (cmd.cmd == "status") {
            Application::GetInstance().Schedule([this, cmd = std::move(cmd)]() {
                if (!head_handler_) {
                    return;
                }
                const std::string st = head_handler_(cmd);
                std::string res = "{\"type\":\"dev_head_res\",\"ok\":true,\"status\":";
                res.append(st.empty() ? "{}" : st);
                res.push_back('}');
                SendJsonLine(res);
            });
            return;
        }
        Application::GetInstance().Schedule([this, cmd = std::move(cmd)]() {
            if (head_handler_) {
                head_handler_(cmd);
            }
        });
        SendAck(true);
        return;
    }
    if (type == "dev_cam_snap") {
        const int req_id = static_cast<int>(ReadJsonInt64(root, "id", 1));
        cJSON_Delete(root);
        HandleCameraSnap(req_id);
        return;
    }
    if (type == "dev_image_begin") {
        const size_t size =
            static_cast<size_t>(std::max<int64_t>(0, ReadJsonInt64(root, "size", 0)));
        const int duration_ms = static_cast<int>(ReadJsonInt64(root, "duration_ms", 0));
        cJSON_Delete(root);
        HandleImageBegin(size, duration_ms);
        return;
    }
    if (type == "dev_image_chunk") {
        const cJSON* data_item = cJSON_GetObjectItemCaseSensitive(root, "data");
        if (cJSON_IsString(data_item) && data_item->valuestring != nullptr) {
            HandleImageChunk(data_item->valuestring);
        }
        cJSON_Delete(root);
        return;
    }
    if (type == "dev_image_end") {
        cJSON_Delete(root);
        HandleImageEnd();
        return;
    }
    if (type == "dev_image_clear") {
        cJSON_Delete(root);
        ResetImageUpload();
        Application::GetInstance().Schedule([this]() {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                has_custom_image_ = false;
            }
            if (auto* disp = Board::GetInstance().GetDisplay()) {
                disp->SetPreviewRgb565(nullptr, 0, 0, 0, 0, 0);
            }
        });
        SendAck(true);
        return;
    }
#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
    if (type == "agent_status") {
        AgentStatus status;
        if (auto agent = ReadJsonString(root, "agent", 32); !agent.empty()) {
            status.agent = std::move(agent);
        }
        if (auto st = ReadJsonString(root, "status", 24); !st.empty()) {
            status.status = std::move(st);
        }
        status.task = ReadJsonString(root, "task", 120);
        status.usage = ReadJsonString(root, "usage", 64);
        status.cost = ReadJsonString(root, "cost", 24);
        status.step = ReadJsonString(root, "step", 24);
        status.elapsed = ReadJsonString(root, "elapsed", 24);
        status.detail = ReadJsonString(root, "detail", 80);
        status.progress = static_cast<int>(ReadJsonInt64(root, "progress", -1));
        if (status.progress >= 0) {
            status.progress = std::clamp(status.progress, 0, 100);
        }
        status.tokens = ReadJsonInt64(root, "tokens", -1);
        status.tokens_in = ReadJsonInt64(root, "tokens_in", -1);
        status.tokens_out = ReadJsonInt64(root, "tokens_out", -1);
        status.tokens_limit = ReadJsonInt64(root, "tokens_limit", -1);
        const int64_t ttl = ReadJsonInt64(root, "ttl_ms", 60000);
        status.ttl_ms = static_cast<int>(std::clamp<int64_t>(ttl, 0, 3'600'000));
        status.notify = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "notify"));
        const std::string sound = ReadJsonString(root, "sound", 32);
        cJSON_Delete(root);

        Application::GetInstance().Schedule(
            [this, status = std::move(status)]() { ApplyStatus(status); });
        if (!sound.empty()) {
            PlayNamedSound(sound);
        }
        SendAck(true);
        return;
    }
#endif
    cJSON_Delete(root);
}

void UsbHostBridge::Run() {
    std::string line;
    line.reserve(256);
    uint8_t chunk[256];
    bool was_connected = false;
    bool dropping_long_line = false;

    while (running_.load()) {
        const bool connected = usb_serial_jtag_is_connected();
        if (!connected) {
            if (was_connected) {
                was_connected = false;
                host_bridge_active_.store(false);
                line.clear();
                dropping_long_line = false;
                CancelAllHttpRequests("usb_disconnected");
                {
                    std::lock_guard<std::recursive_mutex> lock(bridge_cb_mutex_);
                    if (bridge_callbacks_.on_closed) {
                        bridge_callbacks_.on_closed("usb_disconnected");
                    }
                }
                Application::GetInstance().Schedule([this]() {
                    ClearStatus();
                    if (on_host_disconnect_) {
                        on_host_disconnect_();
                    }
                });
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        if (!was_connected) {
            was_connected = true;
            time_t now_sec = time(nullptr);
            struct tm local_tm{};
            localtime_r(&now_sec, &local_tm);
            if ((local_tm.tm_year + 1900) < 2024) {
                SendJsonLine("{\"type\":\"dev_time_req\"}");
            }
        }

        const int n = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), pdMS_TO_TICKS(100));
        if (n <= 0) {
            continue;
        }
        for (int i = 0; i < n; ++i) {
            const char c = static_cast<char>(chunk[i]);
            if (c == '\n') {
                if (!dropping_long_line && !line.empty()) {
                    HandleLine(line);
                }
                line.clear();
                dropping_long_line = false;
            } else if (c != '\r') {
                if (!dropping_long_line && line.size() < kMaxLineBytes) {
                    line.push_back(c);
                } else {
                    line.clear();
                    dropping_long_line = true;
                }
            }
        }
    }
}
