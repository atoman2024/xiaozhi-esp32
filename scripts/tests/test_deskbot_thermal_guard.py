"""Compile the Deskbot guard with host fakes for the ESP-IDF and MCP boundaries."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest


BOARD = Path(__file__).resolve().parents[2] / "main/boards/deskbot-v2"

PLATFORM = r"""
#pragma once
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using esp_err_t = int;
enum : esp_err_t {
    ESP_OK, ESP_FAIL, ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_ARG,
    ESP_ERR_INVALID_RESPONSE, ESP_ERR_TIMEOUT, ESP_ERR_NVS_NOT_FOUND,
};
inline const char* esp_err_to_name(esp_err_t err) {
    return err == ESP_OK ? "ESP_OK" : "ERROR";
}
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGW(...) ((void)0)

enum class Failure { None, Install, Enable, CreateTimer, StartTimer, DisableWake, ArmWake };
inline Failure failure;
inline std::vector<std::string_view> events;
inline bool installed, enabled;
inline float reading = 70;
inline esp_err_t read_err = ESP_OK;
inline unsigned reads;
using temperature_sensor_handle_t = bool*;
struct temperature_sensor_config_t { int min, max; };
#define TEMPERATURE_SENSOR_CONFIG_DEFAULT(min, max) {min, max}
inline esp_err_t temperature_sensor_install(const temperature_sensor_config_t* config,
                                           temperature_sensor_handle_t* sensor) {
    assert(!installed && config->min <= 50 && config->max > 80);
    if (failure == Failure::Install) return ESP_FAIL;
    installed = true;
    *sensor = &installed;
    return ESP_OK;
}
inline esp_err_t temperature_sensor_enable(temperature_sensor_handle_t sensor) {
    assert(*sensor && !enabled);
    if (failure == Failure::Enable) return ESP_FAIL;
    enabled = true;
    return ESP_OK;
}
inline esp_err_t temperature_sensor_disable(temperature_sensor_handle_t sensor) {
    assert(*sensor && enabled);
    enabled = false;
    return ESP_OK;
}
inline esp_err_t temperature_sensor_uninstall(temperature_sensor_handle_t sensor) {
    assert(*sensor && !enabled);
    *sensor = false;
    return ESP_OK;
}
inline esp_err_t temperature_sensor_get_celsius(temperature_sensor_handle_t sensor, float* value) {
    assert(*sensor && enabled);
    ++reads;
    *value = reading;  // A driver may write a value even on failure.
    return read_err;
}

constexpr int ESP_TIMER_TASK = 0;
struct esp_timer_create_args_t {
    void (*callback)(void*);
    void* arg;
    int dispatch_method;
    const char* name;
    bool skip_unhandled_events;
};
using esp_timer_handle_t = esp_timer_create_args_t*;
inline esp_timer_handle_t timer;
inline bool active;
inline int64_t now;
inline esp_err_t esp_timer_create(const esp_timer_create_args_t* args, esp_timer_handle_t* out) {
    assert(!timer && args->dispatch_method == ESP_TIMER_TASK && !args->skip_unhandled_events);
    if (failure == Failure::CreateTimer) return ESP_FAIL;
    timer = *out = new esp_timer_create_args_t(*args);
    return ESP_OK;
}
inline esp_err_t esp_timer_start_periodic(esp_timer_handle_t handle, uint64_t period) {
    assert(handle == timer && !active && period == 1'000'000);
    if (failure == Failure::StartTimer) return ESP_FAIL;
    active = true;
    return ESP_OK;
}
inline esp_err_t esp_timer_stop(esp_timer_handle_t handle) {
    assert(handle == timer && active);
    active = false;
    return ESP_OK;
}
inline esp_err_t esp_timer_delete(esp_timer_handle_t handle) {
    assert(handle == timer && !active);
    delete timer;
    timer = nullptr;
    return ESP_OK;
}
inline int64_t esp_timer_get_time() { return now; }
inline void Tick(int ticks = 1, int64_t delta = 1'000'000) {
    while (ticks-- > 0) {
        now += delta;
        if (active) timer->callback(timer->arg);
    }
}

constexpr int ESP_SLEEP_WAKEUP_ALL = 0;
inline esp_err_t esp_sleep_disable_wakeup_source(int source) {
    assert(source == ESP_SLEEP_WAKEUP_ALL);
    events.push_back("clear wake");
    return failure == Failure::DisableWake ? ESP_FAIL : ESP_OK;
}
inline esp_err_t esp_sleep_enable_timer_wakeup(uint64_t duration) {
    assert(duration == 600'000'000);
    events.push_back("arm wake");
    return failure == Failure::ArmWake ? ESP_FAIL : ESP_OK;
}
[[noreturn]] inline void esp_deep_sleep_start() {
    events.push_back("sleep");
    throw 0;  // Model non-returning sleep without ending the test process.
}

using nvs_handle_t = int;
constexpr int NVS_READONLY = 0, NVS_READWRITE = 1;
inline std::optional<int32_t> persisted, pending;
inline esp_err_t open_err = ESP_OK, get_err = ESP_OK, set_err = ESP_OK, commit_err = ESP_OK;
inline unsigned nvs_reads, nvs_writes, nvs_closes;
inline esp_err_t nvs_open(std::string_view ns, int mode, nvs_handle_t* nvs) {
    assert(ns == "deskbot_thermal" && ns.size() <= 15);
    *nvs = mode;
    return open_err;
}
inline esp_err_t nvs_get_i32(nvs_handle_t nvs, std::string_view key, int32_t* value) {
    ++nvs_reads;
    assert(nvs == NVS_READONLY && key == "cutoff_c");
    if (get_err != ESP_OK) return get_err;
    if (!persisted) return ESP_ERR_NVS_NOT_FOUND;
    *value = *persisted;
    return ESP_OK;
}
inline esp_err_t nvs_set_i32(nvs_handle_t nvs, std::string_view key, int32_t value) {
    ++nvs_writes;
    assert(nvs == NVS_READWRITE && key == "cutoff_c");
    if (set_err == ESP_OK) pending = value;
    return set_err;
}
inline esp_err_t nvs_commit(nvs_handle_t nvs) {
    assert(nvs == NVS_READWRITE && pending);
    if (commit_err == ESP_OK) persisted = pending;
    return commit_err;
}
inline void nvs_close(nvs_handle_t) { ++nvs_closes; pending.reset(); }

using Field = std::variant<std::nullptr_t, double, bool, std::string>;
using cJSON = std::map<std::string, Field>;
using CJsonUniquePtr = std::unique_ptr<cJSON>;
inline cJSON* cJSON_CreateObject() { return new cJSON; }
inline bool cJSON_AddNumberToObject(cJSON* obj, const char* key, double val) {
    return obj->emplace(key, val).second;
}
inline bool cJSON_AddNullToObject(cJSON* obj, const char* key) {
    return obj->emplace(key, nullptr).second;
}
inline bool cJSON_AddBoolToObject(cJSON* obj, const char* key, bool val) {
    return obj->emplace(key, val).second;
}
inline bool cJSON_AddStringToObject(cJSON* obj, const char* key, const char* val) {
    return obj->emplace(key, std::string(val)).second;
}
struct PropertyList {};
using ToolResult = std::expected<cJSON*, std::string>;
struct McpServer {
    using Tool = std::function<ToolResult(const PropertyList&)>;
    std::map<std::string, Tool> tools;
    static McpServer& GetInstance() {
        static McpServer server;
        return server;
    }
    void AddTool(const char* name, const char*, const PropertyList&, Tool tool) {
        assert(tools.emplace(name, std::move(tool)).second);
    }
};
"""

HARNESS = r"""
#include "platform.h"
#include "deskbot_thermal_guard.h"

int main(int argc, char** argv) {
    assert(argc >= 2);
    std::string_view scenario = argv[1];
    auto& guard = DeskbotThermalGuard::GetInstance();
    auto shutdown = [&] {
        assert(guard.GetStatus().tripped && !active);  // Reentrant status read must not deadlock.
        events.push_back("mute");
        events.push_back("inhibit PWM");
    };

    if (scenario == "start_failure") {
        assert(guard.Start({}) == ESP_ERR_INVALID_ARG);
        for (auto stage : {Failure::Install, Failure::Enable, Failure::CreateTimer,
                           Failure::StartTimer}) {
            failure = stage;
            assert(guard.Start(shutdown) == ESP_FAIL);
            assert(!installed && !enabled && !timer && !active);
            assert(guard.GetStatus().sample_error == ESP_FAIL);
        }
        failure = Failure::None;
    }
    if (scenario == "stored" || (scenario == "threshold" && argc == 3)) {
        persisted = std::stoi(argv[2]);
    } else if (scenario == "nvs_open_failure") {
        open_err = ESP_ERR_NVS_NOT_FOUND;
    } else if (scenario == "nvs_read_failure") {
        get_err = ESP_FAIL;
    } else if (scenario == "maintenance") {
        assert(guard.StoreCutoffForLocalMaintenance(49) == ESP_ERR_INVALID_ARG);
        assert(guard.StoreCutoffForLocalMaintenance(81) == ESP_ERR_INVALID_ARG);
        assert(!nvs_writes);
        open_err = ESP_FAIL;
        assert(guard.StoreCutoffForLocalMaintenance(50) == ESP_FAIL);
        open_err = ESP_OK;
        set_err = ESP_FAIL;
        assert(guard.StoreCutoffForLocalMaintenance(50) == ESP_FAIL);
        set_err = ESP_OK;
        commit_err = ESP_FAIL;
        assert(guard.StoreCutoffForLocalMaintenance(50) == ESP_FAIL);
        assert(!persisted && !pending && nvs_closes == 2);
        commit_err = ESP_OK;
        assert(guard.StoreCutoffForLocalMaintenance(50) == ESP_OK);
    }

    assert(guard.Start(shutdown) == ESP_OK);
    assert(guard.Start(shutdown) == ESP_ERR_INVALID_STATE);
    int32_t expected = persisted && *persisted >= 50 && *persisted <= 80 ? *persisted : 70;
    assert(guard.GetStatus().cutoff_c == expected);
    assert(!guard.GetStatus().temperature_c);

    if (scenario == "maintenance") {
        assert(guard.GetStatus().cutoff_c == 50);
        assert(guard.StoreCutoffForLocalMaintenance(80) == ESP_OK);
        assert(persisted == 80 && guard.GetStatus().cutoff_c == 50 && nvs_reads == 1);
    } else if (scenario == "status") {
        guard.RegisterMcpTool();
        auto& tools = McpServer::GetInstance().tools;
        assert(tools.size() == 1 && tools.contains("self.deskbot.get_thermal"));
        auto& tool = tools.at("self.deskbot.get_thermal");
        CJsonUniquePtr first(tool({}).value());
        assert(std::holds_alternative<std::nullptr_t>(first->at("chip_temperature_c")));
        assert(std::get<double>(first->at("cutoff_c")) == 70);
        assert(!std::get<bool>(first->at("tripped")));
        reading = 65.5;
        Tick();
        CJsonUniquePtr valid(tool({}).value());
        assert(std::get<double>(valid->at("chip_temperature_c")) == 65.5);
        assert(std::get<std::string>(valid->at("sample_error")) == "ESP_OK");
        now += 1'500'001;
        CJsonUniquePtr stale(tool({}).value());
        assert(std::holds_alternative<std::nullptr_t>(stale->at("chip_temperature_c")));
        float celsius = 42;
        assert(!guard.GetTemperature(celsius) && celsius == 42);
        assert(guard.GetStatus().sample_error == ESP_ERR_TIMEOUT);
        assert(reads == 1 && !nvs_writes);
        Tick();
        assert(guard.GetTemperature(celsius) && celsius == 65.5 && reads == 2);
    } else if (scenario == "threshold" || scenario == "break" ||
               scenario == "wake_error") {
        reading = static_cast<float>(expected) - 0.1f;
        Tick(40);
        assert(guard.GetStatus().over_cutoff_ms == 0 && events.empty());
        reading = static_cast<float>(expected);
        if (scenario == "break") {
            for (std::string_view interrupt : {"cool", "driver", "nan", "gap", "clock"}) {
                Tick(20);
                assert(guard.GetStatus().over_cutoff_ms > 0);
                if (interrupt == "cool") {
                    reading = static_cast<float>(expected) - 0.1f;
                    Tick();
                } else if (interrupt == "driver") {
                    read_err = ESP_FAIL;
                    Tick();
                    assert(!guard.GetStatus().temperature_c);
                    assert(guard.GetStatus().sample_error == ESP_FAIL);
                    read_err = ESP_OK;
                } else if (interrupt == "nan") {
                    reading = std::numeric_limits<float>::quiet_NaN();
                    Tick();
                    assert(!guard.GetStatus().temperature_c);
                    assert(guard.GetStatus().sample_error == ESP_ERR_INVALID_RESPONSE);
                } else if (interrupt == "gap") {
                    Tick(1, 1'500'001);
                } else {
                    Tick(1, -1'000'000);
                }
                assert(guard.GetStatus().over_cutoff_ms == 0 && events.empty());
                reading = static_cast<float>(expected);
            }
            // End the last reset sample so the test below begins a fresh streak.
            reading = 60;
            Tick();
            reading = static_cast<float>(expected);
        }
        Tick(30);
        assert(guard.GetStatus().over_cutoff_ms == 29'000 && events.empty());
        Tick(1, 999'999);
        assert(guard.GetStatus().over_cutoff_ms == 29'999 && events.empty());
        if (scenario == "wake_error") {
            failure = std::string_view(argv[2]) == "disable" ? Failure::DisableWake
                                                             : Failure::ArmWake;
        }
        bool slept = false;
        try {
            Tick(1, 1);
        } catch (int) {
            slept = true;
        }
        std::vector<std::string_view> order{"mute", "inhibit PWM", "clear wake"};
        if (failure != Failure::DisableWake) order.push_back("arm wake");
        if (failure == Failure::None) order.push_back("sleep");
        assert(slept == (failure == Failure::None) && events == order);
        assert(guard.GetStatus().sleep_error == (slept ? ESP_OK : ESP_FAIL));
        Tick(60);
        assert(events == order && !active && guard.GetStatus().tripped);
        assert(guard.GetStatus().over_cutoff_ms == 30'000);
        assert(guard.GetStatus().temperature_c == expected);
        float celsius = 42;
        assert(!guard.GetTemperature(celsius) && celsius == 42);
    }
}
"""


class DeskbotThermalGuardTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            raise unittest.SkipTest("requires a host C++23 compiler")
        probe = subprocess.run(
            [*compiler, "-std=c++23", "-x", "c++", "-fsyntax-only", "-"],
            input="#include <expected>\nstd::expected<int, int> result(0);\n",
            text=True,
            capture_output=True,
        )
        if probe.returncode != 0:
            raise unittest.SkipTest("requires C++23 standard library support: " + probe.stderr)
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        build = Path(temp.name)
        (build / "driver").mkdir()
        for header in ("esp_err.h", "esp_log.h", "esp_sleep.h", "esp_timer.h", "nvs.h",
                       "driver/temperature_sensor.h", "mcp_server.h"):
            (build / header).write_text('#include "platform.h"\n')
        (build / "platform.h").write_text(PLATFORM)
        (build / "test.cc").write_text(HARNESS)
        cls.binary = build / "test"
        subprocess.run(
            [*compiler, "-std=c++23", "-Wall", "-Wextra", "-Werror", "-pthread",
             "-I", str(build), "-I", str(BOARD), str(BOARD / "deskbot_thermal_guard.cc"),
             str(build / "test.cc"), "-o", str(cls.binary)],
            check=True,
        )

    def run_case(self, *args):
        subprocess.run([self.binary, *args], check=True, timeout=5)

    def test_exact_sustain_and_shutdown_order(self):
        for args in ((), ("50",), ("80",)):
            with self.subTest(cutoff=args):
                self.run_case("threshold", *args)

    def test_cool_invalid_missing_and_nonmonotonic_samples_break_the_streak(self):
        self.run_case("break")

    def test_sleep_setup_failure_leaves_outputs_latched(self):
        for stage in ("disable", "arm"):
            with self.subTest(stage=stage):
                self.run_case("wake_error", stage)

    def test_persisted_limits_and_default(self):
        for stored in ("49", "50", "75", "80", "81", "-2147483648", "2147483647"):
            with self.subTest(stored=stored):
                self.run_case("stored", stored)
        self.run_case("nvs_open_failure")
        self.run_case("nvs_read_failure")

    def test_local_maintenance_write_only_takes_effect_on_start(self):
        self.run_case("maintenance")

    def test_startup_failures_allow_retry(self):
        self.run_case("start_failure")

    def test_only_read_only_mcp_is_registered_and_no_sensor_io_on_status_reads(self):
        self.run_case("status")


if __name__ == "__main__":
    unittest.main()
