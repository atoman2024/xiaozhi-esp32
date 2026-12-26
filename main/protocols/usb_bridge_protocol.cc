#include "usb_bridge_protocol.h"

#include <esp_log.h>
#include <mbedtls/base64.h>

#include <cstring>
#include <vector>

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "settings.h"
#include "system_info.h"

namespace {
constexpr char kTag[] = "UsbBridge";
}  // namespace

UsbBridgeProtocol::UsbBridgeProtocol(SendLineFn send_line, DetachFn on_detach)
    : send_line_(std::move(send_line)), on_detach_(std::move(on_detach)) {
    event_group_ = xEventGroupCreate();
}

UsbBridgeProtocol::~UsbBridgeProtocol() {
    if (on_detach_) {
        on_detach_();
    }
    SetMcpConnected(false);
    connected_.store(false);
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
        event_group_ = nullptr;
    }
}

bool UsbBridgeProtocol::Start() { return true; }

bool UsbBridgeProtocol::IsAudioChannelOpened() const {
    return connected_.load() && !error_occurred_ && !IsTimeout();
}

void UsbBridgeProtocol::CloseAudioChannel(bool send_goodbye) {
    (void)send_goodbye;
    const bool was_open = connected_.exchange(false);
    SetMcpConnected(false);
    if (was_open && send_line_) {
        send_line_("{\"type\":\"bridge_close\"}");
    }
    const auto state = Application::GetInstance().GetDeviceState();
    const bool stuck_in_call = (state == kDeviceStateListening || state == kDeviceStateSpeaking ||
                                state == kDeviceStateConnecting);
    if ((was_open || stuck_in_call) && on_audio_channel_closed_ != nullptr) {
        on_audio_channel_closed_();
    }
}

bool UsbBridgeProtocol::OpenAudioChannel() {
    if (!send_line_) {
        return false;
    }
    SetMcpConnected(false);
    session_id_.clear();
    error_occurred_ = false;
    connected_.store(false);
    {
        std::lock_guard<std::mutex> lock(reason_mutex_);
        close_reason_.clear();
    }
    xEventGroupClearBits(event_group_, kHelloEventBit | kClosedEventBit);

    Settings ws_settings("websocket", false);
    const std::string ws_url = ws_settings.GetString("url");
    const std::string ws_token = ws_settings.GetString("token");
    const int saved_ver = ws_settings.GetInt("version");
    if (saved_ver != 0) {
        version_ = saved_ver;
    }

    Settings wifi_settings("wifi", false);
    std::string ota_url = wifi_settings.GetString("ota_url");
    if (ota_url.empty()) {
        ota_url = CONFIG_OTA_URL;
    }

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return false;
    }
    cJSON_AddStringToObject(root, "type", "bridge_open");
    cJSON_AddStringToObject(root, "ota_url", ota_url.c_str());
    cJSON_AddStringToObject(root, "device_id", SystemInfo::GetMacAddress().c_str());
    cJSON_AddStringToObject(root, "client_id", Board::GetInstance().GetUuid().c_str());
    cJSON_AddStringToObject(root, "user_agent", SystemInfo::GetUserAgent().c_str());
    cJSON_AddStringToObject(root, "ws_url", ws_url.c_str());
    cJSON_AddStringToObject(root, "ws_token", ws_token.c_str());
    cJSON_AddNumberToObject(root, "ws_version", version_);

    cJSON* hello = cJSON_CreateObject();
    cJSON_AddStringToObject(hello, "type", "hello");
    cJSON_AddNumberToObject(hello, "version", version_);
    // Keep USB tunnel JSON compact: advertise MCP without multi-KB glyph_push bitmaps.
    cJSON* features = cJSON_AddObjectToObject(hello, "features");
    if (features != nullptr) {
        cJSON_AddBoolToObject(features, "mcp", true);
        cJSON_AddBoolToObject(features, "aec", false);
    }
    cJSON_AddStringToObject(hello, "transport", "websocket");
    cJSON* audio_params = cJSON_CreateObject();
    cJSON_AddStringToObject(audio_params, "format", "opus");
    cJSON_AddNumberToObject(audio_params, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio_params, "channels", 1);
    cJSON_AddNumberToObject(audio_params, "frame_duration", OPUS_FRAME_DURATION_MS);
    cJSON_AddItemToObject(hello, "audio_params", audio_params);
    cJSON_AddItemToObject(root, "hello", hello);

    char* json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json_str == nullptr) {
        return false;
    }
    const bool sent = send_line_(json_str);
    cJSON_free(json_str);
    if (!sent) {
        SetError(Lang::Strings::SERVER_NOT_CONNECTED);
        return false;
    }

    ESP_LOGI(kTag, "Waiting for Mac USB bridge handshake...");
    const EventBits_t bits = xEventGroupWaitBits(event_group_, kHelloEventBit | kClosedEventBit,
                                                 pdTRUE, pdFALSE, pdMS_TO_TICKS(8000));
    if (!(bits & kHelloEventBit)) {
        std::string reason;
        {
            std::lock_guard<std::mutex> lock(reason_mutex_);
            reason = close_reason_;
        }
        ESP_LOGE(kTag, "USB bridge open failed: %s",
                 reason.empty() ? "timeout (start USB host bridge on PC)" : reason.c_str());
        SetError(Lang::Strings::SERVER_TIMEOUT, reason.empty() ? "USB bridge timeout" : reason);
        return false;
    }

    last_incoming_time_ = std::chrono::steady_clock::now();
    if (on_audio_channel_opened_ != nullptr) {
        on_audio_channel_opened_();
    }
    return true;
}

bool UsbBridgeProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    if (!connected_.load() || !send_line_ || !packet || packet->payload.empty()) {
        return false;
    }
    const size_t in_len = packet->payload.size();
    const size_t b64_cap = ((in_len + 2) / 3) * 4 + 4;
    std::string line;
    line.reserve(b64_cap + 40);
    line.append("{\"type\":\"bridge_tx_audio\",\"d\":\"");
    const size_t prefix_len = line.size();
    line.resize(prefix_len + b64_cap);
    size_t out_len = 0;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(line.data() + prefix_len), b64_cap,
                              &out_len, packet->payload.data(), in_len) != 0) {
        return false;
    }
    line.resize(prefix_len + out_len);
    line.append("\"}");
    return send_line_(line);
}

bool UsbBridgeProtocol::SendText(const std::string& text) {
    if (!connected_.load() || !send_line_ || text.empty()) {
        return false;
    }
    std::string wrapped;
    wrapped.reserve(text.size() + 32);
    wrapped.append("{\"type\":\"bridge_tx_json\",\"p\":");
    wrapped.append(text);
    wrapped.push_back('}');
    if (!send_line_(wrapped)) {
        ESP_LOGE(kTag, "Failed to forward JSON over USB bridge");
        SetError(Lang::Strings::SERVER_ERROR);
        return false;
    }
    return true;
}

void UsbBridgeProtocol::ParseServerHello(const cJSON* root) {
    const cJSON* session_id = cJSON_GetObjectItemCaseSensitive(root, "session_id");
    if (cJSON_IsString(session_id) && session_id->valuestring != nullptr) {
        session_id_ = session_id->valuestring;
        ESP_LOGI(kTag, "USB bridge session ID: %s", session_id_.c_str());
    }
    SetMcpConnected(true);
    SetMcpSession(session_id_);

    const cJSON* audio_params = cJSON_GetObjectItemCaseSensitive(root, "audio_params");
    if (cJSON_IsObject(audio_params)) {
        const cJSON* sr = cJSON_GetObjectItemCaseSensitive(audio_params, "sample_rate");
        if (cJSON_IsNumber(sr) && sr->valueint > 0) {
            server_sample_rate_ = sr->valueint;
        }
        const cJSON* fd = cJSON_GetObjectItemCaseSensitive(audio_params, "frame_duration");
        if (cJSON_IsNumber(fd) && fd->valueint > 0) {
            server_frame_duration_ = fd->valueint;
        }
    }
    connected_.store(true);
    last_incoming_time_ = std::chrono::steady_clock::now();
    xEventGroupSetBits(event_group_, kHelloEventBit);
}

void UsbBridgeProtocol::OnHostRxJson(const cJSON* root) {
    if (!cJSON_IsObject(root)) {
        return;
    }
    last_incoming_time_ = std::chrono::steady_clock::now();
    const cJSON* type = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(type) || type->valuestring == nullptr) {
        return;
    }
    if (std::strcmp(type->valuestring, "hello") == 0) {
        ParseServerHello(root);
        return;
    }
    if (on_incoming_json_ != nullptr) {
        on_incoming_json_(root);
    }
}

void UsbBridgeProtocol::OnHostRxAudio(const char* b64_data) {
    if (!connected_.load() || b64_data == nullptr || on_incoming_audio_ == nullptr) {
        return;
    }
    const size_t b64_len = std::strlen(b64_data);
    if (b64_len == 0) {
        return;
    }
    std::vector<uint8_t> raw((b64_len * 3) / 4 + 4);
    size_t out_len = 0;
    if (mbedtls_base64_decode(raw.data(), raw.size(), &out_len,
                              reinterpret_cast<const unsigned char*>(b64_data), b64_len) != 0 ||
        out_len == 0) {
        return;
    }
    raw.resize(out_len);
    last_incoming_time_ = std::chrono::steady_clock::now();
    on_incoming_audio_(std::make_unique<AudioStreamPacket>(
        AudioStreamPacket{.sample_rate = server_sample_rate_,
                          .frame_duration = server_frame_duration_,
                          .timestamp = 0,
                          .payload = std::move(raw)}));
}

void UsbBridgeProtocol::OnHostClosed(const std::string& reason) {
    {
        std::lock_guard<std::mutex> lock(reason_mutex_);
        close_reason_ = reason;
    }
    xEventGroupSetBits(event_group_, kClosedEventBit);
    const bool was_open = connected_.exchange(false);
    SetMcpConnected(false);
    const auto state = Application::GetInstance().GetDeviceState();
    const bool stuck_in_call = (state == kDeviceStateListening || state == kDeviceStateSpeaking ||
                                state == kDeviceStateConnecting);
    if ((was_open || stuck_in_call) && on_audio_channel_closed_ != nullptr) {
        on_audio_channel_closed_();
    }
}

void UsbBridgeProtocol::CheckInactivityTimeout() {
    if (!connected_.load()) {
        // Self-heal if Application ever remains in listening/speaking after bridge disconnect.
        const auto state = Application::GetInstance().GetDeviceState();
        if ((state == kDeviceStateListening || state == kDeviceStateSpeaking) &&
            on_audio_channel_closed_ != nullptr) {
            ESP_LOGW(kTag,
                     "USB voice bridge closed while device in active state, returning to idle");
            on_audio_channel_closed_();
        }
        return;
    }
    const auto elapsed = std::chrono::steady_clock::now() - last_incoming_time_;
    if (elapsed > std::chrono::seconds(25)) {
        ESP_LOGW(kTag, "USB voice bridge inactivity timeout (>25s), closing session");
        OnHostClosed("inactivity_timeout");
    }
}
