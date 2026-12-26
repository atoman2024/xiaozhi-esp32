#ifndef USB_HOST_BRIDGE_H
#define USB_HOST_BRIDGE_H

#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <http.h>
#include <network_interface.h>

#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
#include "agent_status.h"
#endif

// Bidirectional USB Serial/JTAG host bridge for cloud voice forwarding, host time sync,
// media/camera transfer, reverse MCP actions, and optional Agent HUD updates.
class UsbHostBridge {
public:
    struct HeadCommand {
        std::string cmd;
        int x = 90;
        int y = 94;
        int duration_ms = 0;
        std::string action;
        bool recenter = true;
        bool enabled = true;
    };

    struct WifiStatus {
        bool enabled = false;
        bool connected = false;
        std::string ssid;
        std::string ip;
        int rssi = 0;
        int channel = 0;
    };

    struct WifiHandlers {
        std::function<WifiStatus()> get_status;
        std::function<bool(bool enabled)> set_power;
        std::function<void(const std::string& ssid, const std::string& password, bool reconnect)>
            configure;
    };

    struct BridgeCallbacks {
        std::function<void(const cJSON*)> on_rx_json;
        std::function<void(const char*)> on_rx_audio;
        std::function<void(const std::string&)> on_closed;
        std::function<void()> on_tick;
    };

    using NotifyCallback = std::function<void(const std::string& emotion)>;
    // Runs on the main task; returns a compact JSON object string (or plain status text).
    using HeadCommandHandler = std::function<std::string(const HeadCommand&)>;
    using HostEventCallback = std::function<void()>;

    struct Options {
        NotifyCallback on_notify;
        HeadCommandHandler head_handler;
        WifiHandlers wifi_handlers;
        HostEventCallback on_host_hello;
        HostEventCallback on_host_disconnect;
    };

    UsbHostBridge() = default;
    ~UsbHostBridge();

    UsbHostBridge(const UsbHostBridge&) = delete;
    UsbHostBridge& operator=(const UsbHostBridge&) = delete;

    void Start(Options options = {});
    void SetBridgeCallbacks(BridgeCallbacks callbacks);
    bool SendRawJsonLine(const std::string& json_line) { return SendJsonLine(json_line); }
    bool SendBridgeProbe();
    bool IsHostBridgeActive() const { return host_bridge_active_.load(); }
    std::unique_ptr<Http> CreateProxyHttp();
    NetworkInterface* GetProxyNetwork(NetworkInterface* fallback);

private:
    struct HttpProxyState;
    class UsbProxyHttp;
    class UsbProxyNetwork;

    static void TaskEntry(void* arg);
    void Run();
    void HandleLine(const std::string& line);
    void MarkHostActive();
    void HandleDevInfo();
    bool HandleSetTime(int64_t timestamp_ms, int timezone_offset_min);
    void OnTick();
    bool SendJsonLine(const std::string& json_line);
    void SendAck(bool ok, const char* error = nullptr);

    // Implemented in usb_host_bridge_media.cc
    void HandleCameraSnap(int req_id);
    void HandleImageBegin(size_t expected_size, int duration_ms);
    void HandleImageChunk(const char* b64_data);
    void HandleImageEnd();
    void ResetImageUpload();
    void PlayNamedSound(const std::string& sound);
    void HandleAudioChunk(const char* b64_data, int sample_rate);

    // Implemented in usb_host_bridge_mcp.cc
    void RegisterMcpTools();
    std::expected<std::string, std::string> ExecuteRemoteAction(const std::string& action,
                                                                const std::string& arg);
    void HandleMcpResponse(int req_id, bool ok, const std::string& result);

    // Implemented in usb_host_bridge_http.cc
    void HandleHttpResBegin(const cJSON* root);
    void HandleHttpResChunk(const cJSON* root);
    void HandleHttpResEnd(const cJSON* root);
    void CancelAllHttpRequests(const char* error);
    bool SendHttpReqChunks(int req_id, const char* data, size_t size);

#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
    void ApplyStatus(const AgentStatus& status);
#endif
    void ClearStatus();

    std::atomic<bool> running_{false};
    std::atomic<bool> host_bridge_active_{false};
    TaskHandle_t task_ = nullptr;
    SemaphoreHandle_t task_exited_ = nullptr;
    StackType_t* task_stack_ = nullptr;
    StaticTask_t* task_buffer_ = nullptr;
    esp_timer_handle_t tick_timer_ = nullptr;
    NotifyCallback on_notify_;
    HeadCommandHandler head_handler_;
    WifiHandlers wifi_handlers_;
    HostEventCallback on_host_hello_;
    HostEventCallback on_host_disconnect_;

    std::mutex mutex_;
    bool has_data_ = false;
    bool has_custom_image_ = false;
    int64_t expires_at_us_ = 0;

    uint8_t* img_upload_buf_ = nullptr;
    size_t img_upload_cap_ = 0;
    size_t img_upload_len_ = 0;
    int img_upload_duration_ms_ = 0;

    std::mutex tx_mutex_;
    std::mutex rpc_mutex_;
    std::condition_variable rpc_cv_;
    uint32_t next_rpc_id_ = 1;
    int pending_rpc_id_ = 0;
    bool pending_rpc_done_ = false;
    bool pending_rpc_ok_ = false;
    std::string pending_rpc_result_;

    std::recursive_mutex bridge_cb_mutex_;
    BridgeCallbacks bridge_callbacks_;

    std::mutex http_mutex_;
    uint32_t next_http_id_ = 1;
    std::map<int, std::shared_ptr<HttpProxyState>> http_requests_;
    std::unique_ptr<NetworkInterface> proxy_network_;
};

#endif  // USB_HOST_BRIDGE_H
