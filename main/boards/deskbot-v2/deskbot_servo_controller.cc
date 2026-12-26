#include "deskbot_servo_controller.h"

#include <driver/ledc.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <nvs.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>

#include "mcp_server.h"

namespace {
using Controller = DeskbotServoController;
using Result = Controller::Result;
using Step = Controller::Step;
using AxisMode = Controller::AxisMode;
using Position = std::array<int, 2>;

constexpr char kTag[] = "DeskbotServo";
constexpr char kNvsNamespace[] = "deskbot_servo";
constexpr char kIdleKey[] = "idle_relax_ms";
constexpr int kScale = 1000;  // Millidegrees. Integral profiles are repeatable at queue preflight.
constexpr int kTickMs = 20;
constexpr int64_t kTickUs = kTickMs * 1000;
constexpr int64_t kReverseUs = 3 * kTickUs;
constexpr int kRampFrames = 5;
constexpr int kHeatTrip = 1000;
constexpr int kHeatResume = 500;
constexpr auto kSpeedMode = LEDC_LOW_SPEED_MODE;
constexpr auto kTimer = LEDC_TIMER_3;
constexpr ledc_channel_t kChannels[] = {LEDC_CHANNEL_6, LEDC_CHANNEL_7};

struct Calibration {
    int min_deg;
    int max_deg;
    int min_us;
    int max_us;
    bool inverted;
};

// Official v0.9: X 1000..2000 us, Y 500..2500 us with 180 - Y. These are the
// 0..180 degree calibration endpoints, not the allowed movement limits.
// Keep 3 degrees inside the upstream envelope of X 20..160 and Y 78..110.
constexpr Calibration kCalibration[] = {
    {Controller::kMinX, Controller::kMaxX, 1000, 2000, false},
    {Controller::kMinY, Controller::kMaxY, 500, 2500, true},
};

uint32_t PulseDuty(size_t axis, int position) {
    const auto& cal = kCalibration[axis];
    position = std::clamp(position, cal.min_deg * kScale, cal.max_deg * kScale);
    if (cal.inverted) {
        position = 180 * kScale - position;
    }
    const int us =
        cal.min_us + (position * (cal.max_us - cal.min_us) + 90 * kScale) / (180 * kScale);
    // At 50 Hz one cycle is 20,000 microseconds, divided into 2^14 ticks.
    return (us * (1 << 14) + 10000) / 20000;
}

int ReadIdleRelaxMs() {
    int32_t milliseconds = 0;
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_i32(handle, kIdleKey, &milliseconds) != ESP_OK) {
            milliseconds = 0;
        }
        nvs_close(handle);
    }
    return milliseconds >= Controller::kMinIdleRelaxMs &&
                   milliseconds <= Controller::kMaxIdleRelaxMs
               ? milliseconds
               : Controller::kDefaultIdleRelaxMs;
}

constexpr Step Absolute(int x, int y, int duration_ms = 0) {
    return {{AxisMode::kAbsolute, x}, {AxisMode::kAbsolute, y}, duration_ms};
}

constexpr Step Pan(int x) { return {{AxisMode::kAbsolute, x}, {}, 0}; }
constexpr Step Tilt(int y) { return {{}, {AxisMode::kAbsolute, y}, 0}; }
constexpr Step Center() { return Absolute(90, 90); }

// Independent, small-amplitude gestures based on the action names, not an upstream timeline.
struct Preset {
    std::string_view name;
    std::array<Step, 6> steps;
    size_t count;
    int duration_ms;
};

constexpr auto kNod = std::array{Tilt(102), Tilt(82), Tilt(102), Tilt(92), Step{}, Step{}};
constexpr auto kShake = std::array{Pan(140), Pan(40), Pan(140), Pan(90), Step{}, Step{}};
constexpr Preset kPresets[] = {
    {"center", {Center()}, 1, 0},
    {"look_left", {Pan(30)}, 1, 0},
    {"look_right", {Pan(150)}, 1, 0},
    {"look_up", {Tilt(78)}, 1, 0},
    {"look_down", {Tilt(109)}, 1, 0},
    {"look_upper_left", {Absolute(34, 79)}, 1, 0},
    {"look_upper_right", {Absolute(146, 79)}, 1, 0},
    {"look_lower_left", {Absolute(34, 108)}, 1, 0},
    {"look_lower_right", {Absolute(146, 108)}, 1, 0},
    {"nod_head", kNod, 4, 2400},
    {"nod_head_fast", kNod, 4, 1800},
    {"nod_head_slow", kNod, 4, 3200},
    {"shake_head", kShake, 4, 2600},
    {"shake_head_fast", kShake, 4, 1800},
    {"shake_head_slow", kShake, 4, 3400},
    {"clockwise",
     {Absolute(90, 80), Absolute(130, 92), Absolute(90, 108), Absolute(50, 92), Absolute(90, 80),
      Center()},
     6,
     2400},
    {"counterclockwise",
     {Absolute(90, 80), Absolute(50, 92), Absolute(90, 108), Absolute(130, 92), Absolute(90, 80),
      Center()},
     6,
     2400},
    {"dj",
     {Absolute(50, 107), Absolute(130, 80), Absolute(130, 106), Absolute(52, 82), Center()},
     5,
     2200},
    {"go_play", {Absolute(128, 82), Absolute(52, 106), Absolute(120, 81), Center()}, 4, 1800},
};

bool ValidDuration(int ms) { return ms >= 0 && ms <= Controller::kMaxDurationMs; }

// Preflight and execution share this resolver, including the 2-degree dead zone. Reject
// out-of-range rather than silently clipping commands. HOLD ignores its degrees field.
bool Resolve(const Step& step, Position& position) {
    if (!ValidDuration(step.duration_ms)) {
        return false;
    }
    const Controller::AxisTarget targets[] = {step.x, step.y};
    for (size_t i = 0; i < position.size(); ++i) {
        const auto [mode, degrees] = targets[i];
        if (mode == AxisMode::kHold) {
            continue;
        }
        if (degrees < -180 || degrees > 180) {
            return false;
        }
        int next = degrees * kScale;
        if (mode == AxisMode::kRelative) {
            next += position[i];
        } else if (mode != AxisMode::kAbsolute) {
            return false;
        }
        const auto& cal = kCalibration[i];
        if (next < cal.min_deg * kScale || next > cal.max_deg * kScale) {
            return false;
        }
        if (std::abs(next - position[i]) >= 2 * kScale) {
            position[i] = next;
        }
    }
    return true;
}

ToolResult MotionReply(Result result) {
    switch (result) {
        case Result::kAccepted:
            return ReturnValue(true);
        case Result::kInvalid:
            return std::unexpected("Unknown action or out-of-range head command");
        case Result::kQueueFull:
            return std::unexpected("Head queue is full");
        case Result::kDisarmed:
            return std::unexpected("Head motor hardware is not armed");
        case Result::kCooling:
            return std::unexpected("Head motors are cooling; request motion again later");
        case Result::kThermalInhibit:
            return std::unexpected("Head PWM is inhibited by thermal shutdown");
        case Result::kDriverFault:
            return std::unexpected("Head PWM driver fault");
    }
    return std::unexpected("Head command failed");
}
}  // namespace

struct DeskbotServoController::State {
    struct Axis {
        int position = 90 * kScale;
        bool has_commanded = false;
        bool pwm_enabled = false;
        bool configured = false;
        int heat = 0;
        int direction = 0;
        int64_t last_move_us = 0;
        int64_t last_use_us = 0;
        int64_t enabled_us = 0;
        int64_t heat_time_us = 0;
    };

    // The pair shares one timebase. Discrete weights ascend 1..5, cruise, and descend
    // 5..1; slowing the larger axis also slows its companion and keeps arrival in sync.
    struct Move {
        Position origin;
        Position target;
        std::array<bool, 2> drive;
        int64_t reverse_until_us;
        int frames;
        int frame = 0;
        int weight = 0;
    };

    const std::array<gpio_num_t, 2> pins;
    mutable std::mutex mutex;
    std::mutex settings_mutex;
    TaskHandle_t task = nullptr;
    SemaphoreHandle_t exited = nullptr;
    std::array<Axis, 2> axes;
    std::array<Step, kQueueCapacity> queue;
    size_t queued = 0;
    std::optional<Move> active;
    bool armed = false;
    bool thermal_inhibited = false;
    bool driver_fault = false;
    bool shutting_down = false;
    bool cooling = false;
    uint32_t cooldown_count = 0;
    int idle_relax_ms = ReadIdleRelaxMs();
    bool tilt_locked = false;

    explicit State(AxisPins mapping) : pins{mapping.x, mapping.y} {}

    bool Arm(HardwareMapping confirmation) {
        if (confirmation != HardwareMapping::kConfirmed) {
            return false;
        }
        std::lock_guard lock(mutex);
        if (thermal_inhibited || driver_fault || shutting_down) {
            return false;
        }
        if (armed) {
            return true;
        }
        if (!GPIO_IS_VALID_OUTPUT_GPIO(pins[0]) || !GPIO_IS_VALID_OUTPUT_GPIO(pins[1]) ||
            pins[0] == pins[1]) {
            return false;
        }
        exited = xSemaphoreCreateBinary();
        if (exited == nullptr) {
            return false;
        }
        ledc_timer_config_t timer{};
        timer.speed_mode = kSpeedMode;
        timer.duty_resolution = LEDC_TIMER_14_BIT;
        timer.timer_num = kTimer;
        timer.freq_hz = 50;
        timer.clk_cfg = LEDC_AUTO_CLK;
        if (ledc_timer_config(&timer) != ESP_OK) {
            return ArmFailure();
        }
        for (size_t i = 0; i < axes.size(); ++i) {
            ledc_channel_config_t channel{};
            channel.gpio_num = pins[i];
            channel.speed_mode = kSpeedMode;
            channel.channel = kChannels[i];
            channel.intr_type = LEDC_INTR_DISABLE;
            channel.timer_sel = kTimer;
            if (ledc_channel_config(&channel) != ESP_OK) {
                DisconnectPin(i);
                return ArmFailure();
            }
            axes[i].configured = true;
            if (!Disable(i)) {
                return ArmFailure();
            }
        }
        if (xTaskCreate(TaskEntry, "deskbot_motor", 3072, this, tskIDLE_PRIORITY + 1, &task) !=
            pdPASS) {
            return ArmFailure();
        }
        armed = true;
        return true;
    }

    bool ArmFailure() {
        Fault();
        vSemaphoreDelete(exited);
        exited = nullptr;
        task = nullptr;
        return false;
    }

    void Shutdown() {
        {
            std::lock_guard lock(mutex);
            shutting_down = true;
            armed = false;
            Cancel();
            if (task != nullptr) {
                xTaskNotifyGive(task);
            }
        }
        if (task != nullptr) {
            xSemaphoreTake(exited, portMAX_DELAY);
            vSemaphoreDelete(exited);
        }
    }

    static void TaskEntry(void* context) {
        auto* self = static_cast<State*>(context);
        // Shutdown sends the only notification. Do not catch up delayed frames in a burst.
        auto next_us = esp_timer_get_time() + kTickUs;
        for (;;) {
            const auto remaining_us = std::max<int64_t>(0, next_us - esp_timer_get_time());
            const auto ticks = (remaining_us * configTICK_RATE_HZ + 999999) / 1000000;
            ulTaskNotifyTake(pdTRUE, std::max<TickType_t>(1, ticks));
            std::lock_guard lock(self->mutex);
            if (self->shutting_down) {
                break;
            }
            const auto now = esp_timer_get_time();
            if (now >= next_us) {
                self->Tick(now);
                next_us = now + kTickUs;
            }
        }
        xSemaphoreGive(self->exited);
        vTaskDelete(nullptr);
    }

    // All operations below that touch PWM or motion state run under mutex. Stop and
    // thermal shutdown use this same short critical path instead of joining the queue.
    void DisconnectPin(size_t i) {
        if (gpio_reset_pin(pins[i]) != ESP_OK ||
            gpio_set_pull_mode(pins[i], GPIO_PULLDOWN_ONLY) != ESP_OK) {
            ESP_LOGE(kTag, "Failed to isolate head signal GPIO %d", static_cast<int>(pins[i]));
        }
    }

    bool Disable(size_t i) {
        auto& axis = axes[i];
        if (axis.pwm_enabled) {
            AccountHeat(axis, esp_timer_get_time(), true);
            axis.pwm_enabled = false;
        }
        if (!axis.configured || ledc_stop(kSpeedMode, kChannels[i], 0) == ESP_OK) {
            return true;
        }
        // If LEDC cannot be stopped through its API, disconnect that pin from the matrix.
        DisconnectPin(i);
        axis.configured = false;
        return false;
    }

    bool Cancel() {
        active.reset();
        queued = 0;
        const bool x_off = Disable(0);
        const bool y_off = Disable(1);
        if (!cooling && HeatExceeded()) {
            cooling = true;
            ++cooldown_count;
        }
        if (!x_off || !y_off) {
            driver_fault = true;
            ESP_LOGE(kTag, "Failed to stop a head PWM channel");
        }
        return x_off && y_off;
    }

    void Fault() {
        driver_fault = true;
        Cancel();
        ESP_LOGE(kTag, "Head PWM driver fault; motion disabled");
    }

    Result CanMove() const {
        if (thermal_inhibited) {
            return Result::kThermalInhibit;
        }
        if (driver_fault) {
            return Result::kDriverFault;
        }
        if (!armed || shutting_down) {
            return Result::kDisarmed;
        }
        return cooling ? Result::kCooling : Result::kAccepted;
    }

    Position Current() const { return {axes[0].position, axes[1].position}; }

    Result SubmitLocked(std::span<const Step> steps, bool replace) {
        if (auto result = CanMove(); result != Result::kAccepted) {
            return result;
        }
        const size_t retained = replace ? 0 : queued;
        if (steps.empty()) {
            return Result::kInvalid;
        }
        if (steps.size() > kQueueCapacity - retained) {
            return Result::kQueueFull;
        }
        auto future = !replace && active ? active->target : Current();
        for (size_t i = 0; i < retained; ++i) {
            if (!Resolve(queue[i], future)) {
                return Result::kInvalid;
            }
        }
        for (const auto& step : steps) {
            if (!Resolve(step, future)) {
                return Result::kInvalid;
            }
        }
        if (replace) {
            active.reset();
        }
        std::copy(steps.begin(), steps.end(), queue.begin() + retained);
        queued = retained + steps.size();
        return Result::kAccepted;
    }

    Result Submit(std::span<const Step> steps, bool replace) {
        std::lock_guard lock(mutex);
        return SubmitLocked(steps, replace);
    }

    Result SetAngle(int x, int y, int duration_ms) {
        const auto step = Absolute(x, y, duration_ms);
        return Submit(std::span(&step, 1), true);
    }

    Result PlayAction(std::string_view action, int duration_ms) {
        if (!ValidDuration(duration_ms)) {
            return Result::kInvalid;
        }
        for (const auto& preset : kPresets) {
            if (preset.name == action) {
                auto steps = preset.steps;
                const int total = duration_ms == 0 ? preset.duration_ms : duration_ms;
                for (size_t i = 0; i < preset.count; ++i) {
                    steps[i].duration_ms = total / preset.count + (i < total % preset.count);
                }
                return Submit(std::span(steps.data(), preset.count), true);
            }
        }
        return Result::kInvalid;
    }

    Result Stop(bool recenter) {
        std::lock_guard lock(mutex);
        if (!Cancel()) {
            return Result::kDriverFault;
        }
        const auto center = Center();
        return recenter ? SubmitLocked(std::span(&center, 1), true) : Result::kAccepted;
    }

    void InhibitPwmForThermal() {
        std::lock_guard lock(mutex);
        thermal_inhibited = true;
        Cancel();
    }

    void SetTiltLocked(bool locked) {
        std::lock_guard lock(mutex);
        tilt_locked = locked;
        if (locked) {
            if (active && active->drive[1] && !active->drive[0]) {
                active.reset();
            }
            if (axes[1].pwm_enabled) {
                Disable(1);
            }
        }
    }

    bool IsTiltLocked() const {
        std::lock_guard lock(mutex);
        return tilt_locked;
    }

    void StartNext(int64_t now) {
        while (queued != 0) {
            const auto step = queue.front();
            std::move(queue.begin() + 1, queue.begin() + queued, queue.begin());
            --queued;
            const auto origin = Current();
            auto target = origin;
            if (!Resolve(step, target)) {
                Cancel();
                return;
            }
            const int raw_dx = std::abs(target[0] - origin[0]);
            const int raw_dy = std::abs(target[1] - origin[1]);
            std::array drive{
                raw_dx >= kScale || (!axes[0].has_commanded && step.x.mode != AxisMode::kHold),
                raw_dy >= kScale || (!axes[1].has_commanded && step.y.mode != AxisMode::kHold),
            };
            if (tilt_locked) {
                drive[1] = false;
                target[1] = origin[1];
            }
            if (!drive[0] && !drive[1]) {
                continue;
            }
            // Never energize both servos at the same instant: split dual-axis steps into
            // X then Y so startup inrush stays within a 500 mA USB host port budget.
            int step_duration_ms = step.duration_ms;
            if (drive[0] && drive[1]) {
                const int y_dur = step_duration_ms > 0 ? step_duration_ms / 2 : 0;
                step_duration_ms = step_duration_ms > 0 ? (step_duration_ms - y_dur) : 0;
                if (queued < kQueueCapacity) {
                    std::move_backward(queue.begin(), queue.begin() + queued,
                                       queue.begin() + queued + 1);
                    queue[0] = Step{{}, step.y, y_dur};
                    ++queued;
                }
                target[1] = origin[1];
                drive[1] = false;
            }
            const size_t active_axis = drive[0] ? 0 : 1;
            const size_t other_axis = 1 - active_axis;
            int64_t reverse_until = now;
            if (axes[other_axis].pwm_enabled) {
                if (!Disable(other_axis)) {
                    Fault();
                    return;
                }
                reverse_until = std::max(reverse_until, now + kTickUs);
            }
            const int distance = std::abs(target[active_axis] - origin[active_axis]);
            // X spans 1000..2000 us (5.56 us/deg); Y spans 500..2500 us (11.11 us/deg) and carries
            // head weight against gravity, so cap Y to 1 deg/tick to match physical speed.
            const int speed = (active_axis == 1 ? 1 : 2) * kScale;
            const int frames = distance == 0
                                   ? 0
                                   : std::max({2 * kRampFrames - 1,
                                               (distance + speed - 1) / speed + kRampFrames - 1,
                                               (step_duration_ms + kTickMs - 1) / kTickMs});
            const int direction = (target[active_axis] > origin[active_axis]) -
                                  (target[active_axis] < origin[active_axis]);
            if (direction != 0 && direction == -axes[active_axis].direction) {
                const int64_t settle_us = active_axis == 1 ? (2 * kReverseUs) : kReverseUs;
                reverse_until = std::max(reverse_until, axes[active_axis].last_move_us + settle_us);
            }
            active = Move{origin, target, drive, reverse_until, frames};
            return;
        }
    }

    bool Write(size_t i, int position) {
        // These channels have a single owner and use no IDF hardware fade. The combined
        // ledc_set_duty_and_update API requires installing the global fade service.
        if (ledc_set_duty(kSpeedMode, kChannels[i], PulseDuty(i, position)) != ESP_OK ||
            ledc_update_duty(kSpeedMode, kChannels[i]) != ESP_OK) {
            Fault();
            return false;
        }
        axes[i].position = position;
        axes[i].has_commanded = true;
        axes[i].pwm_enabled = true;
        return true;
    }

    static void AccountHeat(Axis& axis, int64_t now, bool ending_drive = false) {
        // A powered servo can heat even when stationary or when a task wake is late.
        // Cooling counts only PWM-off time. This is an estimate, not a sensor.
        const auto elapsed_us = now - axis.heat_time_us;
        const auto periods = elapsed_us / kTickUs;
        axis.heat_time_us += periods * kTickUs;
        const auto units = static_cast<int>(std::min<int64_t>(periods, kHeatTrip));
        if (axis.pwm_enabled) {
            const int remainder = ending_drive && elapsed_us % kTickUs != 0;
            axis.heat = std::min(kHeatTrip, axis.heat + units + remainder);
        } else {
            axis.heat = std::max(0, axis.heat - 3 * units);
        }
        if (ending_drive) {
            axis.heat_time_us = now;
        }
    }

    void CoolOrCharge(int64_t now) {
        for (auto& axis : axes) {
            AccountHeat(axis, now);
        }
        if (cooling && axes[0].heat <= kHeatResume && axes[1].heat <= kHeatResume) {
            cooling = false;
        }
    }

    bool HeatExceeded() const { return axes[0].heat >= kHeatTrip || axes[1].heat >= kHeatTrip; }

    bool CheckHeat() {
        if (!HeatExceeded()) {
            return false;
        }
        Cancel();
        return true;
    }

    void Tick(int64_t now) {
        CoolOrCharge(now);
        if (CanMove() != Result::kAccepted || CheckHeat()) {
            return;
        }
        if (!active) {
            StartNext(now);
        }
        if (active && now >= active->reverse_until_us) {
            Advance(now);
        }
        for (size_t i = 0; i < axes.size(); ++i) {
            if (axes[i].pwm_enabled && now - axes[i].last_use_us >= idle_relax_ms * 1000 &&
                !Disable(i)) {
                Fault();
                return;
            }
        }
        if (!cooling) {
            CheckHeat();
        }
    }

    void Advance(int64_t now) {
        auto& move = *active;
        bool primed = true;
        for (size_t i = 0; i < axes.size(); ++i) {
            auto& axis = axes[i];
            if (!move.drive[i]) {
                continue;
            }
            axis.last_use_us = now;
            if (!axis.pwm_enabled) {
                if (!Write(i, axis.position)) {
                    return;
                }
                axis.enabled_us = now;
                axis.heat_time_us = now;
            }
            primed &= now - axis.enabled_us >= kTickUs;
        }
        if (!primed) {
            return;
        }
        if (move.frames == 0) {
            active.reset();
            return;
        }
        ++move.frame;
        move.weight += std::min({move.frame, move.frames - move.frame + 1, kRampFrames});
        const int total_weight = kRampFrames * (move.frames - kRampFrames + 1);
        Position next = Current();
        for (size_t i = 0; i < axes.size(); ++i) {
            next[i] =
                move.origin[i] + (move.target[i] - move.origin[i]) * move.weight / total_weight;
            const int delta = next[i] - axes[i].position;
            axes[i].heat += (2 * std::abs(delta) + kScale - 1) / kScale;
        }
        if (CheckHeat()) {
            return;
        }
        for (size_t i = 0; i < axes.size(); ++i) {
            const int delta = next[i] - axes[i].position;
            if (delta != 0) {
                if (!Write(i, next[i])) {
                    return;
                }
                axes[i].direction = delta > 0 ? 1 : -1;
                axes[i].last_move_us = now;
            }
        }
        if (move.frame == move.frames) {
            active.reset();
        }
    }

    bool SetIdleRelaxMs(int milliseconds) {
        if (milliseconds < kMinIdleRelaxMs || milliseconds > kMaxIdleRelaxMs) {
            return false;
        }
        // Flash work never holds the motion/PWM lock. Serialize independent local setters.
        std::lock_guard settings_lock(settings_mutex);
        nvs_handle_t handle;
        if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
            return false;
        }
        const bool saved =
            nvs_set_i32(handle, kIdleKey, milliseconds) == ESP_OK && nvs_commit(handle) == ESP_OK;
        nvs_close(handle);
        if (saved) {
            std::lock_guard lock(mutex);
            idle_relax_ms = milliseconds;
        }
        return saved;
    }

    Status GetStatus() const {
        std::lock_guard lock(mutex);
        const auto snapshot = [](const Axis& axis) {
            return AxisStatus{static_cast<float>(axis.position) / kScale, axis.has_commanded,
                              axis.pwm_enabled, axis.heat};
        };
        return {snapshot(axes[0]), snapshot(axes[1]),  armed,  thermal_inhibited, driver_fault,
                cooling,           active.has_value(), queued, cooldown_count,    idle_relax_ms,
                tilt_locked};
    }
};

DeskbotServoController::DeskbotServoController(AxisPins pins)
    : state_(std::make_shared<State>(pins)) {}

DeskbotServoController::~DeskbotServoController() { state_->Shutdown(); }

bool DeskbotServoController::Arm(HardwareMapping confirmation) { return state_->Arm(confirmation); }

DeskbotServoController::Result DeskbotServoController::Submit(std::span<const Step> steps,
                                                              bool replace) {
    return state_->Submit(steps, replace);
}

DeskbotServoController::Result DeskbotServoController::SetAngle(int x, int y, int duration_ms) {
    return state_->SetAngle(x, y, duration_ms);
}

DeskbotServoController::Result DeskbotServoController::PlayAction(std::string_view action,
                                                                  int duration_ms) {
    return state_->PlayAction(action, duration_ms);
}

DeskbotServoController::Result DeskbotServoController::Stop(bool recenter) {
    return state_->Stop(recenter);
}

void DeskbotServoController::InhibitPwmForThermal() { state_->InhibitPwmForThermal(); }

DeskbotServoController::Status DeskbotServoController::GetStatus() const {
    return state_->GetStatus();
}

bool DeskbotServoController::SetIdleRelaxMs(int milliseconds) {
    return state_->SetIdleRelaxMs(milliseconds);
}

void DeskbotServoController::SetTiltLocked(bool locked) { state_->SetTiltLocked(locked); }

bool DeskbotServoController::IsTiltLocked() const { return state_->IsTiltLocked(); }

void DeskbotServoController::RegisterVoiceTools(McpServer& server, bool advertise_motion) {
    const std::weak_ptr<State> weak_state = state_;
    if (advertise_motion) {
        const Property duration("duration_ms", kPropertyTypeInteger, 0, 0, kMaxDurationMs);
        std::string actions;
        for (const auto& preset : kPresets) {
            if (!actions.empty()) {
                actions += ", ";
            }
            actions += preset.name;
        }
        server.AddTool(
            "self.head.play_action",
            "Queue a bounded head gesture, replacing previous motion. Success means accepted, not "
            "finished. Optional duration_ms requests a slower gesture. Action names: " +
                actions,
            PropertyList({Property("action", kPropertyTypeString).SetMaxLength(32), duration}),
            [weak_state](const PropertyList& args) -> ToolResult {
                auto state = weak_state.lock();
                return MotionReply(state ? state->PlayAction(args["action"].value<std::string>(),
                                                             args["duration_ms"].value<int>())
                                         : Result::kDisarmed);
            });
        server.AddTool(
            "self.head.set_angle",
            "Queue logical pan (x) and tilt (y) in degrees; center is (90, 90). Replaces previous "
            "motion. Lower x is left, lower y is up. Success means accepted, not finished.",
            PropertyList({Property("x", kPropertyTypeInteger, kMinX, kMaxX),
                          Property("y", kPropertyTypeInteger, kMinY, kMaxY), duration}),
            [weak_state](const PropertyList& args) -> ToolResult {
                auto state = weak_state.lock();
                return MotionReply(state ? state->SetAngle(args["x"].value<int>(),
                                                           args["y"].value<int>(),
                                                           args["duration_ms"].value<int>())
                                         : Result::kDisarmed);
            });
    }
    server.AddTool(
        "self.head.stop",
        advertise_motion
            ? "Cancel head motion and release PWM now. Recenter requests a new bounded movement."
            : "Keep the head stopped. Motion is unavailable because the head is not armed.",
        advertise_motion ? PropertyList({Property("recenter", kPropertyTypeBoolean, false)})
                         : PropertyList(),
        [weak_state, advertise_motion](const PropertyList& args) -> ToolResult {
            auto state = weak_state.lock();
            return MotionReply(state
                                   ? state->Stop(advertise_motion && args["recenter"].value<bool>())
                                   : Result::kDisarmed);
        });
    server.AddTool(
        "self.head.get_status",
        "Read head safety and motion status. Head angles are last PWM commands, not sensed "
        "positions. Heat budget is a software estimate.",
        PropertyList(), [weak_state](const PropertyList&) -> ToolResult {
            auto state = weak_state.lock();
            if (!state) {
                return MotionReply(Result::kDisarmed);
            }
            const auto status = state->GetStatus();
            CJsonUniquePtr json(cJSON_CreateObject());
            if (!json) {
                return std::unexpected("Cannot allocate head status");
            }
            const auto add_axis = [&](const char* name, const AxisStatus& axis) {
                auto* item = cJSON_AddObjectToObject(json.get(), name);
                return item &&
                       (axis.has_commanded
                            ? cJSON_AddNumberToObject(item, "commanded_deg", axis.commanded_degrees)
                            : cJSON_AddNullToObject(item, "commanded_deg")) &&
                       cJSON_AddBoolToObject(item, "pwm_enabled", axis.pwm_enabled) &&
                       cJSON_AddNumberToObject(item, "heat_budget", axis.heat_budget);
            };
            if (!add_axis("x", status.x) || !add_axis("y", status.y) ||
                !cJSON_AddBoolToObject(json.get(), "armed", status.armed) ||
                !cJSON_AddBoolToObject(json.get(), "thermal_inhibited", status.thermal_inhibited) ||
                !cJSON_AddBoolToObject(json.get(), "driver_fault", status.driver_fault) ||
                !cJSON_AddBoolToObject(json.get(), "cooling", status.cooling) ||
                !cJSON_AddBoolToObject(json.get(), "moving", status.moving) ||
                !cJSON_AddNumberToObject(json.get(), "queued_steps", status.queued_steps) ||
                !cJSON_AddNumberToObject(json.get(), "cooldown_count", status.cooldown_count) ||
                !cJSON_AddNumberToObject(json.get(), "idle_relax_ms", status.idle_relax_ms)) {
                return std::unexpected("Cannot allocate head status");
            }
            return ReturnValue(json.release());
        });
}
