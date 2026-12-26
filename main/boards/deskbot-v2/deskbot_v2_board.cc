#include "sdkconfig.h"

#include <driver/spi_master.h>
#if CONFIG_USE_USB_HOST_BRIDGE
#include <driver/usb_serial_jtag.h>
#endif
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <esp_timer.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "application.h"
#include "button.h"
#include "config.h"
#include "deskbot_audio_codec.h"
#include "deskbot_head.h"
#include "deskbot_head_behavior.h"
#include "deskbot_thermal_guard.h"
#include "esp32_camera.h"
#include "mcp_server.h"
#if CONFIG_USE_USB_HOST_BRIDGE
#include "protocols/usb_bridge_protocol.h"
#include "usb_host_bridge.h"
#endif
#include <ssid_manager.h>
#include <wifi_manager.h>
#include "wifi_board.h"
#if CONFIG_USE_EMOTE_MESSAGE_STYLE
#include "emote_display.h"
#else
#include "lcd_display.h"
#endif

namespace {
constexpr char kTag[] = "DeskbotV2";
constexpr auto kDisplaySpiHost = SPI3_HOST;
constexpr int kOv2640ClockHz = 10 * 1000 * 1000;
constexpr int kOv3660ClockHz = 20 * 1000 * 1000;
#if CONFIG_USE_USB_HOST_BRIDGE
constexpr int kCenterX = 90;
constexpr int kCenterY = 94;
constexpr int kUsbSafeStartupVolume = 75;
#endif
}  // namespace

class DeskbotV2Board : public WifiBoard {
private:
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    std::unique_ptr<Display> display_;
    std::unique_ptr<Esp32Camera> camera_;
    std::unique_ptr<Button> boot_button_;
    std::unique_ptr<DeskbotAudioCodec> audio_codec_;
    DeskbotServoController servos_{deskbot_v2::kHeadPins};
    DeskbotHeadBehavior head_behavior_{servos_};
#if CONFIG_USE_USB_HOST_BRIDGE
    UsbHostBridge usb_host_bridge_;
    esp_timer_handle_t usb_probe_timer_ = nullptr;
    bool usb_probe_pending_ = false;
#endif
    bool wifi_network_started_ = false;
    std::atomic<bool> wifi_enabled_{false};

    void InitializePanel() {
        spi_bus_config_t bus = {};
        bus.sclk_io_num = DISPLAY_SPI_SCK_PIN;
        bus.mosi_io_num = DISPLAY_SPI_MOSI_PIN;
        bus.miso_io_num = GPIO_NUM_NC;
        bus.quadwp_io_num = GPIO_NUM_NC;
        bus.quadhd_io_num = GPIO_NUM_NC;
        bus.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(kDisplaySpiHost, &bus, SPI_DMA_CH_AUTO));

        esp_lcd_panel_io_spi_config_t io = {};
        io.cs_gpio_num = DISPLAY_SPI_CS_PIN;
        io.dc_gpio_num = DISPLAY_DC_PIN;
        io.spi_mode = DISPLAY_SPI_MODE;
        io.pclk_hz = DISPLAY_SPI_CLOCK_HZ;
        io.trans_queue_depth = 10;
        io.lcd_cmd_bits = 8;
        io.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(kDisplaySpiHost, &io, &panel_io_));

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RESET_PIN;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io_, &panel_config, &panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, DISPLAY_INVERT_COLOR));
        ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel_, DISPLAY_SWAP_XY));
        ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y));
        ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel_, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y));
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));
    }

    void InitializeDisplay() {
        auto on_emotion = [this](const char* emotion) { head_behavior_.OnEmotion(emotion); };
#if CONFIG_USE_EMOTE_MESSAGE_STYLE
        display_ = std::make_unique<DeskbotDisplay<emote::EmoteDisplay>>(
            std::move(on_emotion), panel_, panel_io_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
#else
        display_ = std::make_unique<DeskbotDisplay<SpiLcdDisplay>>(
            std::move(on_emotion), panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT,
            DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y,
            DISPLAY_SWAP_XY);
#endif
    }

    void InitializeCamera() {
        camera_config_t config = {};
        config.pin_d0 = CAMERA_PIN_D0;
        config.pin_d1 = CAMERA_PIN_D1;
        config.pin_d2 = CAMERA_PIN_D2;
        config.pin_d3 = CAMERA_PIN_D3;
        config.pin_d4 = CAMERA_PIN_D4;
        config.pin_d5 = CAMERA_PIN_D5;
        config.pin_d6 = CAMERA_PIN_D6;
        config.pin_d7 = CAMERA_PIN_D7;
        config.pin_xclk = CAMERA_PIN_XCLK;
        config.pin_pclk = CAMERA_PIN_PCLK;
        config.pin_vsync = CAMERA_PIN_VSYNC;
        config.pin_href = CAMERA_PIN_HREF;
        config.pin_sccb_sda = CAMERA_PIN_SIOD;
        config.pin_sccb_scl = CAMERA_PIN_SIOC;
        config.pin_pwdn = CAMERA_PIN_PWDN;
        config.pin_reset = CAMERA_PIN_RESET;
        // On ESP32-S3 the camera driver generates XCLK in LCD_CAM, not LEDC.
        config.xclk_freq_hz = kOv2640ClockHz;
        config.pixel_format = PIXFORMAT_JPEG;
        config.frame_size = FRAMESIZE_QVGA;
        config.jpeg_quality = 24;
        config.fb_count = 2;
        config.fb_location = CAMERA_FB_IN_PSRAM;
        config.grab_mode = CAMERA_GRAB_LATEST;
        camera_.reset(new Esp32Camera(
            config,
            {.ov3660_xclk_hz = kOv3660ClockHz, .on_demand_jpeg = true, .deinit_when_idle = true}));
        if (!camera_->IsInitialized()) {
            ESP_LOGW(kTag, "Camera unavailable; continuing without vision");
            camera_.reset();
        }
    }

    void InitializeButtons() {
        boot_button_ = std::make_unique<Button>(BOOT_BUTTON_GPIO);
        boot_button_->OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
            } else {
                app.ToggleChatState();
            }
        });
        boot_button_->OnLongPress([this]() { EnterWifiConfigMode(); });
    }

    void InitializeAudio() {
        audio_codec_ = std::make_unique<DeskbotAudioCodec>(
            AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE, AUDIO_I2S_SPK_GPIO_BCLK,
            AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_CODEC_PA_PIN,
            AUDIO_MIC_PDM_GPIO_CLK, AUDIO_MIC_PDM_GPIO_DATA, DeskbotAudioCodec::MicSlot::kAuto);
    }

    void InitializeHead() {
        const bool armed = deskbot_v2::InitializeHead(servos_, McpServer::GetInstance());
        if constexpr (deskbot_v2::kEnableHeadMotion) {
            if (!armed) {
                ESP_LOGE(kTag, "Head controller could not arm; PWM remains inhibited");
            }
        }
        head_behavior_.Start(armed, McpServer::GetInstance());
    }

    void InitializeThermal() {
        auto& guard = DeskbotThermalGuard::GetInstance();
        guard.Start([this]() {
            const auto mute_result = audio_codec_->MuteForThermalShutdown();
            servos_.InhibitPwmForThermal();
            if (mute_result != ESP_OK) {
                ESP_LOGE(kTag, "PA output did not confirm shutoff: %s",
                         esp_err_to_name(mute_result));
            } else if (auto hold_result = gpio_hold_en(AUDIO_CODEC_PA_PIN); hold_result == ESP_OK) {
                gpio_deep_sleep_hold_en();
            } else {
                ESP_LOGE(kTag, "Could not hold PA low in deep sleep: %s",
                         esp_err_to_name(hold_result));
            }
        });
        guard.RegisterMcpTool();
    }

public:
    DeskbotV2Board() {
        // Mute the active-high amplifier immediately, before reserving peripheral buffers.
        ESP_ERROR_CHECK(gpio_set_level(AUDIO_CODEC_PA_PIN, 0));
        ESP_ERROR_CHECK(gpio_set_direction(AUDIO_CODEC_PA_PIN, GPIO_MODE_OUTPUT));
        gpio_deep_sleep_hold_dis();
        ESP_ERROR_CHECK(gpio_hold_dis(AUDIO_CODEC_PA_PIN));
        InitializePanel();
        // Reserve camera DMA memory before either display renderer or the audio codec starts.
        InitializeCamera();
        InitializeDisplay();
        InitializeAudio();
        InitializeHead();
        InitializeButtons();
        InitializeThermal();
#if CONFIG_USE_USB_HOST_BRIDGE
        UsbHostBridge::Options opts;
        opts.on_notify = [this](const std::string& emotion) {
            head_behavior_.OnEmotion(emotion.c_str());
        };
        opts.head_handler = [this](const UsbHostBridge::HeadCommand& cmd) -> std::string {
            return HandleHeadCommand(cmd);
        };
        opts.wifi_handlers = {
            .get_status = [this]() -> UsbHostBridge::WifiStatus {
                UsbHostBridge::WifiStatus st;
                auto& wifi = WifiManager::GetInstance();
                const bool ready = wifi.IsInitialized();
                st.enabled = wifi_enabled_.load();
                st.connected = ready && wifi.IsConnected();
                if (ready) {
                    st.ssid = wifi.GetSsid();
                    st.ip = wifi.GetIpAddress();
                    st.rssi = wifi.GetRssi();
                    st.channel = wifi.GetChannel();
                }
                return st;
            },
            .set_power = [this](bool enabled) -> bool { return SetWifiPower(enabled); },
            .configure =
                [this](const std::string& ssid, const std::string& password, bool reconnect) {
                    SsidManager::GetInstance().AddSsid(ssid, password);
                    if (!reconnect) {
                        return;
                    }
                    if (!WifiManager::GetInstance().IsInitialized()) {
                        SetWifiPower(true);
                    } else {
                        WifiManager::GetInstance().StopStation();
                        WifiManager::GetInstance().StartStation();
                        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
                    }
                },
        };
        opts.on_host_hello = [this]() { HandleUsbHostHello(); };
        usb_host_bridge_.Start(std::move(opts));
        // On a 500 mA USB host port, cap initial boot volume to 75% so the first TTS
        // burst does not stack with Wi-Fi TX peaks to trigger brownout resets.
        Application::GetInstance().Schedule([this]() {
            if (usb_serial_jtag_is_connected() && audio_codec_ &&
                audio_codec_->output_volume() > kUsbSafeStartupVolume) {
                ESP_LOGI(kTag, "Softening startup volume %d -> %d for USB power budget",
                         audio_codec_->output_volume(), kUsbSafeStartupVolume);
                audio_codec_->SetOutputVolume(kUsbSafeStartupVolume);
            }
        });
#endif
    }

    ~DeskbotV2Board() override {
#if CONFIG_USE_USB_HOST_BRIDGE
        if (usb_probe_timer_) {
            esp_timer_stop(usb_probe_timer_);
            esp_timer_delete(usb_probe_timer_);
            usb_probe_timer_ = nullptr;
        }
#endif
    }

    AudioCodec* GetAudioCodec() override { return audio_codec_.get(); }
    Display* GetDisplay() override { return display_.get(); }
    Camera* GetCamera() override { return camera_.get(); }
    NetworkInterface* GetNetwork() override {
#if CONFIG_USE_USB_HOST_BRIDGE
        if (!wifi_enabled_.load() && usb_host_bridge_.IsHostBridgeActive()) {
            return usb_host_bridge_.GetProxyNetwork(WifiBoard::GetNetwork());
        }
#endif
        return WifiBoard::GetNetwork();
    }

#if CONFIG_USE_USB_HOST_BRIDGE
    std::string HandleHeadCommand(const UsbHostBridge::HeadCommand& cmd) {
        if (cmd.cmd == "set_angle") {
            servos_.SetAngle(cmd.x, cmd.y, cmd.duration_ms);
        } else if (cmd.cmd == "play_action" && !cmd.action.empty()) {
            servos_.PlayAction(cmd.action, cmd.duration_ms);
        } else if (cmd.cmd == "stop") {
            servos_.Stop(cmd.recenter);
        } else if (cmd.cmd == "set_auto") {
            head_behavior_.SetAutoEnabled(cmd.enabled);
        } else if (cmd.cmd == "set_y_lock") {
            servos_.SetTiltLocked(cmd.enabled);
        }
        const auto st = servos_.GetStatus();
        char buf[240];
        std::snprintf(
            buf, sizeof(buf),
            "{\"armed\":%s,\"moving\":%s,\"cooling\":%s,\"auto_enabled\":%s,\"y_locked\":%s,"
            "\"x\":%.1f,\"y\":%.1f,\"min_x\":%d,\"max_x\":%d,\"min_y\":%d,\"max_y\":%d}",
            st.armed ? "true" : "false", st.moving ? "true" : "false",
            st.cooling ? "true" : "false", head_behavior_.IsAutoEnabled() ? "true" : "false",
            st.tilt_locked ? "true" : "false",
            st.x.has_commanded ? st.x.commanded_degrees : static_cast<float>(kCenterX),
            st.y.has_commanded ? st.y.commanded_degrees : static_cast<float>(kCenterY),
            DeskbotServoController::kMinX, DeskbotServoController::kMaxX,
            DeskbotServoController::kMinY, DeskbotServoController::kMaxY);
        return std::string(buf);
    }

    void AttachUsbVoiceBridge() {
        auto proto = std::make_unique<UsbBridgeProtocol>(
            [this](const std::string& line) { return usb_host_bridge_.SendRawJsonLine(line); },
            [this]() { usb_host_bridge_.SetBridgeCallbacks({}); });
        UsbBridgeProtocol* raw = proto.get();
        usb_host_bridge_.SetBridgeCallbacks({
            .on_rx_json = [raw](const cJSON* root) { raw->OnHostRxJson(root); },
            .on_rx_audio = [raw](const char* b64) { raw->OnHostRxAudio(b64); },
            .on_closed = [raw](const std::string& reason) { raw->OnHostClosed(reason); },
            .on_tick = [raw]() { raw->CheckInactivityTimeout(); },
        });
        Application::GetInstance().ActivateCustomProtocol(std::move(proto));
    }

    void CancelUsbProbeTimer() {
        if (usb_probe_timer_) {
            esp_timer_stop(usb_probe_timer_);
        }
        usb_probe_pending_ = false;
    }

    void HandleUsbHostHello() {
        if (usb_probe_pending_) {
            ESP_LOGI(kTag, "USB host bridge responded to boot probe; keeping Wi-Fi OFF");
            CancelUsbProbeTimer();
            wifi_enabled_.store(false);
            AttachUsbVoiceBridge();
            if (display_) {
                display_->SetEmotion("happy");
                display_->ShowNotification("USB Bridge · Wi-Fi OFF", 3000);
                display_->UpdateStatusBar(true);
            }
            return;
        }
#if CONFIG_USB_HOST_BRIDGE_PREFER_OVER_WIFI
        const auto st = Application::GetInstance().GetDeviceState();
        if (wifi_enabled_.load() && (st == kDeviceStateIdle || st == kDeviceStateWifiConfiguring)) {
            ESP_LOGI(kTag, "USB host bridge became active; switching off Wi-Fi to save power");
            SetWifiPower(false);
        }
#endif
    }

    bool SetWifiPower(bool enabled) {
        CancelUsbProbeTimer();
        if (enabled) {
            Application::GetInstance().ResetProtocol();
            if (!wifi_network_started_) {
                wifi_network_started_ = true;
                wifi_enabled_.store(true);
                WifiBoard::StartNetwork();
                WifiBoard::SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
            } else if (!wifi_enabled_.load()) {
                wifi_enabled_.store(true);
                TryWifiConnect();
                WifiBoard::SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
            }
            if (display_) {
                display_->ShowNotification("Enabling Wi-Fi...", 2500);
                display_->UpdateStatusBar(true);
            }
        } else {
            // Switch to USB voice bridge first so the previous MQTT/WebSocket protocol is
            // torn down cleanly before the Wi-Fi station socket is shut off.
            wifi_enabled_.store(false);
            AttachUsbVoiceBridge();
            if (connect_timer_) {
                esp_timer_stop(connect_timer_);
            }
            if (WifiManager::GetInstance().IsInitialized()) {
                WifiManager::GetInstance().StopConfigAp();
                WifiManager::GetInstance().StopStation();
            }
            if (display_) {
                display_->ShowNotification("USB Bridge (Wi-Fi OFF)", 2500);
                display_->UpdateStatusBar(true);
            }
        }
        return wifi_enabled_.load();
    }
#endif  // CONFIG_USE_USB_HOST_BRIDGE

    void StartWifiNormal() {
        wifi_network_started_ = true;
        wifi_enabled_.store(true);
        WifiBoard::StartNetwork();
        // Desktop-powered board: keep Wi-Fi modem sleep disabled from initial
        // association onward to avoid DTIM latency and TCP handshake loss.
        WifiBoard::SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    }

    void StartNetwork() override {
#if CONFIG_USE_USB_HOST_BRIDGE
        const bool on_usb_host = usb_serial_jtag_is_connected();
        // Lock tilt (Y) servo on 500 mA PC USB ports to prevent brownout resets.
        servos_.SetTiltLocked(on_usb_host);
#if CONFIG_USB_HOST_BRIDGE_PREFER_OVER_WIFI
        if (on_usb_host) {
            if (usb_host_bridge_.IsHostBridgeActive()) {
                ESP_LOGI(kTag, "USB host bridge already active at boot; keeping Wi-Fi OFF");
                wifi_enabled_.store(false);
                Application::GetInstance().Schedule([this]() {
                    AttachUsbVoiceBridge();
                    if (display_) {
                        display_->SetEmotion("happy");
                        display_->ShowNotification("USB Bridge · Wi-Fi OFF", 3000);
                        display_->UpdateStatusBar(true);
                    }
                });
                return;
            }
            ESP_LOGI(kTag, "USB host detected; probing host bridge (3s) before starting Wi-Fi");
            wifi_enabled_.store(false);
            usb_probe_pending_ = true;
            usb_host_bridge_.SendBridgeProbe();
            if (usb_probe_timer_ == nullptr) {
                esp_timer_create_args_t args = {
                    .callback =
                        [](void* arg) {
                            auto* self = static_cast<DeskbotV2Board*>(arg);
                            Application::GetInstance().Schedule([self]() {
                                if (!self->usb_probe_pending_) {
                                    return;
                                }
                                self->usb_probe_pending_ = false;
                                ESP_LOGI(kTag,
                                         "No USB host bridge reply in 3s; falling back to Wi-Fi");
                                self->StartWifiNormal();
                            });
                        },
                    .arg = this,
                    .dispatch_method = ESP_TIMER_TASK,
                    .name = "usb_bridge_probe",
                    .skip_unhandled_events = true,
                };
                ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_create(&args, &usb_probe_timer_));
            }
            if (usb_probe_timer_) {
                esp_timer_start_once(usb_probe_timer_, 3'000'000ULL);
            }
            return;
        }
#endif
#endif
        StartWifiNormal();
    }
    void SetPowerSaveLevel(PowerSaveLevel level) override {
        (void)level;
        if (wifi_enabled_.load() && WifiManager::GetInstance().IsInitialized()) {
            WifiBoard::SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        }
    }
    bool GetTemperature(float& celsius) override {
        return DeskbotThermalGuard::GetInstance().GetTemperature(celsius);
    }
    void OnRemoteControlClosed() override {
        head_behavior_.OnRemoteControlClosed();
        if constexpr (deskbot_v2::kEnableHeadMotion) {
            servos_.Stop();
            // Also stop after any command that already passed its route check on the app task.
            Application::GetInstance().Schedule([this]() { servos_.Stop(); });
        }
    }
};

DECLARE_BOARD(DeskbotV2Board);
