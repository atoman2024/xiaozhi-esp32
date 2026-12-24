#ifndef DESKBOT_HEAD_H
#define DESKBOT_HEAD_H

#include "sdkconfig.h"

#include "config.h"
#include "deskbot_servo_controller.h"

namespace deskbot_v2 {
inline constexpr DeskbotServoController::AxisPins kHeadPins{SERVO_X_GPIO, SERVO_Y_GPIO};
#if CONFIG_DESKBOT_V2_OFFICIAL_V09_HEAD
static_assert(kHeadPins.x == GPIO_NUM_16 && kHeadPins.y == GPIO_NUM_15,
              "The official v0.9 profile requires horizontal GPIO16 and vertical GPIO15");
inline constexpr bool kEnableHeadMotion = true;
#else
inline constexpr bool kEnableHeadMotion = DESKBOT_SERVO_AXIS_MAPPING_VERIFIED;
#endif

inline bool InitializeHead(DeskbotServoController& head, McpServer& server) {
    bool armed = false;
    if constexpr (kEnableHeadMotion) {
        armed = head.Arm(DeskbotServoController::HardwareMapping::kConfirmed);
    }
    head.RegisterVoiceTools(server, armed);
    return armed;
}
}  // namespace deskbot_v2

#endif  // DESKBOT_HEAD_H
