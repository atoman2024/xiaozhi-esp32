#include "sdkconfig.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <img_converters.h>
#include <cstdio>
#include <cstring>
#include <utility>

#include "board.h"
#include "display.h"
#include "esp32_camera.h"
#include "esp_timer.h"
#include "jpg/image_to_jpeg.h"
#ifndef CONFIG_IDF_TARGET_ESP32
#include "jpg/jpeg_to_image.h"
#endif
#ifdef HAVE_LVGL
#include "lvgl_display.h"
#endif
#include "system_info.h"

#define TAG "Esp32Camera"

#if CONFIG_XIAOZHI_CAMERA_MIRROR_CONFIGURED
#if CONFIG_XIAOZHI_CAMERA_HMIRROR
static constexpr bool kConfiguredHMirror = true;
#else
static constexpr bool kConfiguredHMirror = false;
#endif
#if CONFIG_XIAOZHI_CAMERA_VFLIP
static constexpr bool kConfiguredVFlip = true;
#else
static constexpr bool kConfiguredVFlip = false;
#endif
#endif

Esp32Camera::Esp32Camera(const camera_config_t& config) : Esp32Camera(config, Options{}) {}

Esp32Camera::Esp32Camera(const camera_config_t& config, Options options)
    : options_(options), config_(config) {
#if CONFIG_XIAOZHI_CAMERA_MIRROR_CONFIGURED
    configured_hmirror_ = kConfiguredHMirror ? 1 : 0;
    configured_vflip_ = kConfiguredVFlip ? 1 : 0;
#endif
    if (!InitDriver(true)) {
        return;
    }

    streaming_on_ = true;
    if (options_.deinit_when_idle && options_.on_demand_jpeg) {
        DeinitDriver();
        ESP_LOGI(TAG, "Camera deinitialized while idle to prevent RF interference");
    }
}

bool Esp32Camera::InitDriver(bool probe) {
    if (driver_active_) {
        return true;
    }
    esp_err_t err = esp_camera_init(&config_);
    auto active_xclk = config_.xclk_freq_hz;
    if (probe && options_.ov3660_xclk_hz && options_.ov3660_xclk_hz != active_xclk) {
        auto sensor = err == ESP_OK ? esp_camera_sensor_get() : nullptr;
        if (err == ESP_ERR_CAMERA_NOT_DETECTED || (sensor && sensor->id.PID == OV3660_PID)) {
            auto alternate = config_;
            active_xclk = alternate.xclk_freq_hz = options_.ov3660_xclk_hz;
            err = esp_camera_reconfigure(&alternate);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_camera_init failed with error 0x%x", err);
        return false;
    }

    sensor_t* s = esp_camera_sensor_get();
    if (probe && options_.ov3660_xclk_hz &&
        (!s || (s->id.PID != OV2640_PID && s->id.PID != OV3660_PID) ||
         (s->id.PID == OV2640_PID && active_xclk != config_.xclk_freq_hz))) {
        ESP_LOGW(TAG, "Unsupported camera or sensor clock");
        esp_camera_deinit();
        return false;
    }
    config_.xclk_freq_hz = active_xclk;
    if (s) {
        if (s->id.PID == GC0308_PID) {
            s->set_hmirror(s, 0);  // Control camera mirror: 1 for mirror, 0 for normal
        }
        if (configured_hmirror_ >= 0) {
            s->set_hmirror(s, configured_hmirror_);
        }
        if (configured_vflip_ >= 0) {
            s->set_vflip(s, configured_vflip_);
        }
        if (probe) {
            ESP_LOGI(TAG, "Camera initialized: PID=0x%x format=%d XCLK=%d Hz", s->id.PID,
                     config_.pixel_format, active_xclk);
        }
    }
    driver_active_ = true;
    return true;
}

void Esp32Camera::DeinitDriver() {
    if (current_fb_) {
        esp_camera_fb_return(std::exchange(current_fb_, nullptr));
    }
    if (driver_active_) {
        esp_camera_deinit();
        driver_active_ = false;
    }
}

void Esp32Camera::ReleaseCapturedJpeg() {
    if (captured_jpeg_) {
        heap_caps_free(captured_jpeg_);
        captured_jpeg_ = nullptr;
    }
    captured_jpeg_len_ = 0;
    captured_width_ = 0;
    captured_height_ = 0;
}

Esp32Camera::~Esp32Camera() {
    ReleaseCapturedJpeg();
    if (streaming_on_) {
        if (encode_buf_) {
            heap_caps_free(encode_buf_);
            encode_buf_ = nullptr;
            encode_buf_size_ = 0;
        }
        DeinitDriver();
        streaming_on_ = false;
    }
}

void Esp32Camera::SetExplainUrl(const std::string& url, const std::string& token) {
    std::lock_guard lock(explain_config_mutex_);
    explain_url_ = url;
    explain_token_ = token;
}

bool Esp32Camera::CaptureFreshJpeg() {
    std::lock_guard<std::mutex> capture_lock(capture_mutex_);
    if (current_fb_) {
        esp_camera_fb_return(std::exchange(current_fb_, nullptr));
    }
    ReleaseCapturedJpeg();

    struct IdleDeinitGuard {
        Esp32Camera* self;
        bool active;
        ~IdleDeinitGuard() {
            if (active) {
                self->DeinitDriver();
            }
        }
    } idle_guard{this, options_.deinit_when_idle};

    const bool cold_start = options_.deinit_when_idle && !driver_active_;
    if (cold_start && !InitDriver(false)) {
        return false;
    }

    const int64_t requested = esp_timer_get_time();
    const int64_t min_settle_us = cold_start ? 250 * 1000 : 0;
    const int64_t frame_wait_us = cold_start ? 2500 * 1000 : 1500 * 1000;
    camera_fb_t* captured = nullptr;
    while (esp_timer_get_time() - requested < frame_wait_us) {
        if (!esp_camera_available_frames()) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        auto frame = esp_camera_fb_get();
        if (!frame) {
            break;
        }
        const auto started =
            static_cast<int64_t>(frame->timestamp.tv_sec) * 1000000 + frame->timestamp.tv_usec;
        if (started >= requested + min_settle_us && frame->format == PIXFORMAT_JPEG &&
            frame->width == 320 && frame->height == 240 && frame->buf && frame->len >= 4 &&
            frame->buf[0] == 0xff && frame->buf[1] == 0xd8 && frame->buf[frame->len - 2] == 0xff &&
            frame->buf[frame->len - 1] == 0xd9) {
            captured = frame;
            break;
        }
        esp_camera_fb_return(frame);
    }
    if (!captured) {
        ESP_LOGW(TAG, "Camera did not provide a fresh QVGA JPEG");
        return false;
    }

    const uint8_t* preview_buf = captured->buf;
    size_t preview_len = captured->len;
    if (options_.deinit_when_idle) {
        auto* copy = static_cast<uint8_t*>(
            heap_caps_malloc(captured->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!copy) {
            copy = static_cast<uint8_t*>(heap_caps_malloc(captured->len, MALLOC_CAP_8BIT));
        }
        if (!copy) {
            esp_camera_fb_return(captured);
            ESP_LOGE(TAG, "Failed to allocate %zu bytes for captured JPEG", captured->len);
            return false;
        }
        std::memcpy(copy, captured->buf, captured->len);
        captured_jpeg_ = copy;
        captured_jpeg_len_ = captured->len;
        captured_width_ = captured->width;
        captured_height_ = captured->height;
        esp_camera_fb_return(captured);
        DeinitDriver();
        idle_guard.active = false;
        preview_buf = captured_jpeg_;
        preview_len = captured_jpeg_len_;
    } else {
        current_fb_ = captured;
    }

#ifndef CONFIG_IDF_TARGET_ESP32
    auto display = Board::GetInstance().GetDisplay();
    uint8_t* preview = nullptr;
    size_t size = 0, width = 0, height = 0, stride = 0;
    if (display && display->width() > 0 && display->height() > 0 &&
        jpeg_to_image_fit(preview_buf, preview_len, display->width(), display->height(), &preview,
                          &size, &width, &height, &stride) == ESP_OK) {
#ifdef HAVE_LVGL
        display->SetPreviewImage(std::make_unique<LvglAllocatedImage>(
            preview, size, width, height, stride, LV_COLOR_FORMAT_RGB565));
#else
        if (!display->SetPreviewRgb565(preview, size, static_cast<int>(width),
                                       static_cast<int>(height), static_cast<int>(stride), 4000)) {
            heap_caps_free(preview);
        }
#endif
    }
#endif
    (void)preview_buf;
    (void)preview_len;
    return true;
}

bool Esp32Camera::CaptureJpeg(std::vector<uint8_t>& out, uint16_t& width, uint16_t& height) {
    std::lock_guard<std::mutex> capture_lock(capture_mutex_);
    out.clear();
    width = 0;
    height = 0;
    if (!streaming_on_) {
        return false;
    }

    struct IdleDeinitGuard {
        Esp32Camera* self;
        bool active;
        ~IdleDeinitGuard() {
            if (active) {
                self->DeinitDriver();
            }
        }
    } idle_guard{this, options_.deinit_when_idle};

    const bool cold_start = options_.deinit_when_idle && !driver_active_;
    if (cold_start && !InitDriver(false)) {
        return false;
    }

    const int64_t requested = esp_timer_get_time();
    const int64_t min_settle_us = cold_start ? 250 * 1000 : 0;
    const int64_t frame_wait_us = cold_start ? 2500 * 1000 : 1500 * 1000;
    camera_fb_t* captured = nullptr;
    while (esp_timer_get_time() - requested < frame_wait_us) {
        if (!esp_camera_available_frames()) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        auto frame = esp_camera_fb_get();
        if (!frame) {
            break;
        }
        const auto started =
            static_cast<int64_t>(frame->timestamp.tv_sec) * 1000000 + frame->timestamp.tv_usec;
        if (started >= requested + min_settle_us && frame->format == PIXFORMAT_JPEG && frame->buf &&
            frame->len >= 4 && frame->buf[0] == 0xff && frame->buf[1] == 0xd8 &&
            frame->buf[frame->len - 2] == 0xff && frame->buf[frame->len - 1] == 0xd9) {
            captured = frame;
            break;
        }
        esp_camera_fb_return(frame);
    }
    if (!captured) {
        ESP_LOGW(TAG, "CaptureJpeg: no fresh JPEG frame available");
        return false;
    }

    out.assign(captured->buf, captured->buf + captured->len);
    width = captured->width;
    height = captured->height;
    esp_camera_fb_return(captured);
    if (options_.deinit_when_idle) {
        DeinitDriver();
        idle_guard.active = false;
    }
    return true;
}

bool Esp32Camera::Capture() {
    if (encoder_thread_.joinable()) {
        encoder_thread_.join();
    }

    if (!streaming_on_) {
        return false;
    }
    if (options_.on_demand_jpeg) {
        return CaptureFreshJpeg();
    }

    // Get the latest frame, discard old frames for real-time performance
    for (int i = 0; i < 2; i++) {
        if (current_fb_) {
            esp_camera_fb_return(current_fb_);
        }
        current_fb_ = esp_camera_fb_get();
        if (!current_fb_) {
            ESP_LOGE(TAG, "Camera capture failed");
            return false;
        }
    }

    // Prepare encode buffer for RGB565 format (with optional byte swapping)
    if (current_fb_->format == PIXFORMAT_RGB565) {
        size_t pixel_count = current_fb_->width * current_fb_->height;
        size_t data_size = pixel_count * 2;

        // Allocate or reallocate encode buffer if needed
        if (encode_buf_size_ < data_size) {
            if (encode_buf_) {
                heap_caps_free(encode_buf_);
            }
            encode_buf_ =
                (uint8_t*)heap_caps_malloc(data_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (encode_buf_ == nullptr) {
                ESP_LOGE(TAG, "Failed to allocate memory for encode buffer");
                encode_buf_size_ = 0;
                return false;
            }
            encode_buf_size_ = data_size;
        }

        // Copy data to encode buffer with optional byte swapping
        uint16_t* src = (uint16_t*)current_fb_->buf;
        uint16_t* dst = (uint16_t*)encode_buf_;
        if (swap_bytes_enabled_) {
            for (size_t i = 0; i < pixel_count; i++) {
                dst[i] = __builtin_bswap16(src[i]);
            }
        } else {
            memcpy(encode_buf_, current_fb_->buf, data_size);
        }

#ifdef HAVE_LVGL
        // Allocate separate buffer for preview display
        uint8_t* preview_data =
            (uint8_t*)heap_caps_malloc(data_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (preview_data != nullptr) {
            memcpy(preview_data, encode_buf_, data_size);
            auto display = Board::GetInstance().GetDisplay();
            if (display != nullptr) {
                display->SetPreviewImage(std::make_unique<LvglAllocatedImage>(
                    preview_data, data_size, current_fb_->width, current_fb_->height,
                    current_fb_->width * 2, LV_COLOR_FORMAT_RGB565));
            } else {
                heap_caps_free(preview_data);
            }
        }
#endif
    } else if (current_fb_->format == PIXFORMAT_JPEG) {
        // JPEG format preview usually requires decoding, skip preview display for now, just log
        ESP_LOGW(TAG, "JPEG capture success, len=%zu, but not supported for preview",
                 current_fb_->len);
    }

    ESP_LOGI(TAG, "Captured frame: %dx%d, len=%zu, format=%d", current_fb_->width,
             current_fb_->height, current_fb_->len, current_fb_->format);

    return true;
}

bool Esp32Camera::SetHMirror(bool enabled) {
    configured_hmirror_ = enabled ? 1 : 0;
    if (!driver_active_) {
        return streaming_on_ && options_.deinit_when_idle;
    }
    sensor_t* s = esp_camera_sensor_get();
    if (!s) {
        return false;
    }
    s->set_hmirror(s, configured_hmirror_);
    return true;
}

bool Esp32Camera::SetVFlip(bool enabled) {
    configured_vflip_ = enabled ? 1 : 0;
    if (!driver_active_) {
        return streaming_on_ && options_.deinit_when_idle;
    }
    sensor_t* s = esp_camera_sensor_get();
    if (!s) {
        return false;
    }
    s->set_vflip(s, configured_vflip_);
    return true;
}

bool Esp32Camera::SetSwapBytes(bool enabled) {
    swap_bytes_enabled_ = enabled;
    return true;
}

std::expected<std::string, std::string> Esp32Camera::Explain(const std::string& question) {
    std::string url, token;
    {
        std::lock_guard lock(explain_config_mutex_);
        url = explain_url_;
        token = explain_token_;
    }
    return Explain(question, url, token);
}

std::expected<std::string, std::string> Esp32Camera::Explain(const std::string& question,
                                                             const std::string& url,
                                                             const std::string& token) {
    std::unique_ptr<uint8_t, decltype(&heap_caps_free)> owned_jpeg(nullptr, heap_caps_free);
    size_t owned_jpeg_len = 0;
    uint16_t owned_width = 0;
    uint16_t owned_height = 0;
    // The single-flight JPEG path returns its frame even on early HTTP errors; legacy callers
    // retain their frame and can explain it again.
    std::unique_ptr<camera_fb_t, decltype(&esp_camera_fb_return)> borrowed_frame(
        nullptr, esp_camera_fb_return);
    camera_fb_t* frame = nullptr;
    {
        std::lock_guard<std::mutex> capture_lock(capture_mutex_);
        if (options_.on_demand_jpeg) {
            owned_jpeg.reset(std::exchange(captured_jpeg_, nullptr));
            if (owned_jpeg) {
                owned_jpeg_len = std::exchange(captured_jpeg_len_, 0);
                owned_width = std::exchange(captured_width_, 0);
                owned_height = std::exchange(captured_height_, 0);
            }
            borrowed_frame.reset(std::exchange(current_fb_, nullptr));
        }
        frame = borrowed_frame ? borrowed_frame.get() : current_fb_;
    }
    if (url.empty()) {
        return std::unexpected("Image explain URL or token is not set");
    }

    if (!owned_jpeg && frame == nullptr) {
        return std::unexpected("No camera frame captured");
    }
    if (options_.on_demand_jpeg &&
        (question.size() > 1024 || url.size() > 2048 || token.size() > 2048)) {
        return std::unexpected("Vision request exceeds size limit");
    }

    // Encode synchronously and take ownership of the whole JPEG buffer. The
    // multipart body is streamed with an explicit Content-Length instead of
    // being assembled into one std::string: the server (ALB) rejects chunked
    // uploads, and a std::string that fails to grow aborts the firmware because
    // C++ exceptions are disabled.
    const uint16_t w = owned_jpeg ? owned_width : frame->width;
    const uint16_t h = owned_jpeg ? owned_height : frame->height;
    v4l2_pix_fmt_t enc_fmt = V4L2_PIX_FMT_JPEG;
    uint8_t* jpeg_src_buf = owned_jpeg ? owned_jpeg.get() : frame->buf;
    size_t jpeg_src_len = owned_jpeg ? owned_jpeg_len : frame->len;
    if (!owned_jpeg) {
        switch (frame->format) {
            case PIXFORMAT_RGB565:
                enc_fmt = V4L2_PIX_FMT_RGB565;
                break;
            case PIXFORMAT_YUV422:
                enc_fmt = V4L2_PIX_FMT_YUYV;  // YUV422 is actually YUYV format
                break;
            case PIXFORMAT_YUV420:
                enc_fmt = V4L2_PIX_FMT_YUV420;
                break;
            case PIXFORMAT_GRAYSCALE:
                enc_fmt = V4L2_PIX_FMT_GREY;
                break;
            case PIXFORMAT_JPEG:
                enc_fmt = V4L2_PIX_FMT_JPEG;
                break;
            case PIXFORMAT_RGB888:
                enc_fmt = V4L2_PIX_FMT_RGB24;
                break;
            default:
                ESP_LOGE(TAG, "Unsupported pixel format: %d", frame->format);
                return std::unexpected("Unsupported pixel format");
        }
        if (frame->format == PIXFORMAT_RGB565 && encode_buf_ != nullptr) {
            jpeg_src_buf = encode_buf_;
            jpeg_src_len = static_cast<size_t>(w) * h * 2;
        }
    }

    const int64_t start_time = esp_timer_get_time();
    uint8_t* jpeg_data = nullptr;
    size_t jpeg_size = jpeg_src_len;
    if (!owned_jpeg && !borrowed_frame) {
        bool ok =
            image_to_jpeg(jpeg_src_buf, jpeg_src_len, w, h, enc_fmt, 80, &jpeg_data, &jpeg_size);
        ESP_LOGI(TAG, "JPEG encoding time: %ld ms",
                 static_cast<long>((esp_timer_get_time() - start_time) / 1000));
        if (!ok || jpeg_data == nullptr || jpeg_size == 0) {
            free(jpeg_data);
            ESP_LOGE(TAG, "JPEG encoder failed or produced empty output");
            return std::unexpected("Failed to encode image to JPEG");
        }
    }

    const std::string boundary = "----ESP32_CAMERA_BOUNDARY";
    std::string head;
    head += "--" + boundary + "\r\n";
    head += "Content-Disposition: form-data; name=\"question\"\r\n\r\n";
    head += question + "\r\n";
    head += "--" + boundary + "\r\n";
    head += "Content-Disposition: form-data; name=\"file\"; filename=\"camera.jpg\"\r\n";
    head += "Content-Type: image/jpeg\r\n\r\n";
    const std::string tail = "\r\n--" + boundary + "--\r\n";

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(3);
    constexpr int kIoTimeoutMs = 8000;
    auto timed_out = [&]() {
        return options_.on_demand_jpeg &&
               esp_timer_get_time() - start_time >= kIoTimeoutMs * 1000LL;
    };
    if (options_.on_demand_jpeg) {
        http->SetTimeout(kIoTimeoutMs);
    }
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    http->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());
    if (!token.empty()) {
        http->SetHeader("Authorization", "Bearer " + token);
    }
    http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
    // An explicit Content-Length makes Http::Write() send raw bytes instead of
    // chunk framing, so only the JPEG is buffered.
    http->SetHeader("Content-Length", std::to_string(head.size() + jpeg_size + tail.size()));
    if (auto opened = http->Open("POST", url); !opened) {
        if (jpeg_data) {
            free(jpeg_data);
        }
        ESP_LOGE(TAG, "Failed to upload photo: %s", opened.error().ToString().c_str());
        http->Close();
        return std::unexpected("Failed to upload photo");
    }

    auto write_all = [&http, &timed_out](const void* data, size_t size) -> bool {
        const char* ptr = static_cast<const char*>(data);
        while (size > 0) {
            if (timed_out()) {
                return false;
            }
            auto written = http->Write(ptr, size);
            if (!written || *written <= 0 || static_cast<size_t>(*written) > size) {
                return false;
            }
            ptr += *written;
            size -= static_cast<size_t>(*written);
        }
        return true;
    };

    bool uploaded = write_all(head.data(), head.size()) &&
                    write_all(jpeg_data ? jpeg_data : jpeg_src_buf, jpeg_size) &&
                    write_all(tail.data(), tail.size());
    if (jpeg_data) {
        free(jpeg_data);
    }
    owned_jpeg.reset();
    borrowed_frame.reset();  // Return the frame before the backend generates its answer.
    if (!uploaded || timed_out()) {
        ESP_LOGE(TAG, "Failed to upload photo body");
        http->Close();
        return std::unexpected("Failed to upload photo");
    }
    ESP_LOGI(TAG, "Explain upload done: jpeg=%u bytes, content-length=%u", (unsigned)jpeg_size,
             (unsigned)(head.size() + jpeg_size + tail.size()));

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        http->Close();
        return std::unexpected("Failed to upload photo");
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to upload photo, status code: %d", *status_code);
        http->Close();
        return std::unexpected("Failed to upload photo");
    }

    std::string result;
    if (options_.on_demand_jpeg) {
        constexpr size_t kMaxAnswer = 4096;
        char buffer[512];
        do {
            auto received = http->Read(buffer, sizeof(buffer));
            if (!received || *received < 0 || static_cast<size_t>(*received) > sizeof(buffer) ||
                result.size() + *received > kMaxAnswer || timed_out()) {
                http->Close();
                return std::unexpected("Failed to read bounded vision response");
            }
            if (*received == 0) {
                break;
            }
            result.append(buffer, *received);
        } while (true);
    } else {
        result = http->ReadAll();
    }
    http->Close();

    ESP_LOGI(TAG, "Vision reply: %u bytes for %ux%u image", (unsigned)result.size(), w, h);
    return result;
}
