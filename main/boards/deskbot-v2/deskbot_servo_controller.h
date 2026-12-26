#ifndef DESKBOT_SERVO_CONTROLLER_H
#define DESKBOT_SERVO_CONTROLLER_H

#include <driver/gpio.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

class McpServer;

class DeskbotServoController {
public:
    struct AxisPins {
        gpio_num_t x;
        gpio_num_t y;
    };
    enum class HardwareMapping { kUnconfirmed, kConfirmed };
    enum class AxisMode { kHold, kAbsolute, kRelative };
    struct AxisTarget {
        AxisMode mode = AxisMode::kHold;
        int degrees = 0;
    };
    struct Step {
        AxisTarget x;
        AxisTarget y;
        // Requested minimum time for movement; zero selects the normal safety-limited pace.
        int duration_ms = 0;
    };
    enum class Result {
        kAccepted,
        kInvalid,
        kQueueFull,
        kDisarmed,
        kCooling,
        kThermalInhibit,
        kDriverFault,
    };

    struct AxisStatus {
        // Open loop: the last successfully issued PWM command, not the physical position.
        float commanded_degrees;
        bool has_commanded;
        bool pwm_enabled;
        int heat_budget;
    };
    struct Status {
        AxisStatus x;
        AxisStatus y;
        bool armed;
        bool thermal_inhibited;
        bool driver_fault;
        bool cooling;
        bool moving;
        size_t queued_steps;
        uint32_t cooldown_count;
        int idle_relax_ms;
        bool tilt_locked;
    };

    static constexpr int kMinX = 15;
    static constexpr int kMaxX = 165;
    static constexpr int kMinY = 78;
    static constexpr int kMaxY = 110;
    static constexpr int kMaxDurationMs = 5000;
    static constexpr size_t kQueueCapacity = 24;
    static constexpr int kDefaultIdleRelaxMs = 150;
    static constexpr int kMinIdleRelaxMs = 50;
    static constexpr int kMaxIdleRelaxMs = 500;

    // Board setup after NVS initialization. Construction never touches the pins.
    explicit DeskbotServoController(AxisPins pins);
    ~DeskbotServoController();
    DeskbotServoController(const DeskbotServoController&) = delete;
    DeskbotServoController& operator=(const DeskbotServoController&) = delete;

    // Board calls only for an explicitly selected source-defined hardware profile or a
    // batch checked for wiring, direction, clearance and calibration. Reserves low-speed
    // LEDC timer 3 and channels 6/7; leaves
    // both signals idle. No pre-centering. An optional first move starts from a nominal
    // 90-degree command, not a measured pose; check clearance before requesting motion.
    bool Arm(HardwareMapping confirmation);

    // Atomic admission, no wait for motion. Replace cancels active and queued steps only
    // on acceptance. Relative targets are resolved in execution order; HOLD keeps that axis.
    Result Submit(std::span<const Step> steps, bool replace = true);
    Result SetAngle(int x, int y, int duration_ms = 0);
    Result PlayAction(std::string_view action, int duration_ms = 0);
    // Task-context only. Cancel and drop PWM before returning. Recenter, if requested,
    // is a new bounded action and is refused during thermal inhibit/cooldown/fault.
    Result Stop(bool recenter = false);
    // Task-context thermal shutdown hook. Drops PWM synchronously and latches until reboot.
    void InhibitPwmForThermal();
    Status GetStatus() const;

    // Local maintenance only. Never register this as a cloud tool, even user-only.
    // Idle release cannot be disabled. Persists on success; returns false on NVS failure.
    bool SetIdleRelaxMs(int milliseconds);
    void SetTiltLocked(bool locked);
    bool IsTiltLocked() const;
    // Register once for the board-owned instance. An unarmed build exposes stop/status only.
    void RegisterVoiceTools(McpServer& server, bool advertise_motion);

private:
    struct State;
    std::shared_ptr<State> state_;
};

#endif  // DESKBOT_SERVO_CONTROLLER_H
