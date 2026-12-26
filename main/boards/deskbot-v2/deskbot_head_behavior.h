#ifndef DESKBOT_HEAD_BEHAVIOR_H
#define DESKBOT_HEAD_BEHAVIOR_H

#include <esp_timer.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "deskbot_servo_controller.h"
#include "device_state.h"

class McpServer;

template <typename BaseDisplay>
class DeskbotDisplay final : public BaseDisplay {
public:
    using EmotionCallback = std::function<void(const char*)>;

    template <typename... Args>
    explicit DeskbotDisplay(EmotionCallback on_emotion, Args&&... args)
        : BaseDisplay(std::forward<Args>(args)...), on_emotion_(std::move(on_emotion)) {}

    bool SetEmotion(const char* emotion) override {
        const bool ok = BaseDisplay::SetEmotion(emotion);
        if (on_emotion_ && emotion != nullptr) {
            on_emotion_(emotion);
        }
        return ok;
    }

private:
    EmotionCallback on_emotion_;
};

class DeskbotHeadBehavior {
public:
    explicit DeskbotHeadBehavior(DeskbotServoController& servos) : servos_(servos) {}
    ~DeskbotHeadBehavior();

    void Start(bool armed, McpServer& server);
    void OnEmotion(const char* emotion);
    void OnRemoteControlClosed();

    void SetAutoEnabled(bool enabled) { auto_enabled_.store(enabled); }
    bool IsAutoEnabled() const { return auto_enabled_.load(); }

private:
    DeskbotServoController::Result MoveStaggered(int target_x, int target_y, int x_ms, int y_ms);
    bool CanAutoMove() const;
    void HandleEmotion(std::string_view emotion);
    void OnTick();

    DeskbotServoController& servos_;
    esp_timer_handle_t tick_timer_ = nullptr;
    bool armed_ = false;
    std::atomic<bool> auto_enabled_{true};
    std::mutex mutex_;
    DeviceState last_state_ = kDeviceStateUnknown;
    bool looked_away_ = false;
    int64_t next_idle_glance_us_ = 0;
    int64_t last_emotion_move_us_ = 0;
    std::string last_emotion_;
    std::string pending_emotion_;
    uint32_t alt_side_ = 0;
};

#endif  // DESKBOT_HEAD_BEHAVIOR_H
