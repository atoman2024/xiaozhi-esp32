#include "deskbot_servo_controller.h"

#include <driver/ledc.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <nvs.h>

#include <array>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <latch>
#include <map>
#include <thread>
#include <utility>

#include "deskbot_head.h"
#include "mcp_server.h"

// Only the platform is doubled. This thread runs the real controller task with a logical
// clock. Each Advance() waits until that task has finished processing the new time.
struct HostTask {
    std::mutex mutex;
    std::condition_variable cv;
    std::thread thread;
    unsigned wait_count = 0;
    bool notified = false;
};
struct HostSemaphore {
    std::mutex mutex;
    std::condition_variable cv;
    bool given = false;
};

namespace {
using Controller = DeskbotServoController;
using Mapping = Controller::HardwareMapping;
using Mode = Controller::AxisMode;
using Result = Controller::Result;
using Step = Controller::Step;
constexpr Controller::AxisPins kPins{GPIO_NUM_16, GPIO_NUM_15};
HostTask task;
std::atomic<int64_t> clock_us{0};
std::array<int, 2> configured_pins{-1, -1};
std::array<uint32_t, 2> duty{};
std::array<uint32_t, 2> staged_duty{};
std::array<unsigned, 2> writes{};
std::latch blocked_write(1), release_write(1);
bool block_next_write = false;
int timer_configs = 0;
unsigned resets = 0, stops = 0;
bool fail_write = false, fail_stop = false, fail_task = false, fail_commit = false;
int fail_channel = -1;
std::optional<int32_t> persisted_idle, pending_idle;

struct VoiceTool {
    PropertyList properties;
    ToolCallback call;
};
std::map<std::string, VoiceTool> voice;
}  // namespace

int64_t esp_timer_get_time() { return clock_us.load(); }

int gpio_reset_pin(gpio_num_t pin) {
    ++resets;
    for (size_t i = 0; i < duty.size(); ++i) {
        if (configured_pins[i] == pin) {
            duty[i] = 0;
        }
    }
    return ESP_OK;
}

int gpio_set_pull_mode(gpio_num_t, gpio_pull_mode_t mode) {
    assert(mode == GPIO_PULLDOWN_ONLY);
    return ESP_OK;
}

int ledc_timer_config(const ledc_timer_config_t* cfg) {
    assert(cfg->speed_mode == LEDC_LOW_SPEED_MODE && cfg->duty_resolution == LEDC_TIMER_14_BIT);
    assert(cfg->timer_num == LEDC_TIMER_3 && cfg->freq_hz == 50);
    ++timer_configs;
    return ESP_OK;
}

int ledc_channel_config(const ledc_channel_config_t* cfg) {
    assert(cfg->timer_sel == LEDC_TIMER_3 && cfg->speed_mode == LEDC_LOW_SPEED_MODE);
    assert(cfg->duty == 0 && cfg->hpoint == 0);
    configured_pins.at(cfg->channel - 6) = cfg->gpio_num;
    return cfg->channel == fail_channel ? -1 : ESP_OK;
}

int ledc_stop(ledc_mode_t, ledc_channel_t channel, uint32_t idle) {
    assert(idle == 0);
    ++stops;
    if (fail_stop) {
        return -1;
    }
    duty.at(channel - 6) = 0;
    return ESP_OK;
}

int ledc_set_duty(ledc_mode_t, ledc_channel_t channel, uint32_t value) {
    assert(value != 0 && value < (1 << 14));
    if (fail_write) {
        return -1;
    }
    staged_duty.at(channel - 6) = value;
    return ESP_OK;
}

int ledc_update_duty(ledc_mode_t, ledc_channel_t channel) {
    if (std::exchange(block_next_write, false)) {
        blocked_write.count_down();
        release_write.wait();
    }
    duty.at(channel - 6) = staged_duty.at(channel - 6);
    ++writes.at(channel - 6);
    return ESP_OK;
}

int xTaskCreate(void (*entry)(void*), const char*, unsigned, void* context, unsigned priority,
                TaskHandle_t* out) {
    assert(priority == tskIDLE_PRIORITY + 1);
    if (fail_task) {
        return 0;
    }
    task.wait_count = 0;
    task.notified = false;
    *out = &task;
    task.thread = std::thread(entry, context);
    return pdPASS;
}

void xTaskNotifyGive(TaskHandle_t handle) {
    std::lock_guard lock(handle->mutex);
    handle->notified = true;
    handle->cv.notify_all();
}

unsigned ulTaskNotifyTake(int, TickType_t ticks) {
    std::unique_lock lock(task.mutex);
    const int64_t deadline = clock_us + ticks * 1000000 / configTICK_RATE_HZ;
    ++task.wait_count;
    task.cv.notify_all();
    task.cv.wait(lock, [&] { return task.notified || clock_us >= deadline; });
    return std::exchange(task.notified, false);
}

void vTaskDelete(TaskHandle_t) {}

SemaphoreHandle_t xSemaphoreCreateBinary() { return new HostSemaphore; }

void xSemaphoreGive(SemaphoreHandle_t sem) {
    std::lock_guard lock(sem->mutex);
    sem->given = true;
    sem->cv.notify_all();
}

void xSemaphoreTake(SemaphoreHandle_t sem, TickType_t) {
    std::unique_lock lock(sem->mutex);
    sem->cv.wait(lock, [&] { return sem->given; });
}

void vSemaphoreDelete(SemaphoreHandle_t sem) {
    if (task.thread.joinable()) {
        task.thread.join();
    }
    delete sem;
}

int nvs_open(const char* ns, int mode, nvs_handle_t* out) {
    assert(std::string_view(ns) == "deskbot_servo");
    *out = mode;
    pending_idle.reset();
    return ESP_OK;
}

int nvs_get_i32(nvs_handle_t handle, const char* key, int32_t* out) {
    assert(handle == NVS_READONLY && std::string_view(key) == "idle_relax_ms");
    if (!persisted_idle) {
        return -1;
    }
    *out = *persisted_idle;
    return ESP_OK;
}

int nvs_set_i32(nvs_handle_t handle, const char* key, int32_t value) {
    assert(handle == NVS_READWRITE && std::string_view(key) == "idle_relax_ms");
    pending_idle = value;
    return ESP_OK;
}

int nvs_commit(nvs_handle_t handle) {
    assert(handle == NVS_READWRITE);
    if (fail_commit) {
        return -1;
    }
    persisted_idle = pending_idle;
    return ESP_OK;
}

void nvs_close(nvs_handle_t) {}

McpServer::McpServer() = default;
McpServer::~McpServer() = default;
void McpServer::AddTool(const std::string& name, const std::string&, const PropertyList& properties,
                        ToolCallback callback) {
    assert(voice.emplace(name, VoiceTool{properties, std::move(callback)}).second);
}

namespace {
void Advance(int ticks = 1, int64_t interval_us = 20000) {
    std::unique_lock lock(task.mutex);
    task.cv.wait(lock, [] { return task.wait_count > 0; });
    for (int i = 0; i < ticks; ++i) {
        const auto waits = task.wait_count;
        clock_us += interval_us;
        task.cv.notify_all();
        task.cv.wait(lock, [&] { return task.wait_count > waits; });
    }
}

void Finish(Controller& head) {
    for (int i = 0; i < 500; ++i) {
        const auto status = head.GetStatus();
        if (!status.moving && !status.queued_steps) {
            return;
        }
        Advance();
    }
    assert(false && "bounded action should not remain active");
}

float Pan(const Controller& head) { return head.GetStatus().x.commanded_degrees; }
float Tilt(const Controller& head) { return head.GetStatus().y.commanded_degrees; }

void Arming() {
    Controller invalid({GPIO_NUM_NC, GPIO_NUM_15});
    Controller duplicate({GPIO_NUM_15, GPIO_NUM_15});
    Controller head({GPIO_NUM_15, GPIO_NUM_16});  // This batch has swapped pins.
    assert(!invalid.Arm(Mapping::kConfirmed) && !duplicate.Arm(Mapping::kConfirmed));
    assert(!head.Arm(Mapping::kUnconfirmed));
    assert(head.SetAngle(100, 100) == Result::kDisarmed);
    assert(head.PlayAction("center") == Result::kDisarmed);
    assert(head.Stop(true) == Result::kDisarmed);
    assert(timer_configs == 0 && stops == 0 && resets == 0);
    assert(!head.GetStatus().x.has_commanded && !head.GetStatus().y.has_commanded);
    assert(head.Arm(Mapping::kConfirmed) && head.Arm(Mapping::kConfirmed));
    Advance(12);
    assert((configured_pins == std::array{15, 16}));
    assert(timer_configs == 1 && duty[0] == 0 && duty[1] == 0);
    assert(head.PlayAction("center") == Result::kAccepted);
    Advance();
    assert(duty[0] == 1229 && duty[1] == 0);
    Finish(head);
    assert(head.GetStatus().x.has_commanded && head.GetStatus().y.has_commanded);
    assert(head.Stop() == Result::kAccepted && duty[0] == 0 && duty[1] == 0);
}

void Fault() {
    {
        Controller partial(kPins);
        fail_channel = LEDC_CHANNEL_7;
        assert(!partial.Arm(Mapping::kConfirmed));
        assert(partial.GetStatus().driver_fault && resets == 1);
        assert(partial.SetAngle(100, 100) == Result::kDriverFault);
        fail_channel = -1;
    }
    {
        Controller no_task(kPins);
        fail_task = true;
        assert(!no_task.Arm(Mapping::kConfirmed) && !no_task.GetStatus().armed);
        assert(duty[0] == 0 && duty[1] == 0);
        fail_task = false;
    }
    {
        Controller head(kPins);
        assert(head.Arm(Mapping::kConfirmed));
        assert(head.SetAngle(105, 105) == Result::kAccepted);
        Advance();
        assert(duty[0] != 0 && duty[1] == 0);
        fail_write = fail_stop = true;
        Advance();
        assert(head.GetStatus().driver_fault && resets == 3);
        assert(duty[0] == 0 && duty[1] == 0);
        assert(head.PlayAction("center") == Result::kDriverFault);
    }
}

void Batch() {
    Controller head(kPins);
    assert(head.Arm(Mapping::kConfirmed));
    const std::array valid{
        Step{{Mode::kAbsolute, 108}, {Mode::kHold}, 0},
        Step{{Mode::kRelative, -12}, {Mode::kRelative, 6}, 0},
        Step{{Mode::kRelative, 1}, {Mode::kHold}, 0},  // dead zone
    };
    assert(head.Submit(valid) == Result::kAccepted);
    const std::array invalid{valid[0], Step{{Mode::kRelative, 60}, {}, 0}};
    assert(head.Submit(invalid) == Result::kInvalid);
    assert(head.GetStatus().queued_steps == valid.size());
    Advance(4);
    assert(head.GetStatus().moving && head.GetStatus().queued_steps == 2);
    const Step append{{Mode::kRelative, 7}, {Mode::kHold}, 0};
    assert(head.Submit(std::span(&append, 1), false) == Result::kAccepted);
    Finish(head);
    assert(Pan(head) == 103 && Tilt(head) == 96);
    std::array<Step, Controller::kQueueCapacity> full{};
    assert(head.Submit(full) == Result::kAccepted);
    assert(head.Submit(std::span(&append, 1), false) == Result::kQueueFull);
    assert(head.GetStatus().queued_steps == full.size());
    assert(head.SetAngle(139, 90) == Result::kAccepted);
    Advance(8);
    assert(head.GetStatus().moving && Pan(head) > 103);
    assert(head.SetAngle(83, 90) == Result::kAccepted);
    Finish(head);
    assert(Pan(head) == 83 && Tilt(head) == 90);
}

void Motion() {
    Controller head(kPins);
    assert(head.Arm(Mapping::kConfirmed));
    assert(head.SetAngle(Controller::kMinX - 1, 90) == Result::kInvalid);
    assert(head.SetAngle(90, Controller::kMaxY + 1) == Result::kInvalid);
    assert(head.SetAngle(90, 90, 5001) == Result::kInvalid);
    assert(head.SetAngle(140, 107) == Result::kAccepted);
    Advance();  // power up X first at the previous (nominal center) pulse
    assert(Pan(head) == 90 && Tilt(head) == 90);
    const uint32_t center_duty = duty[0];
    Advance();
    assert(Pan(head) > 90 && Pan(head) < 90.5f && Tilt(head) == 90 && duty[1] == 0);
    while (head.GetStatus().moving) {
        const float before = Pan(head);
        Advance();
        assert(Pan(head) >= before && Pan(head) - before <= 2.001f);
    }
    assert(Pan(head) == 140 && Tilt(head) == 90);
    Advance(2);  // disable X, wait 1 tick, then prime Y
    assert(duty[0] == 0 && duty[1] == center_duty);
    Advance();
    assert(Tilt(head) > 90);
    Finish(head);
    assert(Pan(head) == 140 && Tilt(head) == 107 && duty[1] < center_duty);
    const auto at_lower_tilt_duty = duty[1];

    // Switching back to X disables Y and waits 1 tick before energizing X.
    assert(head.SetAngle(103, 81, 1200) == Result::kAccepted);
    const auto previous_writes = writes;
    Advance();
    assert(writes == previous_writes);
    Advance();
    assert(writes != previous_writes);
    Advance(40);
    assert(head.GetStatus().moving);
    Finish(head);
    assert(Pan(head) == 103 && Tilt(head) == 81 && duty[1] > center_duty);
    assert(duty[1] > at_lower_tilt_duty);
    Advance(7);
    assert(!head.GetStatus().x.pwm_enabled && head.GetStatus().y.pwm_enabled);
    Advance();
    assert(duty[0] == 0 && duty[1] == 0);
    assert(head.GetStatus().x.has_commanded && Pan(head) == 103);
    assert(head.PlayAction("look_right") == Result::kAccepted);
    Advance();
    assert(Pan(head) == 103 && duty[0] != 0 && duty[1] == 0);
    // A delayed task wake must not dump accumulated movement steps into the same frame.
    Advance(1, 200000);
    assert(Pan(head) > 103 && Pan(head) < 103.5f);
    while (head.GetStatus().moving) {
        const auto before = Pan(head);
        Advance();
        assert(Pan(head) - before <= 2.001f);
    }
    // Reversing direction on the same axis waits 60 ms from its last step.
    assert(head.PlayAction("look_left") == Result::kAccepted);
    const auto rev_writes = writes;
    Advance(2);
    assert(writes == rev_writes);
    Advance();
    assert(writes != rev_writes);
    Finish(head);
}

void Inhibit() {
    Controller head(kPins);
    assert(head.Arm(Mapping::kConfirmed));
    assert(head.SetAngle(100, 99) == Result::kAccepted);
    Advance(3);
    assert(duty[0] != 0 && duty[1] == 0);
    assert(head.Stop() == Result::kAccepted);
    assert(duty[0] == 0 && duty[1] == 0);
    assert(head.GetStatus().queued_steps == 0 && !head.GetStatus().moving);
    const auto stopped = writes;
    Advance(20);
    assert(writes == stopped);
    assert(head.SetAngle(106, 101) == Result::kAccepted);
    Finish(head);
    assert(head.Stop(true) == Result::kAccepted && duty[0] == 0 && duty[1] == 0);
    Finish(head);
    assert(Pan(head) == 90 && Tilt(head) == 90);
    assert(head.SetAngle(120, 100) == Result::kAccepted);
    Advance(4);
    assert(duty[0] != 0 && duty[1] == 0);
    const Step queued{{Mode::kAbsolute, 110}, {Mode::kHold}, 0};
    assert(head.Submit(std::span(&queued, 1), false) == Result::kAccepted);
    head.InhibitPwmForThermal();
    assert(duty[0] == 0 && duty[1] == 0);
    assert(head.GetStatus().thermal_inhibited && !head.GetStatus().moving);
    assert(head.GetStatus().queued_steps == 0);
    const auto inhibited = writes;
    assert(head.Stop(true) == Result::kThermalInhibit);
    assert(head.SetAngle(100, 100) == Result::kThermalInhibit);
    assert(!head.Arm(Mapping::kConfirmed));
    Advance(400);
    assert(writes == inhibited);
    Controller not_yet_armed(kPins);
    not_yet_armed.InhibitPwmForThermal();
    assert(!not_yet_armed.Arm(Mapping::kConfirmed) && timer_configs == 1);
}

void InhibitRace() {
    Controller head(kPins);
    assert(head.Arm(Mapping::kConfirmed));
    assert(head.SetAngle(140, 99) == Result::kAccepted);
    Advance(3);
    block_next_write = true;
    std::thread tick([] { Advance(); });
    blocked_write.wait();
    std::latch cutoff_started(1);
    std::thread cutoff([&] {
        cutoff_started.count_down();
        head.InhibitPwmForThermal();
    });
    cutoff_started.wait();
    release_write.count_down();
    tick.join();
    cutoff.join();
    assert(duty[0] == 0 && duty[1] == 0);
    const auto stopped = writes;
    Advance(40);
    assert(stopped == writes && head.GetStatus().thermal_inhibited);
}

void Heat() {
    Controller head(kPins);
    assert(head.Arm(Mapping::kConfirmed));
    const std::array sweep{
        Step{{Mode::kAbsolute, Controller::kMaxX}, {}, 0},
        Step{{Mode::kAbsolute, Controller::kMinX}, {}, 0},
        Step{{Mode::kAbsolute, Controller::kMaxX}, {}, 0},
        Step{{Mode::kAbsolute, Controller::kMinX}, {}, 0},
        Step{{Mode::kAbsolute, Controller::kMaxX}, {}, 0},
        Step{{Mode::kAbsolute, Controller::kMinX}, {}, 0},
        Step{{Mode::kAbsolute, Controller::kMaxX}, {}, 0},
    };
    assert(head.Submit(sweep) == Result::kAccepted);
    for (int i = 0; i < 1200 && !head.GetStatus().cooling; ++i) {
        Advance();
    }
    const auto hot = head.GetStatus();
    assert(hot.cooling && hot.cooldown_count == 1 && hot.x.heat_budget >= 1000);
    assert(hot.y.heat_budget == 0 && !hot.moving && hot.queued_steps == 0);
    assert(duty[0] == 0 && duty[1] == 0);
    assert(head.Stop(true) == Result::kCooling);
    assert(head.PlayAction("center") == Result::kCooling);
    const auto stopped = writes;
    Advance(165);
    assert(head.GetStatus().cooling);
    Advance(5);
    assert(!head.GetStatus().cooling && head.GetStatus().x.heat_budget <= 500);
    assert(stopped == writes);
    assert(head.PlayAction("center") == Result::kAccepted);
}

void HeatDelayedWake() {
    Controller head(kPins);
    assert(head.Arm(Mapping::kConfirmed));
    assert(head.PlayAction("look_right") == Result::kAccepted);
    Advance();
    const auto prior_writes = writes;
    assert(duty[0] != 0);
    Advance(1, 20000000);  // Hardware PWM continues while the task does not run.
    assert(head.GetStatus().cooling && duty[0] == 0 && writes == prior_writes);
}

void IdleSetting() {
    persisted_idle = 0;  // A stale/invalid setting cannot disable release.
    {
        Controller head(kPins);
        assert(head.GetStatus().idle_relax_ms == 150);
        assert(!head.SetIdleRelaxMs(0) && !head.SetIdleRelaxMs(501));
        assert(head.SetIdleRelaxMs(80));
        fail_commit = true;
        assert(!head.SetIdleRelaxMs(110) && head.GetStatus().idle_relax_ms == 80);
    }
    Controller head(kPins);
    assert(head.GetStatus().idle_relax_ms == 80);
    assert(head.Arm(Mapping::kConfirmed) && head.PlayAction("look_right") == Result::kAccepted);
    Finish(head);
    Advance(3);
    assert(head.GetStatus().x.pwm_enabled);
    Advance();
    assert(!head.GetStatus().x.pwm_enabled);
}

void Voice() {
    {
        Controller head(kPins);
        head.RegisterVoiceTools(McpServer::GetInstance(), false);
        assert(voice.size() == 2 && voice.contains("self.head.stop") &&
               voice.contains("self.head.get_status"));
        auto& stop = voice.at("self.head.stop");
        assert(stop.properties.begin() == stop.properties.end());
        assert(stop.call(PropertyList({Property("recenter", kPropertyTypeBoolean, true)})));
        assert(!head.GetStatus().armed && duty[0] == 0 && duty[1] == 0);
    }
    voice.clear();
    {
        Controller head(kPins);
        head.RegisterVoiceTools(McpServer::GetInstance(), true);
        assert(voice.size() == 4 && voice.contains("self.head.set_angle") &&
               voice.contains("self.head.play_action") && voice.contains("self.head.stop") &&
               voice.contains("self.head.get_status"));
        assert(!voice.at("self.head.set_angle")
                    .properties["x"]
                    .Validate(Controller::kMinX - 1)
                    .empty());
        assert(!voice.at("self.head.set_angle")
                    .properties["y"]
                    .Validate(Controller::kMaxY + 1)
                    .empty());
        assert(voice.at("self.head.set_angle").properties["x"].Validate(Controller::kMinX).empty());
        assert(voice.at("self.head.set_angle").properties["y"].Validate(Controller::kMaxY).empty());
        auto& get_status = voice.at("self.head.get_status");
        auto snapshot = get_status.call(get_status.properties);
        assert(snapshot);
        CJsonUniquePtr status(std::get<cJSON*>(*snapshot));
        assert(cJSON_IsFalse(cJSON_GetObjectItem(status.get(), "armed")));
        assert(cJSON_IsNull(
            cJSON_GetObjectItem(cJSON_GetObjectItem(status.get(), "x"), "commanded_deg")));
        auto& play = voice.at("self.head.play_action");
        auto properties = play.properties;
        for (auto& property : properties) {
            if (property.name() == "action") {
                assert(property.set_value(std::string("look_up")));
            }
        }
        assert(!play.call(properties));  // Registration does not arm the motor.
        assert(head.Arm(Mapping::kConfirmed) && play.call(properties));
        Advance(3);
        auto& stop = voice.at("self.head.stop");
        assert(stop.call(stop.properties) && duty[1] == 0);
        head.InhibitPwmForThermal();
        assert(!play.call(properties));
    }
    auto& get_status = voice.at("self.head.get_status");
    assert(
        !get_status.call(get_status.properties));  // Retained callback cannot use dead board state.
}

void Presets() {
    constexpr std::string_view names[] = {
        "center",           "look_left",        "look_right",
        "look_up",          "look_down",        "look_upper_left",
        "look_upper_right", "look_lower_left",  "look_lower_right",
        "nod_head",         "nod_head_fast",    "nod_head_slow",
        "shake_head",       "shake_head_fast",  "shake_head_slow",
        "clockwise",        "counterclockwise", "dj",
        "go_play",
    };
    for (auto name : names) {
        Controller head(kPins);
        assert(head.Arm(Mapping::kConfirmed) && head.PlayAction(name) == Result::kAccepted);
        Finish(head);
        assert(!head.GetStatus().cooling && !head.GetStatus().driver_fault);
        assert(head.GetStatus().x.has_commanded || head.GetStatus().y.has_commanded);
        assert(head.PlayAction("other") == Result::kInvalid);
    }
}

void HeadProfile() {
    constexpr uint32_t kCenterDuty = 1229;  // 1500 us at 50 Hz and 14 bits.
    Controller head(deskbot_v2::kHeadPins);
    const bool armed = deskbot_v2::InitializeHead(head, McpServer::GetInstance());
    assert(voice.contains("self.head.stop") && voice.contains("self.head.get_status"));
    assert(armed == deskbot_v2::kEnableHeadMotion);
    assert(writes[0] == 0 && writes[1] == 0 && duty[0] == 0 && duty[1] == 0);
    if (!armed) {
        assert(voice.size() == 2 && timer_configs == 0 && stops == 0);
        return;
    }

    assert(voice.size() == 4 && voice.contains("self.head.set_angle"));
    assert(configured_pins[0] == GPIO_NUM_16 && configured_pins[1] == GPIO_NUM_15);
    Advance(10);
    assert(writes[0] == 0 && writes[1] == 0);
    auto& play = voice.at("self.head.play_action");
    auto properties = play.properties;
    for (auto& property : properties) {
        if (property.name() == "action") {
            assert(property.set_value(std::string("look_left")));
        }
    }
    assert(play.call(properties));
    Finish(head);
    assert(Pan(head) == 30 && !head.GetStatus().y.has_commanded);
    assert(writes[0] > 0 && duty[0] < kCenterDuty && writes[1] == 0);
    auto& stop = voice.at("self.head.stop");
    assert(stop.call(stop.properties) && duty[0] == 0 && duty[1] == 0);

    const auto x_writes = writes[0];
    for (auto& property : properties) {
        if (property.name() == "action") {
            assert(property.set_value(std::string("look_up")));
        }
    }
    assert(play.call(properties));
    Finish(head);
    assert(Tilt(head) == 78 && writes[0] == x_writes && writes[1] > 0 && duty[1] > kCenterDuty);
    const auto y_writes = writes[1];
    head.InhibitPwmForThermal();
    assert(!play.call(properties) && duty[0] == 0 && duty[1] == 0);
    Advance(10);
    assert(writes[0] == x_writes && writes[1] == y_writes);
}
}  // namespace

int main(int argc, char** argv) {
    assert(argc == 2);
    const std::map<std::string_view, void (*)()> cases = {
        {"arming", Arming},
        {"fault", Fault},
        {"batch", Batch},
        {"motion", Motion},
        {"inhibit", Inhibit},
        {"heat", Heat},
        {"nvs", IdleSetting},
        {"voice", Voice},
        {"presets", Presets},
        {"inhibit_race", InhibitRace},
        {"heat_delayed_wake", HeatDelayedWake},
        {"head_profile", HeadProfile},
    };
    cases.at(argv[1])();
}
