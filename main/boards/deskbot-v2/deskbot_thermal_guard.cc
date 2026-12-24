#include "deskbot_thermal_guard.h"

#include <esp_log.h>
#include <esp_sleep.h>
#include <nvs.h>

#include <cmath>
#include <utility>

#include "mcp_server.h"

namespace {
constexpr char kTag[] = "DeskbotThermal";
constexpr char kNvsNamespace[] = "deskbot_thermal";
constexpr char kCutoffKey[] = "cutoff_c";
constexpr int64_t kSamplePeriodUs = 1'000'000;
constexpr int64_t kMaxSampleGapUs = 1'500'000;
constexpr int64_t kSustainUs = 30'000'000;
constexpr uint64_t kCooldownUs = 10 * 60 * 1'000'000ULL;

bool ValidCutoff(int32_t cutoff_c) {
    return cutoff_c >= DeskbotThermalGuard::kMinCutoffC &&
           cutoff_c <= DeskbotThermalGuard::kMaxCutoffC;
}

int32_t ReadCutoff() {
    nvs_handle_t nvs;
    int32_t cutoff_c = 0;
    auto err = nvs_open(kNvsNamespace, NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        err = nvs_get_i32(nvs, kCutoffKey, &cutoff_c);
        nvs_close(nvs);
    }
    if (err == ESP_OK) {
        if (ValidCutoff(cutoff_c)) {
            return cutoff_c;
        }
        ESP_LOGW(kTag, "Stored cutoff outside allowed range; using default");
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(kTag, "Could not read stored cutoff (%s); using default", esp_err_to_name(err));
    }
    return DeskbotThermalGuard::kDefaultCutoffC;
}
}  // namespace

DeskbotThermalGuard& DeskbotThermalGuard::GetInstance() {
    static DeskbotThermalGuard guard;
    return guard;
}

esp_err_t DeskbotThermalGuard::Start(ShutdownCallback shutdown) {
    if (timer_ != nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!shutdown) {
        return ESP_ERR_INVALID_ARG;
    }

    const auto cutoff_c = ReadCutoff();
    // This ESP32-S3 sensor range covers the cutoff limits with margin on the hot side.
    const temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
    esp_timer_handle_t timer = nullptr;
    temperature_sensor_handle_t sensor = nullptr;
    auto err = temperature_sensor_install(&config, &sensor);
    bool enabled = false;
    if (err == ESP_OK) {
        err = temperature_sensor_enable(sensor);
        enabled = err == ESP_OK;
    }
    if (err == ESP_OK) {
        const esp_timer_create_args_t args = {
            .callback = [](void* arg) { static_cast<DeskbotThermalGuard*>(arg)->Sample(); },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "deskbot_thermal",
            .skip_unhandled_events = false,  // Sample even if automatic light sleep is enabled.
        };
        err = esp_timer_create(&args, &timer);
    }
    {
        std::lock_guard lock(status_mutex_);
        status_.cutoff_c = cutoff_c;
        status_.sample_error = ESP_ERR_INVALID_STATE;  // No sample yet.
    }
    if (err == ESP_OK) {
        sensor_ = sensor;
        timer_ = timer;
        shutdown_ = std::move(shutdown);
        err = esp_timer_start_periodic(timer, kSamplePeriodUs);
    }
    if (err == ESP_OK) {
        return ESP_OK;
    }

    if (timer != nullptr) {
        esp_timer_delete(timer);
    }
    if (enabled) {
        temperature_sensor_disable(sensor);
    }
    if (sensor != nullptr) {
        temperature_sensor_uninstall(sensor);
    }
    sensor_ = nullptr;
    timer_ = nullptr;
    shutdown_ = {};
    {
        std::lock_guard lock(status_mutex_);
        status_.sample_error = err;
    }
    ESP_LOGE(kTag, "Could not start thermal monitoring: %s", esp_err_to_name(err));
    return err;
}

void DeskbotThermalGuard::Sample() {
    float celsius = 0;
    auto err = temperature_sensor_get_celsius(sensor_, &celsius);
    if (err == ESP_OK && !std::isfinite(celsius)) {
        err = ESP_ERR_INVALID_RESPONSE;
    }
    const auto now = esp_timer_get_time();
    {
        std::lock_guard lock(status_mutex_);
        if (status_.tripped) {
            return;
        }
        status_.sample_error = err;
        status_.temperature_c = err == ESP_OK ? std::optional<float>(celsius) : std::nullopt;
        status_.over_cutoff_ms = 0;

        if (err != ESP_OK || celsius < status_.cutoff_c) {
            hot_since_us_.reset();
        } else {
            if (!hot_since_us_ || now <= last_sample_us_ ||
                now - last_sample_us_ > kMaxSampleGapUs) {
                hot_since_us_ = now;
            }
            const auto hot_us = now - *hot_since_us_;
            status_.over_cutoff_ms = hot_us / 1'000;
            status_.tripped = hot_us >= kSustainUs;
        }
        last_sample_us_ = now;
        if (!status_.tripped) {
            return;
        }
    }

    // Stop taking samples before calling board code. The latch remains set even if
    // configuring deep sleep fails; the callback must leave both outputs inhibited.
    esp_timer_stop(timer_);
    shutdown_();
    EnterCooldown();
}

void DeskbotThermalGuard::EnterCooldown() {
    ESP_LOGW(kTag, "Sustained chip overtemperature; entering cooldown");
    auto err = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    if (err == ESP_OK) {
        err = esp_sleep_enable_timer_wakeup(kCooldownUs);
    }
    if (err == ESP_OK) {
        esp_deep_sleep_start();
    }
    ESP_LOGE(kTag, "Could not configure cooldown wakeup: %s; outputs remain inhibited",
             esp_err_to_name(err));
    std::lock_guard lock(status_mutex_);
    status_.sleep_error = err;
}

DeskbotThermalGuard::Status DeskbotThermalGuard::GetStatus() const {
    std::lock_guard lock(status_mutex_);
    auto status = status_;
    const auto now = esp_timer_get_time();
    if (!status.tripped && status.temperature_c &&
        (now < last_sample_us_ || now - last_sample_us_ > kMaxSampleGapUs)) {
        status.temperature_c.reset();
        status.over_cutoff_ms = 0;
        status.sample_error = ESP_ERR_TIMEOUT;
    }
    return status;
}

bool DeskbotThermalGuard::GetTemperature(float& celsius) const {
    const auto status = GetStatus();
    if (status.tripped || !status.temperature_c) {
        return false;
    }
    celsius = *status.temperature_c;
    return true;
}

void DeskbotThermalGuard::RegisterMcpTool() const {
    McpServer::GetInstance().AddTool(
        "self.deskbot.get_thermal", "Read the ESP32-S3 chip temperature and thermal guard status.",
        PropertyList(), [this](const PropertyList&) -> ToolResult {
            const auto status = GetStatus();
            CJsonUniquePtr json(cJSON_CreateObject());
            if (!json ||
                !(status.temperature_c ? cJSON_AddNumberToObject(json.get(), "chip_temperature_c",
                                                                 *status.temperature_c)
                                       : cJSON_AddNullToObject(json.get(), "chip_temperature_c")) ||
                !cJSON_AddNumberToObject(json.get(), "cutoff_c", status.cutoff_c) ||
                !cJSON_AddNumberToObject(json.get(), "over_cutoff_ms", status.over_cutoff_ms) ||
                !cJSON_AddBoolToObject(json.get(), "tripped", status.tripped) ||
                !cJSON_AddStringToObject(json.get(), "sample_error",
                                         esp_err_to_name(status.sample_error)) ||
                !cJSON_AddStringToObject(json.get(), "sleep_error",
                                         esp_err_to_name(status.sleep_error))) {
                return std::unexpected("Failed to allocate thermal status");
            }
            return json.release();
        });
}

esp_err_t DeskbotThermalGuard::StoreCutoffForLocalMaintenance(int32_t cutoff_c) {
    if (!ValidCutoff(cutoff_c)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t nvs;
    auto err = nvs_open(kNvsNamespace, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_i32(nvs, kCutoffKey, cutoff_c);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}
