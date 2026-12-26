"""Compile the real Deskbot controller against deterministic host SDK doubles."""

import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import textwrap
import unittest


ROOT = Path(__file__).resolve().parents[2]
MAIN = ROOT / "main"
BOARD = MAIN / "boards" / "deskbot-v2"


class DeskbotServoTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            raise unittest.SkipTest("requires a host C++23 compiler")
        flags = ["-std=c++23", "-pthread", "-I/usr/include/cjson"]
        dependencies = subprocess.run(
            [*compiler, *flags, "-x", "c++", "-fsyntax-only", "-"],
            input="#include <expected>\n#include <cJSON.h>\n#include <mbedtls/base64.h>\n"
            "std::expected<int, int> value(0);\n",
            text=True,
            capture_output=True,
            check=False,
        )
        if dependencies.returncode != 0:
            raise unittest.SkipTest("requires C++23 std::expected, libcjson-dev and libmbedtls-dev")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        build = Path(tmp.name)
        headers = {
            "sdkconfig.h": "#pragma once\n",
            "driver/gpio.h": """
                #pragma once
                enum gpio_num_t { GPIO_NUM_NC = -1, GPIO_NUM_15 = 15, GPIO_NUM_16 = 16 };
                enum gpio_pull_mode_t { GPIO_PULLDOWN_ONLY };
                #define GPIO_IS_VALID_OUTPUT_GPIO(pin) ((pin) == GPIO_NUM_15 || (pin) == GPIO_NUM_16)
                int gpio_reset_pin(gpio_num_t);
                int gpio_set_pull_mode(gpio_num_t, gpio_pull_mode_t);
            """,
            "driver/ledc.h": """
                #pragma once
                #include <cstdint>
                enum ledc_mode_t { LEDC_LOW_SPEED_MODE };
                enum ledc_timer_t { LEDC_TIMER_3 };
                enum ledc_channel_t { LEDC_CHANNEL_6 = 6, LEDC_CHANNEL_7 = 7 };
                enum { LEDC_TIMER_14_BIT = 14, LEDC_AUTO_CLK = 0, LEDC_INTR_DISABLE = 0 };
                struct ledc_timer_config_t {
                    ledc_mode_t speed_mode;
                    int duty_resolution;
                    ledc_timer_t timer_num;
                    uint32_t freq_hz;
                    int clk_cfg;
                };
                struct ledc_channel_config_t {
                    int gpio_num;
                    ledc_mode_t speed_mode;
                    ledc_channel_t channel;
                    int intr_type;
                    ledc_timer_t timer_sel;
                    uint32_t duty;
                    int hpoint;
                };
                int ledc_timer_config(const ledc_timer_config_t*);
                int ledc_channel_config(const ledc_channel_config_t*);
                int ledc_stop(ledc_mode_t, ledc_channel_t, uint32_t);
                int ledc_set_duty(ledc_mode_t, ledc_channel_t, uint32_t);
                int ledc_update_duty(ledc_mode_t, ledc_channel_t);
            """,
            "freertos/FreeRTOS.h": """
                #pragma once
                using TickType_t = unsigned;
                constexpr unsigned configTICK_RATE_HZ = 100;
                constexpr unsigned portMAX_DELAY = ~0U;
                constexpr int pdTRUE = 1, pdPASS = 1, tskIDLE_PRIORITY = 0;
            """,
            "freertos/task.h": """
                #pragma once
                #include "FreeRTOS.h"
                struct HostTask;
                using TaskHandle_t = HostTask*;
                int xTaskCreate(void (*)(void*), const char*, unsigned, void*, unsigned, TaskHandle_t*);
                void xTaskNotifyGive(TaskHandle_t);
                unsigned ulTaskNotifyTake(int, TickType_t);
                void vTaskDelete(TaskHandle_t);
            """,
            "freertos/semphr.h": """
                #pragma once
                #include "FreeRTOS.h"
                struct HostSemaphore;
                using SemaphoreHandle_t = HostSemaphore*;
                SemaphoreHandle_t xSemaphoreCreateBinary();
                void xSemaphoreGive(SemaphoreHandle_t);
                void xSemaphoreTake(SemaphoreHandle_t, TickType_t);
                void vSemaphoreDelete(SemaphoreHandle_t);
            """,
            "esp_log.h": """
                template<typename... Args> void ESP_LOGE(const char*, const char*, Args...) {}
            """,
            "esp_system.h": """
                #include <cstdlib>
                [[noreturn]] inline void esp_system_abort(const char*) { std::abort(); }
            """,
            "esp_timer.h": """
                #include <cstdint>
                int64_t esp_timer_get_time();
            """,
            "nvs.h": """
                #include <cstdint>
                using nvs_handle_t = unsigned;
                constexpr int ESP_OK = 0, NVS_READONLY = 0, NVS_READWRITE = 1;
                int nvs_open(const char*, int, nvs_handle_t*);
                int nvs_get_i32(nvs_handle_t, const char*, int32_t*);
                int nvs_set_i32(nvs_handle_t, const char*, int32_t);
                int nvs_commit(nvs_handle_t);
                void nvs_close(nvs_handle_t);
            """,
        }
        for path, content in headers.items():
            path = build / path
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(textwrap.dedent(content))
        cls.build = build
        cls.compiler_flags = [*compiler, *flags, "-Wall", "-Wextra", "-Werror"]
        cls.binary = cls.compile_driver("servo-test")

    @classmethod
    def compile_driver(cls, name, defines=()):
        binary = cls.build / name
        subprocess.run(
            [
                *cls.compiler_flags, *defines,
                "-I", str(cls.build), "-I", str(MAIN), "-I", str(BOARD),
                str(BOARD / "deskbot_servo_controller.cc"),
                str(Path(__file__).with_name("deskbot_servo_controller_test.cc")),
                "-lcjson", "-o", str(binary),
            ],
            check=True,
            timeout=60,
        )
        return binary

    def run_case(self, name):
        subprocess.run([self.binary, name], check=True, timeout=10)

    def test_explicit_arming_and_pwm_faults(self):
        self.run_case("arming")
        self.run_case("fault")

    def test_atomic_batch_order_and_queue_capacity(self):
        self.run_case("batch")

    def test_ramp_calibration_reversal_and_idle_release(self):
        self.run_case("motion")

    def test_immediate_stop_and_thermal_inhibit(self):
        self.run_case("inhibit")
        self.run_case("inhibit_race")

    def test_estimated_heat_budget_and_cooldown(self):
        self.run_case("heat")
        self.run_case("heat_delayed_wake")

    def test_idle_maintenance_persistence(self):
        self.run_case("nvs")

    def test_voice_tools_and_independent_presets(self):
        self.run_case("voice")
        self.run_case("presets")

    def test_build_profiles_gate_motion_and_use_official_axes(self):
        config = json.loads((BOARD / "config.json").read_text())
        builds = {build["name"]: build["sdkconfig_append"] for build in config["builds"]}
        for name, official, style in (
            ("deskbot-v2", False, "DEFAULT"),
            ("deskbot-v2-emote", False, "EMOTE"),
            ("deskbot-v2-official-v09", True, "DEFAULT"),
            ("deskbot-v2-emote-official-v09", True, "EMOTE"),
            ("deskbot-xiaobei-studio", True, "EMOTE"),
        ):
            with self.subTest(name=name):
                settings = builds[name]
                option = "CONFIG_DESKBOT_V2_OFFICIAL_V09_HEAD"
                self.assertIn(f"{option}={'y' if official else 'n'}", settings)
                self.assertEqual("CONFIG_USE_EMOTE_MESSAGE_STYLE=y" in settings, style == "EMOTE")
                binary = self.compile_driver(name, [
                    f"-D{option}={int(official)}",
                    f"-DCONFIG_USE_{style}_MESSAGE_STYLE=1",
                ])
                subprocess.run([binary, "head_profile"], check=True, timeout=10)
