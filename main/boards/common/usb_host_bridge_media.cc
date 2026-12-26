#include "usb_host_bridge.h"

#include <esp_heap_caps.h>
#include <mbedtls/base64.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

#include "application.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "camera.h"
#include "display.h"
#ifndef CONFIG_IDF_TARGET_ESP32
#include "jpg/jpeg_to_image.h"
#endif

namespace {

constexpr size_t kMaxUsbImageBytes = 65536;
constexpr size_t kCamRawChunkBytes = 540;  // 720 chars base64
constexpr size_t kCamB64BufBytes = 768;
constexpr size_t kAudioUlawBufBytes = 768;

int16_t MulawToPcm16(uint8_t u_val) {
    u_val = static_cast<uint8_t>(~u_val);
    const int sign = (u_val & 0x80) != 0;
    const int exponent = (u_val >> 4) & 0x07;
    const int mantissa = u_val & 0x0F;
    int sample = ((mantissa << 3) + 0x84) << exponent;
    sample -= 0x84;
    return static_cast<int16_t>(sign ? -sample : sample);
}

}  // namespace

void UsbHostBridge::HandleCameraSnap(int req_id) {
    auto* camera = Board::GetInstance().GetCamera();
    char hdr[160];
    if (camera == nullptr) {
        std::snprintf(hdr, sizeof(hdr),
                      "{\"type\":\"cam_end\",\"id\":%d,\"ok\":false,\"error\":\"no_camera\"}",
                      req_id);
        SendJsonLine(hdr);
        return;
    }
    std::vector<uint8_t> jpeg;
    uint16_t width = 0;
    uint16_t height = 0;
    if (!camera->CaptureJpeg(jpeg, width, height) || jpeg.empty()) {
        std::snprintf(hdr, sizeof(hdr),
                      "{\"type\":\"cam_end\",\"id\":%d,\"ok\":false,\"error\":\"capture_failed\"}",
                      req_id);
        SendJsonLine(hdr);
        return;
    }
    std::snprintf(hdr, sizeof(hdr),
                  "{\"type\":\"cam_begin\",\"id\":%d,\"size\":%u,\"width\":%u,\"height\":%u}",
                  req_id, static_cast<unsigned>(jpeg.size()), static_cast<unsigned>(width),
                  static_cast<unsigned>(height));
    if (!SendJsonLine(hdr)) {
        return;
    }

    std::vector<unsigned char> b64(kCamB64BufBytes);
    std::string chunk_line;
    chunk_line.reserve(kCamB64BufBytes + 64);
    size_t offset = 0;
    int seq = 0;
    while (offset < jpeg.size()) {
        const size_t n = std::min(kCamRawChunkBytes, jpeg.size() - offset);
        size_t b64_len = 0;
        if (mbedtls_base64_encode(b64.data(), b64.size(), &b64_len, jpeg.data() + offset, n) != 0) {
            break;
        }
        std::snprintf(hdr, sizeof(hdr), "{\"type\":\"cam_chunk\",\"id\":%d,\"seq\":%d,\"data\":\"",
                      req_id, seq++);
        chunk_line.clear();
        chunk_line.append(hdr);
        chunk_line.append(reinterpret_cast<const char*>(b64.data()), b64_len);
        chunk_line.append("\"}");
        if (!SendJsonLine(chunk_line)) {
            return;
        }
        offset += n;
    }
    std::snprintf(hdr, sizeof(hdr), "{\"type\":\"cam_end\",\"id\":%d,\"ok\":true}", req_id);
    SendJsonLine(hdr);
}

void UsbHostBridge::ResetImageUpload() {
    if (img_upload_buf_ != nullptr) {
        heap_caps_free(img_upload_buf_);
        img_upload_buf_ = nullptr;
    }
    img_upload_cap_ = 0;
    img_upload_len_ = 0;
    img_upload_duration_ms_ = 0;
}

void UsbHostBridge::HandleImageBegin(size_t expected_size, int duration_ms) {
    ResetImageUpload();
    if (expected_size == 0 || expected_size > kMaxUsbImageBytes) {
        SendAck(false, "image_size_invalid");
        return;
    }
    img_upload_buf_ =
        static_cast<uint8_t*>(heap_caps_malloc(expected_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (img_upload_buf_ == nullptr) {
        SendAck(false, "image_oom");
        return;
    }
    img_upload_cap_ = expected_size;
    img_upload_len_ = 0;
    img_upload_duration_ms_ = std::clamp(duration_ms, 0, 3'600'000);
    SendAck(true);
}

void UsbHostBridge::HandleImageChunk(const char* b64_data) {
    if (img_upload_buf_ == nullptr || b64_data == nullptr || b64_data[0] == '\0') {
        return;
    }
    const size_t b64_len = std::strlen(b64_data);
    size_t decoded_len = 0;
    const size_t avail = img_upload_cap_ - img_upload_len_;
    if (avail == 0) {
        return;
    }
    if (mbedtls_base64_decode(img_upload_buf_ + img_upload_len_, avail, &decoded_len,
                              reinterpret_cast<const unsigned char*>(b64_data), b64_len) == 0) {
        img_upload_len_ += decoded_len;
    }
}

void UsbHostBridge::HandleImageEnd() {
#ifndef CONFIG_IDF_TARGET_ESP32
    auto* display = Board::GetInstance().GetDisplay();
    if (img_upload_buf_ == nullptr || img_upload_len_ < 4 || display == nullptr ||
        display->width() <= 0 || display->height() <= 0) {
        ResetImageUpload();
        SendAck(false, "image_incomplete");
        return;
    }
    uint8_t* preview = nullptr;
    size_t size = 0;
    size_t width = 0;
    size_t height = 0;
    size_t stride = 0;
    const esp_err_t err =
        jpeg_to_image_fit(img_upload_buf_, img_upload_len_, display->width(), display->height(),
                          &preview, &size, &width, &height, &stride);
    const int duration_ms = img_upload_duration_ms_;
    ResetImageUpload();
    if (err != ESP_OK || preview == nullptr) {
        SendAck(false, "jpeg_decode_failed");
        return;
    }
    Application::GetInstance().Schedule(
        [this, preview, size, width, height, stride, duration_ms]() {
            auto* disp = Board::GetInstance().GetDisplay();
            if (disp && disp->SetPreviewRgb565(preview, size, static_cast<int>(width),
                                               static_cast<int>(height), static_cast<int>(stride),
                                               duration_ms)) {
                std::lock_guard<std::mutex> lock(mutex_);
                has_custom_image_ = (duration_ms == 0);
            } else {
                heap_caps_free(preview);
            }
        });
    SendAck(true);
#else
    ResetImageUpload();
    SendAck(false, "unsupported");
#endif
}

void UsbHostBridge::PlayNamedSound(const std::string& sound) {
    std::string_view ogg;
    if (sound == "success") {
        ogg = Lang::Sounds::OGG_SUCCESS;
    } else if (sound == "popup") {
        ogg = Lang::Sounds::OGG_POPUP;
    } else if (sound == "exclamation" || sound == "error") {
        ogg = Lang::Sounds::OGG_EXCLAMATION;
    } else if (sound == "vibration") {
        ogg = Lang::Sounds::OGG_VIBRATION;
    } else {
        return;
    }
    Application::GetInstance().Schedule([ogg]() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() == kDeviceStateIdle) {
            app.PlaySound(ogg);
        }
    });
}

void UsbHostBridge::HandleAudioChunk(const char* b64_data, int sample_rate) {
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() != kDeviceStateIdle || b64_data == nullptr || b64_data[0] == '\0') {
        return;
    }
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr || codec->output_sample_rate() <= 0) {
        return;
    }
    if (sample_rate < 8000 || sample_rate > 48000) {
        sample_rate = 16000;
    }

    const size_t b64_len = std::strlen(b64_data);
    std::vector<uint8_t> ulaw_buf(kAudioUlawBufBytes);
    size_t ulaw_len = 0;
    if (mbedtls_base64_decode(ulaw_buf.data(), ulaw_buf.size(), &ulaw_len,
                              reinterpret_cast<const unsigned char*>(b64_data), b64_len) != 0 ||
        ulaw_len == 0) {
        return;
    }

    const int out_rate = codec->output_sample_rate();
    std::vector<int16_t> pcm;
    if (sample_rate == out_rate) {
        pcm.resize(ulaw_len);
        for (size_t i = 0; i < ulaw_len; ++i) {
            pcm[i] = MulawToPcm16(ulaw_buf[i]);
        }
    } else {
        const size_t out_samples =
            (ulaw_len * static_cast<size_t>(out_rate) + static_cast<size_t>(sample_rate) - 1) /
            static_cast<size_t>(sample_rate);
        pcm.resize(out_samples);
        for (size_t i = 0; i < out_samples; ++i) {
            const uint64_t pos_fp =
                (static_cast<uint64_t>(i) * static_cast<uint64_t>(sample_rate) << 12) /
                static_cast<uint64_t>(out_rate);
            const size_t idx = static_cast<size_t>(pos_fp >> 12);
            const int32_t frac = static_cast<int32_t>(pos_fp & 0xFFF);
            const int32_t s0 = MulawToPcm16(ulaw_buf[std::min(idx, ulaw_len - 1)]);
            const int32_t s1 = MulawToPcm16(ulaw_buf[std::min(idx + 1, ulaw_len - 1)]);
            pcm[i] = static_cast<int16_t>((s0 * (4096 - frac) + s1 * frac) >> 12);
        }
    }
    app.GetAudioService().PushPcmToPlaybackQueue(std::move(pcm), true);
}
