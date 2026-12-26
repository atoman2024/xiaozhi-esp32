#ifndef CAMERA_H
#define CAMERA_H

#include <cstdint>
#include <expected>
#include <string>
#include <vector>

class Camera {
public:
    virtual ~Camera() = default;

    virtual void SetExplainUrl(const std::string& url, const std::string& token) = 0;
    // Opt in only when the board does not have other capture callers sharing camera state.
    virtual bool UseMcpVisionWorker() const { return false; }
    virtual bool Capture() = 0;
    virtual bool CaptureJpeg(std::vector<uint8_t>& out, uint16_t& width, uint16_t& height) {
        (void)out;
        (void)width;
        (void)height;
        return false;
    }
    virtual bool SetHMirror(bool enabled) = 0;
    virtual bool SetVFlip(bool enabled) = 0;
    virtual bool SetSwapBytes(bool enabled) { return false; }  // Optional, default no-op
    virtual std::expected<std::string, std::string> Explain(const std::string& question) = 0;
    virtual std::expected<std::string, std::string> Explain(const std::string& question,
                                                            const std::string& url,
                                                            const std::string& token) = 0;
};

#endif  // CAMERA_H
