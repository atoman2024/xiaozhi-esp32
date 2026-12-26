#pragma once

#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_timer.h>
#include <memory>
#include <mutex>
#include <string>
#include "display.h"
#include "expression_emote.h"
#include "gfx.h"
#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
#include "emote_agent_hud.h"
#endif

namespace emote {

// Flush progress, for a board that wants to notice a display which has stopped flushing.
// GetMicrosecondsSinceLastFlush returns -1 before the first flush, which is not the same
// answer as a large number.
uint32_t GetFlushCount();
int64_t GetMicrosecondsSinceLastFlush();

class EmoteDisplay : public Display {
public:
    using Display::SetPreviewImage;

    EmoteDisplay(esp_lcd_panel_handle_t panel, esp_lcd_panel_io_handle_t panel_io, int width,
                 int height);
    virtual ~EmoteDisplay();

    virtual bool SetEmotion(const char* emotion) override;
    virtual void SetStatus(const char* status) override;
    virtual void SetChatMessage(const char* role, const char* content) override;
    virtual void SetTheme(Theme* theme) override;
    virtual void ShowNotification(const char* notification, int duration_ms = 3000) override;
    virtual void UpdateStatusBar(bool update_all = false) override;
    virtual void SetPowerSaveMode(bool on) override;
    virtual void SetPreviewImage(const void* image);
    virtual bool SetPreviewRgb565(uint8_t* data, size_t size, int width, int height, int stride,
                                  int duration_ms = 4000) override;
#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
    virtual bool SetAgentStatus(const AgentStatus& status) override;
    virtual void ClearAgentStatus() override;
    virtual void SetAgentHudVisible(bool visible) override;
    virtual bool IsAgentHudVisible() const override;
#endif

    bool StopAnimDialog();
    virtual bool InsertAnimDialog(const char* emoji_name, uint32_t duration_ms) override;
    virtual bool MountAssets(const char* partition_label) override;
    virtual void UnmountAssets() override;
    virtual bool GetAssetData(const std::string& name, const uint8_t*& data, size_t& size) override;
    virtual void LoadAssets() override;

    void RefreshAll();

    // Get emote handle for internal use
    emote_handle_t GetEmoteHandle() const { return emote_handle_; }

private:
    virtual bool Lock(int timeout_ms = 0) override;
    virtual void Unlock() override;
    void ClearPreviewImage();

    emote_handle_t emote_handle_ = nullptr;
    esp_timer_handle_t preview_timer_ = nullptr;
    gfx_obj_t* preview_img_obj_ = nullptr;
    gfx_image_dsc_t preview_img_dsc_{};
    uint8_t* preview_img_buf_ = nullptr;
    std::mutex preview_mutex_;
    bool preview_active_ = false;
#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
    std::unique_ptr<EmoteAgentHud> agent_hud_;
#endif
};

}  // namespace emote
