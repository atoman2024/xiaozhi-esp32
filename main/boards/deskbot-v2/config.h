#pragma once

#include <driver/gpio.h>

// ESP32-S3 native USB D-/D+ (GPIO19/20) are reserved for flashing and logs.
#define BOOT_BUTTON_GPIO GPIO_NUM_0

// PDM microphone on I2S0, NS4168 speaker amplifier on I2S1.
#define AUDIO_INPUT_SAMPLE_RATE 16000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000
#define AUDIO_MIC_PDM_GPIO_CLK GPIO_NUM_1
#define AUDIO_MIC_PDM_GPIO_DATA GPIO_NUM_2
#define AUDIO_I2S_SPK_GPIO_DOUT GPIO_NUM_40
#define AUDIO_I2S_SPK_GPIO_BCLK GPIO_NUM_41
#define AUDIO_I2S_SPK_GPIO_LRCK GPIO_NUM_42
// GPIO45 is also a strapping pin; the amplifier is enabled only after boot.
#define AUDIO_CODEC_PA_PIN GPIO_NUM_45
#define AUDIO_CODEC_PA_ENABLE_LEVEL 1
#define AUDIO_CODEC_PA_SETTLE_MS 20

// ST7789P: native 240x284, mounted landscape. RST and BL are tied to 3.3 V.
#define DISPLAY_SPI_SCK_PIN GPIO_NUM_4
#define DISPLAY_SPI_MOSI_PIN GPIO_NUM_5
#define DISPLAY_SPI_CS_PIN GPIO_NUM_6
#define DISPLAY_DC_PIN GPIO_NUM_7
#define DISPLAY_RESET_PIN GPIO_NUM_NC
#define DISPLAY_BACKLIGHT_PIN GPIO_NUM_NC
#define DISPLAY_SPI_MODE 3
#define DISPLAY_SPI_CLOCK_HZ 40000000
#define DISPLAY_WIDTH 284
#define DISPLAY_HEIGHT 240
// Reference rotation 3 sets MADCTL MX and MV (RGB order).
#define DISPLAY_MIRROR_X true
#define DISPLAY_MIRROR_Y false
#define DISPLAY_SWAP_XY true
#define DISPLAY_OFFSET_X 0
#define DISPLAY_OFFSET_Y 0
#define DISPLAY_INVERT_COLOR true

// OV2640 / OV3660 DVP camera. D0..D7 correspond to sensor Y2..Y9.
#define CAMERA_PIN_PWDN GPIO_NUM_NC
#define CAMERA_PIN_RESET GPIO_NUM_NC
#define CAMERA_PIN_XCLK GPIO_NUM_14
#define CAMERA_PIN_SIOD GPIO_NUM_9
#define CAMERA_PIN_SIOC GPIO_NUM_10
#define CAMERA_PIN_D0 GPIO_NUM_39
#define CAMERA_PIN_D1 GPIO_NUM_18
#define CAMERA_PIN_D2 GPIO_NUM_8
#define CAMERA_PIN_D3 GPIO_NUM_17
#define CAMERA_PIN_D4 GPIO_NUM_38
#define CAMERA_PIN_D5 GPIO_NUM_47
#define CAMERA_PIN_D6 GPIO_NUM_21
#define CAMERA_PIN_D7 GPIO_NUM_13
#define CAMERA_PIN_VSYNC GPIO_NUM_11
#define CAMERA_PIN_HREF GPIO_NUM_12
#define CAMERA_PIN_PCLK GPIO_NUM_48

// The ai-maker-lab v0.9 production pin map. Other V2 sources swap these.
#define SERVO_X_GPIO GPIO_NUM_16
#define SERVO_Y_GPIO GPIO_NUM_15
// Optional local override for a separately verified hardware batch. The named
// official-v09 builds use their own Kconfig opt-in and do not require this override.
#define DESKBOT_SERVO_AXIS_MAPPING_VERIFIED false
