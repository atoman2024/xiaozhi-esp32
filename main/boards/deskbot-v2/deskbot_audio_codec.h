#ifndef DESKBOT_AUDIO_CODEC_H
#define DESKBOT_AUDIO_CODEC_H

#include "audio_codec.h"

#include <driver/gpio.h>

#include <array>
#include <atomic>
#include <mutex>

class DeskbotAudioCodec final : public AudioCodec {
public:
    enum class MicSlot { kAuto, kLeft, kRight };

    // The amp enable is active high. All GPIOs must be distinct.
    DeskbotAudioCodec(int input_sample_rate, int output_sample_rate, gpio_num_t spk_bclk,
                      gpio_num_t spk_ws, gpio_num_t spk_dout, gpio_num_t pa_enable,
                      gpio_num_t mic_clk, gpio_num_t mic_data, MicSlot mic_slot = MicSlot::kAuto);
    ~DeskbotAudioCodec() override;

    void Start() override;
    void SetOutputVolume(int volume) override;
    void SetInputGain(float gain) override;
    void EnableInput(bool enable) override;
    void EnableOutput(bool enable) override;
    bool InputData(std::vector<int16_t>& data) override;

    // Task context only. Latches playback off for this instance and drives PA low before
    // returning, without waiting for settling or DMA. Returns the GPIO status; the latch
    // remains set even on error. Idempotent. Does not stop I2S or configure deep-sleep holds.
    // Shutdown may call EnableOutput(false) separately after asserting other safety outputs.
    esp_err_t MuteForThermalShutdown();

private:
    int Read(int16_t* dest, int samples) override;
    int Write(const int16_t* data, int samples) override;
    void ResetMicSelection();
    void ObserveMicFrame(const int16_t* frame);
    bool PreloadSilence();

    struct PdmProbe {
        int previous = 0;
        uint32_t ac_delta = 0;
        unsigned clipped = 0;
    };

    static constexpr int kFramesPerBuffer = AUDIO_CODEC_DMA_FRAME_NUM;
    static constexpr int kSlots = 2;
    // ESP32-S3 stereo PDM RX DMA puts right first when the clock is not inverted.
    static constexpr int kRightPdmIndex = 0;
    static constexpr int kLeftPdmIndex = 1;
    const gpio_num_t pa_enable_;
    const MicSlot mic_slot_;
    std::mutex rx_mutex_;
    std::mutex tx_mutex_;
    // Only the GPIO transition and latch are serialized here, never a driver wait.
    std::mutex pa_mutex_;
    std::atomic<bool> thermal_muted_{false};
    std::atomic<int> playback_volume_{70};
    std::atomic<float> capture_gain_{1.0f};
    uint32_t tx_generation_ = 0;
    int64_t playback_ready_us_ = 0;
    std::array<int16_t, kFramesPerBuffer * kSlots> tx_pcm_;
    std::array<int16_t, kFramesPerBuffer * kSlots> rx_pcm_;
    std::array<PdmProbe, kSlots> probe_{};
    unsigned probe_frames_ = 0;
    unsigned candidate_windows_ = 0;
    int candidate_slot_ = -1;
    int selected_slot_ = kLeftPdmIndex;
    bool discard_probe_window_ = true;
    bool slot_locked_ = false;
};

#endif  // DESKBOT_AUDIO_CODEC_H
