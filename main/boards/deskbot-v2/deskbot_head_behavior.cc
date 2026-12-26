#include "deskbot_head_behavior.h"

#include <driver/usb_serial_jtag.h>
#include <esp_log.h>
#include <esp_random.h>

#include <array>
#include <cmath>
#include <cstdlib>
#include <span>

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "mcp_server.h"

namespace {

constexpr char kTag[] = "DeskbotHeadBehavior";
constexpr int kCenterX = 90;
constexpr int kCenterY = 94;
constexpr int64_t kIdleTickUs = 2'000'000;
constexpr int64_t kEmotionCooldownUs = 2'500'000;
constexpr int64_t kSameEmotionCooldownUs = 4'000'000;
constexpr int kUsbSafeStartupVolume = 75;

int RandomRange(int min_val, int max_val) {
    if (max_val <= min_val) {
        return min_val;
    }
    return min_val + static_cast<int>(esp_random() % static_cast<uint32_t>(max_val - min_val + 1));
}

}  // namespace

DeskbotHeadBehavior::~DeskbotHeadBehavior() {
    if (tick_timer_) {
        esp_timer_stop(tick_timer_);
        esp_timer_delete(tick_timer_);
        tick_timer_ = nullptr;
    }
}

void DeskbotHeadBehavior::Start(bool armed, McpServer& server) {
    armed_ = armed;
    if (!armed_) {
        return;
    }

    server.AddTool(
        "self.head.set_auto_behavior",
        "Enable or disable autonomous idle look-around and emotion-linked head movement.",
        PropertyList({Property("enabled", kPropertyTypeBoolean)}),
        [this](const PropertyList& properties) -> ReturnValue {
            const bool enabled = properties["enabled"].value<bool>();
            auto_enabled_.store(enabled);
            ESP_LOGI(kTag, "Autonomous head behavior %s", enabled ? "enabled" : "disabled");
            return enabled;
        });

    esp_timer_create_args_t timer_args = {
        .callback =
            [](void* arg) {
                auto* self = static_cast<DeskbotHeadBehavior*>(arg);
                Application::GetInstance().Schedule([self]() { self->OnTick(); });
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "head_behavior",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&timer_args, &tick_timer_) == ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_periodic(tick_timer_, kIdleTickUs));
    }
}

void DeskbotHeadBehavior::OnEmotion(const char* emotion) {
    if (!armed_ || !auto_enabled_.load() || emotion == nullptr || emotion[0] == '\0') {
        return;
    }
    std::string emotion_copy(emotion);
    Application::GetInstance().Schedule(
        [this, emotion_copy = std::move(emotion_copy)]() { HandleEmotion(emotion_copy); });
}

void DeskbotHeadBehavior::OnRemoteControlClosed() {
    std::lock_guard lock(mutex_);
    looked_away_ = false;
    next_idle_glance_us_ = 0;
    pending_emotion_.clear();
}

DeskbotServoController::Result DeskbotHeadBehavior::MoveStaggered(int target_x, int target_y,
                                                                  int x_ms, int y_ms) {
    const auto st = servos_.GetStatus();
    const int cur_x =
        st.x.has_commanded ? static_cast<int>(std::lround(st.x.commanded_degrees)) : kCenterX;
    const int cur_y =
        st.y.has_commanded ? static_cast<int>(std::lround(st.y.commanded_degrees)) : kCenterY;
    std::array<DeskbotServoController::Step, 2> steps{};
    size_t count = 0;
    if (std::abs(target_x - cur_x) >= 3 || !st.x.has_commanded) {
        steps[count++] = {
            .x = {DeskbotServoController::AxisMode::kAbsolute, target_x},
            .y = {DeskbotServoController::AxisMode::kHold, 0},
            .duration_ms = x_ms,
        };
    }
    if (std::abs(target_y - cur_y) >= 3 || !st.y.has_commanded) {
        steps[count++] = {
            .x = {DeskbotServoController::AxisMode::kHold, 0},
            .y = {DeskbotServoController::AxisMode::kAbsolute, target_y},
            .duration_ms = y_ms,
        };
    }
    if (count == 0) {
        return DeskbotServoController::Result::kAccepted;
    }
    return servos_.Submit(std::span<const DeskbotServoController::Step>(steps.data(), count), true);
}

bool DeskbotHeadBehavior::CanAutoMove() const {
    const auto status = servos_.GetStatus();
    return status.armed && !status.thermal_inhibited && !status.driver_fault && !status.cooling &&
           !status.moving;
}

void DeskbotHeadBehavior::HandleEmotion(std::string_view emotion) {
    if (!armed_ || !auto_enabled_.load() || emotion.empty() || emotion == "neutral") {
        return;
    }
    const auto state = Application::GetInstance().GetDeviceState();
    if (state != kDeviceStateIdle && state != kDeviceStateListening &&
        state != kDeviceStateSpeaking) {
        return;
    }
    // When powered by a 500 mA USB host port, defer servo bursts while the speaker
    // amplifier is actively speaking at high volume to prevent brownout resets.
    const bool on_usb_host = usb_serial_jtag_is_connected();
    auto* codec = Board::GetInstance().GetAudioCodec();
    const int active_vol = codec ? codec->output_volume() : 70;
    if (on_usb_host && state == kDeviceStateSpeaking && active_vol > kUsbSafeStartupVolume) {
        std::lock_guard lock(mutex_);
        pending_emotion_ = std::string(emotion);
        return;
    }
    const int64_t now = esp_timer_get_time();
    {
        std::lock_guard lock(mutex_);
        if (now - last_emotion_move_us_ < kEmotionCooldownUs) {
            return;
        }
        if (emotion == last_emotion_ && now - last_emotion_move_us_ < kSameEmotionCooldownUs) {
            return;
        }
    }
    if (!CanAutoMove()) {
        return;
    }

    std::string_view action;
    int duration_ms = 0;
    bool marks_looked_away = false;
    bool staggered_thinking = false;
    bool happy_pan_wiggle = false;
    int think_x = kCenterX;
    const bool y_locked = servos_.IsTiltLocked();
    if (emotion == "happy" || emotion == "laughing" || emotion == "funny" || emotion == "loving" ||
        emotion == "delicious" || emotion == "confident" || emotion == "kissy") {
        if (y_locked) {
            happy_pan_wiggle = true;
        } else {
            action = on_usb_host ? "nod_head_slow" : "nod_head";
        }
    } else if (emotion == "angry") {
        action = on_usb_host ? "shake_head_slow" : "shake_head";
    } else if (emotion == "sad" || emotion == "crying" || emotion == "sleepy") {
        action = y_locked ? ((alt_side_++ % 2 == 0) ? "look_left" : "look_right") : "look_down";
        duration_ms = 800;
        marks_looked_away = true;
    } else if (emotion == "surprised" || emotion == "shocked") {
        action = y_locked ? ((alt_side_++ % 2 == 0) ? "look_left" : "look_right") : "look_up";
        duration_ms = 550;
        marks_looked_away = true;
    } else if (emotion == "thinking" || emotion == "confused") {
        staggered_thinking = true;
        think_x = (alt_side_++ % 2 == 0) ? 50 : 130;
        marks_looked_away = true;
    } else if (emotion == "winking" || emotion == "embarrassed" || emotion == "cool" ||
               emotion == "relaxed" || emotion == "silly") {
        action = (alt_side_++ % 2 == 0) ? "look_left" : "look_right";
        duration_ms = 700;
        marks_looked_away = true;
    } else {
        return;
    }

    DeskbotServoController::Result res = DeskbotServoController::Result::kInvalid;
    if (happy_pan_wiggle) {
        const std::array<DeskbotServoController::Step, 3> wiggle = {{
            {.x = {DeskbotServoController::AxisMode::kAbsolute, 70},
             .y = {DeskbotServoController::AxisMode::kHold, 0},
             .duration_ms = 320},
            {.x = {DeskbotServoController::AxisMode::kAbsolute, 110},
             .y = {DeskbotServoController::AxisMode::kHold, 0},
             .duration_ms = 420},
            {.x = {DeskbotServoController::AxisMode::kAbsolute, kCenterX},
             .y = {DeskbotServoController::AxisMode::kHold, 0},
             .duration_ms = 320},
        }};
        res = servos_.Submit(wiggle, true);
    } else if (staggered_thinking) {
        res = MoveStaggered(think_x, 81, 600, 380);
    } else {
        res = servos_.PlayAction(action, duration_ms);
    }
    if (res == DeskbotServoController::Result::kAccepted) {
        std::lock_guard lock(mutex_);
        last_emotion_ = std::string(emotion);
        last_emotion_move_us_ = now;
        looked_away_ = marks_looked_away;
        next_idle_glance_us_ = now + RandomRange(10, 16) * 1'000'000LL;
    }
}

void DeskbotHeadBehavior::OnTick() {
    if (!armed_ || !auto_enabled_.load()) {
        return;
    }
    const auto state = Application::GetInstance().GetDeviceState();
    const int64_t now = esp_timer_get_time();

    std::unique_lock lock(mutex_);
    const auto prev_state = last_state_;
    last_state_ = state;

    // When woken from idle while looking off-center, smoothly face the user.
    if (prev_state == kDeviceStateIdle && state == kDeviceStateListening) {
        const bool need_center = looked_away_;
        looked_away_ = false;
        next_idle_glance_us_ = 0;
        lock.unlock();
        if (need_center && CanAutoMove()) {
            MoveStaggered(kCenterX, kCenterY, 420, 260);
        }
        return;
    }

    // Replay any emotion reaction deferred while speaking on 500 mA USB power.
    if (state != kDeviceStateSpeaking && !pending_emotion_.empty()) {
        std::string deferred = std::move(pending_emotion_);
        pending_emotion_.clear();
        lock.unlock();
        HandleEmotion(deferred);
        return;
    }

    if (state != kDeviceStateIdle) {
        next_idle_glance_us_ = 0;
        return;
    }

    if (next_idle_glance_us_ == 0) {
        next_idle_glance_us_ = now + RandomRange(8, 14) * 1'000'000LL;
        return;
    }
    if (now < next_idle_glance_us_) {
        return;
    }

    const bool was_away = looked_away_;
    lock.unlock();

    if (!CanAutoMove()) {
        std::lock_guard retry_lock(mutex_);
        next_idle_glance_us_ = now + 4'000'000LL;
        return;
    }

    const auto status = servos_.GetStatus();
    const int current_x = status.x.has_commanded
                              ? static_cast<int>(std::lround(status.x.commanded_degrees))
                              : kCenterX;

    int target_x = kCenterX;
    int target_y = kCenterY;
    bool will_be_away = false;
    if (was_away && RandomRange(0, 99) < 40) {
        target_x = kCenterX;
        target_y = kCenterY;
        will_be_away = false;
    } else {
        for (int attempt = 0; attempt < 4; ++attempt) {
            target_x = RandomRange(38, 142);
            if (std::abs(target_x - current_x) >= 18) {
                break;
            }
        }
        target_y = RandomRange(80, 106);
        will_be_away = (std::abs(target_x - kCenterX) > 8 || std::abs(target_y - kCenterY) > 3);
    }

    const int x_ms = RandomRange(800, 1100);
    const int y_ms = RandomRange(550, 750);
    if (MoveStaggered(target_x, target_y, x_ms, y_ms) ==
        DeskbotServoController::Result::kAccepted) {
        std::lock_guard done_lock(mutex_);
        looked_away_ = will_be_away;
        next_idle_glance_us_ = now + RandomRange(10, 18) * 1'000'000LL;
    } else {
        std::lock_guard retry_lock(mutex_);
        next_idle_glance_us_ = now + 6'000'000LL;
    }
}
