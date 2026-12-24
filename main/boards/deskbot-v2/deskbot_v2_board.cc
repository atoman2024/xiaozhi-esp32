#include "sdkconfig.h"

#include <driver/spi_master.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>

#include <memory>

#include "application.h"
#include "button.h"
#include "config.h"
#include "deskbot_audio_codec.h"
#include "deskbot_servo_controller.h"
#include "deskbot_thermal_guard.h"
#include "esp32_camera.h"
#include "mcp_server.h"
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
}  // namespace

class DeskbotV2Board : public WifiBoard {
private:
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    std::unique_ptr<Display> display_;
    std::unique_ptr<Esp32Camera> camera_;
    std::unique_ptr<Button> boot_button_;
    std::unique_ptr<DeskbotAudioCodec> audio_codec_;
    DeskbotServoController servos_{{SERVO_X_GPIO, SERVO_Y_GPIO}};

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
#if CONFIG_USE_EMOTE_MESSAGE_STYLE
        display_ =
            std::make_unique<emote::EmoteDisplay>(panel_, panel_io_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
#else
        display_ = std::make_unique<SpiLcdDisplay>(
            panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y,
            DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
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
        camera_.reset(
            new Esp32Camera(config, {.ov3660_xclk_hz = kOv3660ClockHz, .on_demand_jpeg = true}));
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
            AUDIO_MIC_PDM_GPIO_CLK, AUDIO_MIC_PDM_GPIO_DATA);
    }

    void InitializeHead() {
        bool armed = false;
        if constexpr (DESKBOT_SERVO_AXIS_MAPPING_VERIFIED) {
            armed = servos_.Arm(DeskbotServoController::HardwareMapping::kConfirmed);
            if (!armed) {
                ESP_LOGE(kTag, "Head controller could not arm; PWM remains inhibited");
            }
        }
        servos_.RegisterVoiceTools(McpServer::GetInstance(), armed);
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
    }

    AudioCodec* GetAudioCodec() override { return audio_codec_.get(); }
    Display* GetDisplay() override { return display_.get(); }
    Camera* GetCamera() override { return camera_.get(); }
    bool GetTemperature(float& celsius) override {
        return DeskbotThermalGuard::GetInstance().GetTemperature(celsius);
    }
    void OnRemoteControlClosed() override {
        if constexpr (DESKBOT_SERVO_AXIS_MAPPING_VERIFIED) {
            servos_.Stop();
            // Also stop after any command that already passed its route check on the app task.
            Application::GetInstance().Schedule([this]() { servos_.Stop(); });
        }
    }
};

DECLARE_BOARD(DeskbotV2Board);
