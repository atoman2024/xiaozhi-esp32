#pragma once
#include "sdkconfig.h"

#include <mutex>
#include <thread>
#include <vector>

#include "camera.h"
#include "esp_camera.h"

class Esp32Camera : public Camera {
public:
    struct Options {
        int ov3660_xclk_hz = 0;  // Optional alternate clock; restricts probing to OV2640/OV3660.
        bool on_demand_jpeg =
            false;  // Only for boards that do not share the camera with other callers.
        bool deinit_when_idle =
            false;  // Deinitialize the driver between on-demand captures to avoid RF interference.
    };

private:
    Options options_;
    camera_config_t config_ = {};
    bool streaming_on_ = false;
    bool driver_active_ = false;
    bool swap_bytes_enabled_ = true;  // Swap pixel byte order for RGB565, enabled by default
    int8_t configured_hmirror_ = -1;
    int8_t configured_vflip_ = -1;
    std::mutex capture_mutex_;
    std::mutex explain_config_mutex_;
    std::string explain_url_;
    std::string explain_token_;
    std::thread encoder_thread_;
    camera_fb_t* current_fb_ = nullptr;
    uint8_t* captured_jpeg_ = nullptr;
    size_t captured_jpeg_len_ = 0;
    uint16_t captured_width_ = 0;
    uint16_t captured_height_ = 0;
    uint8_t* encode_buf_ = nullptr;  // Buffer for JPEG encoding (with optional byte swap)
    size_t encode_buf_size_ = 0;
    bool InitDriver(bool probe);
    void DeinitDriver();
    void ReleaseCapturedJpeg();
    bool CaptureFreshJpeg();

public:
    Esp32Camera(const camera_config_t& config);
    Esp32Camera(const camera_config_t& config, Options options);
    ~Esp32Camera();

    bool IsInitialized() const { return streaming_on_; }
    bool UseMcpVisionWorker() const override { return options_.on_demand_jpeg; }
    virtual void SetExplainUrl(const std::string& url, const std::string& token) override;
    virtual bool Capture() override;
    bool CaptureJpeg(std::vector<uint8_t>& out, uint16_t& width, uint16_t& height) override;
    virtual bool SetHMirror(bool enabled) override;
    virtual bool SetVFlip(bool enabled) override;
    virtual bool SetSwapBytes(bool enabled) override;
    virtual std::expected<std::string, std::string> Explain(const std::string& question) override;
    std::expected<std::string, std::string> Explain(const std::string& question,
                                                    const std::string& url,
                                                    const std::string& token) override;
};
