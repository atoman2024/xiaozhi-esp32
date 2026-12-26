#ifndef USB_BRIDGE_PROTOCOL_H
#define USB_BRIDGE_PROTOCOL_H

#include "protocol.h"

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>

// Protocol implementation that tunnels XiaoZhi voice sessions (Opus audio + JSON/MCP)
// over USB Serial/JTAG through the local Mac/PC bridge to the remote cloud WebSocket.
// This lets the ESP32-S3 keep Wi-Fi powered off while preserving local wake-word detection.
class UsbBridgeProtocol : public Protocol {
public:
    using SendLineFn = std::function<bool(const std::string&)>;
    using DetachFn = std::function<void()>;

    UsbBridgeProtocol(SendLineFn send_line, DetachFn on_detach = nullptr);
    ~UsbBridgeProtocol() override;

    bool Start() override;
    bool OpenAudioChannel() override;
    void CloseAudioChannel(bool send_goodbye = true) override;
    bool IsAudioChannelOpened() const override;
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;

    // Called from UsbAgentMonitor's receive task.
    void OnHostRxJson(const cJSON* root);
    void OnHostRxAudio(const char* b64_data);
    void OnHostClosed(const std::string& reason);
    void CheckInactivityTimeout();

protected:
    bool SendText(const std::string& text) override;

private:
    static constexpr EventBits_t kHelloEventBit = 1 << 0;
    static constexpr EventBits_t kClosedEventBit = 1 << 1;

    void ParseServerHello(const cJSON* root);

    SendLineFn send_line_;
    DetachFn on_detach_;
    EventGroupHandle_t event_group_ = nullptr;
    std::atomic<bool> connected_{false};
    std::mutex reason_mutex_;
    std::string close_reason_;
    int version_ = 1;
};

#endif  // USB_BRIDGE_PROTOCOL_H
