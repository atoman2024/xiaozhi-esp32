#include "deskbot_audio_codec.h"

#include <driver/i2s_pdm.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/task.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace {

constexpr char kTag[] = "DeskbotAudioCodec";
constexpr int64_t kAmpSettleUs = 20'000;
constexpr uint32_t kIoTimeoutMs = 30;

}  // namespace

DeskbotAudioCodec::DeskbotAudioCodec(int input_sample_rate, int output_sample_rate,
                                     gpio_num_t spk_bclk, gpio_num_t spk_ws, gpio_num_t spk_dout,
                                     gpio_num_t pa_enable, gpio_num_t mic_clk, gpio_num_t mic_data,
                                     MicSlot mic_slot)
    : pa_enable_(pa_enable), mic_slot_(mic_slot) {
    ESP_ERROR_CHECK(GPIO_IS_VALID_OUTPUT_GPIO(pa_enable_) ? ESP_OK : ESP_ERR_INVALID_ARG);
    // Set the output latch low before enabling the GPIO driver.
    ESP_ERROR_CHECK(gpio_set_level(pa_enable_, 0));
    gpio_config_t pa_config{};
    pa_config.pin_bit_mask = 1ULL << pa_enable_;
    pa_config.mode = GPIO_MODE_OUTPUT;
    pa_config.pull_down_en = GPIO_PULLDOWN_ENABLE;
    ESP_ERROR_CHECK(gpio_config(&pa_config));

    auto pins = std::array{spk_bclk, spk_ws, spk_dout, pa_enable_, mic_clk, mic_data};
    std::sort(pins.begin(), pins.end());
    ESP_ERROR_CHECK(std::adjacent_find(pins.begin(), pins.end()) == pins.end() &&
                            input_sample_rate > 0 && output_sample_rate > 0
                        ? ESP_OK
                        : ESP_ERR_INVALID_ARG);
    input_sample_rate_ = input_sample_rate;
    output_sample_rate_ = output_sample_rate;
    // AudioCodec remains logically mono in both directions. The second PDM slot
    // is another clock edge, not a time-aligned speaker reference.

    // The generic PDM codec initializes 32-bit mono TX and mono RX in its
    // constructor. Own these channels here so their DMA layouts are correct
    // from initialization and we can clear the entire speaker DMA ring.
    i2s_chan_config_t tx = I2S_CHANNEL_DEFAULT_CONFIG(XIAOZHI_I2S_PORT(1), I2S_ROLE_MASTER);
    tx.dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM;
    tx.dma_frame_num = kFramesPerBuffer;
    tx.auto_clear_after_cb = true;
    ESP_ERROR_CHECK(i2s_new_channel(&tx, &tx_handle_, nullptr));
    i2s_std_config_t speaker = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(static_cast<uint32_t>(output_sample_rate_)),
        .slot_cfg =
            I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED,
                     .bclk = spk_bclk,
                     .ws = spk_ws,
                     .dout = spk_dout,
                     .din = I2S_GPIO_UNUSED,
                     .invert_flags = {}},
    };
    speaker.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &speaker));

    i2s_chan_config_t rx = I2S_CHANNEL_DEFAULT_CONFIG(XIAOZHI_I2S_PORT(0), I2S_ROLE_MASTER);
    rx.dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM;
    rx.dma_frame_num = kFramesPerBuffer;
    ESP_ERROR_CHECK(i2s_new_channel(&rx, nullptr, &rx_handle_));
    i2s_pdm_rx_config_t mic = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(static_cast<uint32_t>(input_sample_rate_)),
        .slot_cfg =
            I2S_PDM_RX_SLOT_PCM_FMT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.clk = mic_clk, .din = mic_data, .invert_flags = {}},
    };
    mic.slot_cfg.slot_mask = I2S_PDM_SLOT_BOTH;
    ESP_ERROR_CHECK(i2s_channel_init_pdm_rx_mode(rx_handle_, &mic));
}

DeskbotAudioCodec::~DeskbotAudioCodec() {
    ESP_ERROR_CHECK_WITHOUT_ABORT(MuteForThermalShutdown());
    EnableOutput(false);
    EnableInput(false);
    ESP_ERROR_CHECK_WITHOUT_ABORT(i2s_del_channel(tx_handle_));
    ESP_ERROR_CHECK_WITHOUT_ABORT(i2s_del_channel(rx_handle_));
}

void DeskbotAudioCodec::Start() {
    AudioCodec::Start();
    playback_volume_.store(std::clamp(output_volume_, 0, 100));
}

void DeskbotAudioCodec::SetOutputVolume(int volume) {
    volume = std::clamp(volume, 0, 100);
    playback_volume_.store(volume);
    AudioCodec::SetOutputVolume(volume);
}

void DeskbotAudioCodec::SetInputGain(float gain) {
    gain = std::isfinite(gain) && gain > 0.0f ? gain : 1.0f;
    capture_gain_.store(gain);
    AudioCodec::SetInputGain(gain);
}

void DeskbotAudioCodec::EnableInput(bool enable) {
    std::lock_guard lock(rx_mutex_);
    if (enable == input_enabled_) {
        return;
    }
    if (enable) {
        ResetMicSelection();
    }
    const auto status = enable ? i2s_channel_enable(rx_handle_) : i2s_channel_disable(rx_handle_);
    if (status != ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(status);
        return;
    }
    AudioCodec::EnableInput(enable);
}

esp_err_t DeskbotAudioCodec::MuteForThermalShutdown() {
    std::lock_guard lock(pa_mutex_);
    thermal_muted_.store(true);
    return gpio_set_level(pa_enable_, 0);
}

bool DeskbotAudioCodec::PreloadSilence() {
    static constexpr int16_t kSilence[kFramesPerBuffer * kSlots]{};
    // IDF preload operates on READY channels and advances across DMA descriptors.
    // Fill every descriptor, including those that may have old PCM after disable.
    for (int i = 0; i < AUDIO_CODEC_DMA_DESC_NUM; ++i) {
        size_t loaded = 0;
        const auto status =
            i2s_channel_preload_data(tx_handle_, kSilence, sizeof(kSilence), &loaded);
        if (status != ESP_OK || loaded != sizeof(kSilence)) {
            ESP_LOGE(kTag, "TX silence preload failed: %s (%u/%u bytes)", esp_err_to_name(status),
                     static_cast<unsigned>(loaded), static_cast<unsigned>(sizeof(kSilence)));
            return false;
        }
    }
    return true;
}

void DeskbotAudioCodec::EnableOutput(bool enable) {
    std::lock_guard lock(tx_mutex_);
    if (enable == output_enabled_) {
        return;
    }
    if (!enable) {
        esp_err_t pa_status;
        {
            std::lock_guard pa_lock(pa_mutex_);
            pa_status = gpio_set_level(pa_enable_, 0);
        }
        ++tx_generation_;
        ESP_ERROR_CHECK_WITHOUT_ABORT(i2s_channel_disable(tx_handle_));
        ESP_ERROR_CHECK_WITHOUT_ABORT(pa_status);
        AudioCodec::EnableOutput(false);
        return;
    }
    if (thermal_muted_.load() || !PreloadSilence()) {
        return;
    }
    // A shutdown may have arrived while filling DMA.
    if (thermal_muted_.load()) {
        return;
    }
    const auto tx_status = i2s_channel_enable(tx_handle_);
    if (tx_status != ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(tx_status);
        return;
    }
    esp_err_t pa_status = ESP_OK;
    bool powered = false;
    {
        std::lock_guard pa_lock(pa_mutex_);
        if (!thermal_muted_.load()) {
            pa_status = gpio_set_level(pa_enable_, 1);
            powered = pa_status == ESP_OK;
        }
    }
    if (!powered) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(pa_status);
        ESP_ERROR_CHECK_WITHOUT_ABORT(i2s_channel_disable(tx_handle_));
        return;
    }
    playback_ready_us_ = esp_timer_get_time() + kAmpSettleUs;
    AudioCodec::EnableOutput(true);
}

int DeskbotAudioCodec::Write(const int16_t* data, int samples) {
    std::unique_lock lock(tx_mutex_);
    const auto generation = tx_generation_;
    const int volume = playback_volume_.load();
    int total = 0;
    while (total < samples && output_enabled_ && !thermal_muted_.load() &&
           generation == tx_generation_) {
        if (esp_timer_get_time() < playback_ready_us_) {
            // Only the playback task waits, not EnableOutput callers such as PlaySound.
            lock.unlock();
            vTaskDelay(1);
            lock.lock();
            continue;
        }
        const int frames = std::min(samples - total, kFramesPerBuffer);
        for (int i = 0; i < frames; ++i) {
            const auto pcm =
                static_cast<int16_t>(int32_t{data[total + i]} * volume * volume / 10000);
            tx_pcm_[kSlots * i] = pcm;
            tx_pcm_[kSlots * i + 1] = pcm;
        }
        const size_t bytes = frames * kSlots * sizeof(int16_t);
        size_t written = 0;
        const auto status =
            i2s_channel_write(tx_handle_, tx_pcm_.data(), bytes, &written, kIoTimeoutMs);
        total += written / (kSlots * sizeof(int16_t));
        if (status != ESP_OK || written != bytes) {
            break;
        }
        // Bound how long a normal output disable waits for the current I2S write.
        lock.unlock();
        lock.lock();
    }
    return total;
}

void DeskbotAudioCodec::ResetMicSelection() {
    selected_slot_ = mic_slot_ == MicSlot::kRight ? kRightPdmIndex : kLeftPdmIndex;
    probe_ = {};
    probe_frames_ = 0;
    candidate_slot_ = -1;
    candidate_windows_ = 0;
    discard_probe_window_ = true;
    slot_locked_ = false;
}

void DeskbotAudioCodec::ObserveMicFrame(const int16_t* frame) {
    // Adjacent deltas discriminate AC activity from either zero or nonzero DC.
    // Disregard a predominantly clipped slot and require sustained evidence.
    for (int slot = 0; slot < kSlots; ++slot) {
        auto& probe = probe_[slot];
        const int value = frame[slot];
        if (probe_frames_ != 0) {
            probe.ac_delta += std::abs(value - probe.previous);
        }
        probe.clipped += std::abs(value) >= 32000;
        probe.previous = value;
    }
    if (++probe_frames_ < kFramesPerBuffer) {
        return;
    }

    uint32_t activity[kSlots]{};
    for (int slot = 0; slot < kSlots; ++slot) {
        if (probe_[slot].clipped < kFramesPerBuffer / 4 &&
            probe_[slot].ac_delta >= 4 * (kFramesPerBuffer - 1)) {
            activity[slot] = probe_[slot].ac_delta;
        }
    }
    int winner = -1;
    if (!discard_probe_window_) {
        if (slot_locked_) {
            if (activity[selected_slot_] == 0 && activity[1 - selected_slot_] != 0) {
                winner = 1 - selected_slot_;
            }
        } else if (activity[0] > 2 * activity[1]) {
            winner = 0;
        } else if (activity[1] > 2 * activity[0]) {
            winner = 1;
        }
    }
    discard_probe_window_ = false;
    probe_ = {};
    probe_frames_ = 0;

    if (winner == -1) {
        candidate_slot_ = -1;
        candidate_windows_ = 0;
        return;
    }
    if (winner != candidate_slot_) {
        candidate_slot_ = winner;
        candidate_windows_ = 0;
    }
    if (++candidate_windows_ >= (slot_locked_ ? 6U : 3U)) {
        selected_slot_ = winner;
        slot_locked_ = true;
        candidate_slot_ = -1;
        candidate_windows_ = 0;
        ESP_LOGI(kTag, "Selected %s PDM slot", winner == kLeftPdmIndex ? "left" : "right");
    }
}

bool DeskbotAudioCodec::InputData(std::vector<int16_t>& data) {
    // The caller feeds fixed-size audio frames; never report stale or unfilled tails.
    if (data.empty() || data.size() > std::numeric_limits<int>::max()) {
        return false;
    }
    const auto samples = static_cast<int>(data.size());
    return Read(data.data(), samples) == samples;
}

int DeskbotAudioCodec::Read(int16_t* dest, int samples) {
    std::lock_guard lock(rx_mutex_);
    if (!input_enabled_) {
        return 0;
    }
    const float gain = capture_gain_.load();
    constexpr float kMinSample = std::numeric_limits<int16_t>::min();
    constexpr float kMaxSample = std::numeric_limits<int16_t>::max();
    int total = 0;
    while (total < samples) {
        const int frames = std::min(samples - total, kFramesPerBuffer);
        const size_t bytes = frames * kSlots * sizeof(int16_t);
        size_t received = 0;
        const auto status =
            i2s_channel_read(rx_handle_, rx_pcm_.data(), bytes, &received, kIoTimeoutMs);
        if (status != ESP_OK || received != bytes) {
            break;
        }
        for (int i = 0; i < frames; ++i) {
            const auto* frame = &rx_pcm_[kSlots * i];
            if (mic_slot_ == MicSlot::kAuto) {
                ObserveMicFrame(frame);
            }
            dest[total++] = static_cast<int16_t>(
                std::clamp(frame[selected_slot_] * gain, kMinSample, kMaxSample));
        }
    }
    return total;
}
