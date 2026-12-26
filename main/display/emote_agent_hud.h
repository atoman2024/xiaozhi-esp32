#pragma once

#include <cstdint>
#include <mutex>

#include "agent_status.h"
#include "gfx.h"

namespace emote {

class EmoteDisplay;

class EmoteAgentHud {
public:
    explicit EmoteAgentHud(EmoteDisplay* display);
    ~EmoteAgentHud();
    EmoteAgentHud(const EmoteAgentHud&) = delete;
    EmoteAgentHud& operator=(const EmoteAgentHud&) = delete;

    bool Update(const AgentStatus& status, bool visible);
    void Clear();
    void SetVisible(bool visible);
    bool IsVisible() const;

private:
    bool EnsureObjectsLocked();
    void RenderBackdropLocked(const AgentStatus& status);
    void ApplyObjectsLocked(const AgentStatus& status, bool visible);
    void SetVisibleLocked(bool visible);

    EmoteDisplay* display_ = nullptr;
    mutable std::mutex mutex_;
    gfx_obj_t* bg_obj_ = nullptr;
    gfx_obj_t* title_obj_ = nullptr;
    gfx_obj_t* pct_obj_ = nullptr;
    gfx_obj_t* task_obj_ = nullptr;
    gfx_obj_t* usage_obj_ = nullptr;
    gfx_obj_t* meta_obj_ = nullptr;
    lv_font_t* font_ = nullptr;
    uint16_t* canvas_ = nullptr;
    int canvas_w_ = 0;
    int canvas_h_ = 0;
    gfx_image_dsc_t canvas_dsc_{};
    bool visible_ = false;
};

}  // namespace emote
