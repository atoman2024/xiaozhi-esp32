#pragma once

#include <driver/temperature_sensor.h>
#include <esp_err.h>
#include <esp_timer.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>

class DeskbotThermalGuard {
public:
    static constexpr int32_t kDefaultCutoffC = 70;
    static constexpr int32_t kMinCutoffC = 50;
    static constexpr int32_t kMaxCutoffC = 80;

    struct Status {
        std::optional<float> temperature_c;
        int32_t cutoff_c = kDefaultCutoffC;
        int64_t over_cutoff_ms = 0;
        esp_err_t sample_error = ESP_ERR_INVALID_STATE;
        esp_err_t sleep_error = ESP_OK;
        bool tripped = false;
    };

    // Called once from the ESP timer task after the trip is latched. The callback must
    // return only after muting the amplifier and inhibiting all further servo PWM,
    // without waiting for the application loop. Stopping PWM does not cut servo power.
    // The guard then enters ten minutes of timed deep sleep.
    using ShutdownCallback = std::function<void()>;

    // The board and MCP callbacks share this firmware-lifetime instance.
    static DeskbotThermalGuard& GetInstance();

    // Call from board initialization, after the shutdown targets exist. A failed
    // start can be retried; a successful start cannot be repeated.
    esp_err_t Start(ShutdownCallback shutdown);

    // Task-safe cached reads. After a trip, Status retains the triggering sample,
    // while GetTemperature returns false (there is no live sample).
    Status GetStatus() const;
    bool GetTemperature(float& celsius) const;
    void RegisterMcpTool() const;

    // Trusted local maintenance only (e.g. wired service console). Do not register
    // this as an MCP/network handler. Writes NVS deskbot_thermal/cutoff_c (signed i32)
    // and takes effect on the next successful Start, normally after reboot.
    static esp_err_t StoreCutoffForLocalMaintenance(int32_t cutoff_c);

private:
    DeskbotThermalGuard() = default;
    ~DeskbotThermalGuard() = default;
    void Sample();
    void EnterCooldown();

    temperature_sensor_handle_t sensor_ = nullptr;
    esp_timer_handle_t timer_ = nullptr;
    ShutdownCallback shutdown_;
    mutable std::mutex status_mutex_;
    Status status_;
    int64_t last_sample_us_ = 0;
    std::optional<int64_t> hot_since_us_;
};
