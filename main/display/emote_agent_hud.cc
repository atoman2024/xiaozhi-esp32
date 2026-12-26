#include "emote_agent_hud.h"

#include <esp_heap_caps.h>
#include <esp_log.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>

#include "emote_display.h"
#include "expression_emote.h"

namespace emote {

namespace {

constexpr char kTag[] = "EmoteAgentHud";

std::string FormatTokens(int64_t count) {
    char buf[24];
    if (count >= 1'000'000) {
        std::snprintf(buf, sizeof(buf), "%.2fM", static_cast<double>(count) / 1'000'000.0);
    } else if (count >= 100'000) {
        std::snprintf(buf, sizeof(buf), "%.0fK", static_cast<double>(count) / 1'000.0);
    } else if (count >= 1'000) {
        std::snprintf(buf, sizeof(buf), "%.1fK", static_cast<double>(count) / 1'000.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(count));
    }
    return std::string(buf);
}

std::string StatusLabel(std::string_view status) {
    if (status == "running" || status == "working") {
        return "Running";
    }
    if (status == "thinking") {
        return "Thinking";
    }
    if (status == "waiting" || status == "paused") {
        return "Waiting";
    }
    if (status == "done" || status == "completed" || status == "success") {
        return "Done";
    }
    if (status == "error" || status == "failed") {
        return "Error";
    }
    if (status == "idle") {
        return "Idle";
    }
    return std::string(status);
}

uint32_t StatusAccentHex(std::string_view status) {
    if (status == "done" || status == "completed" || status == "success") {
        return 0x34D399;  // emerald
    }
    if (status == "waiting" || status == "paused") {
        return 0xFBBF24;  // amber
    }
    if (status == "error" || status == "failed") {
        return 0xF87171;  // coral red
    }
    if (status == "idle") {
        return 0x94A3B8;  // slate
    }
    return 0x38BDF8;  // bright cyan
}

std::string BuildUsageLine(const AgentStatus& s) {
    if (!s.usage.empty()) {
        return s.usage;
    }
    int64_t total = s.tokens;
    if (total < 0 && (s.tokens_in >= 0 || s.tokens_out >= 0)) {
        total = std::max<int64_t>(0, s.tokens_in) + std::max<int64_t>(0, s.tokens_out);
    }
    if (total >= 0 && s.tokens_limit > 0) {
        const int pct = static_cast<int>(std::clamp<int64_t>(total * 100 / s.tokens_limit, 0, 100));
        return "Usage " + FormatTokens(total) + " / " + FormatTokens(s.tokens_limit) + " (" +
               std::to_string(pct) + "%)";
    }
    if (s.tokens_in >= 0 && s.tokens_out >= 0) {
        return "In " + FormatTokens(s.tokens_in) + "  Out " + FormatTokens(s.tokens_out);
    }
    if (total >= 0) {
        return "Used " + FormatTokens(total) + " tok";
    }
    return "USB Ready";
}

std::string BuildMetaLine(const AgentStatus& s) {
    if (!s.detail.empty()) {
        return s.detail;
    }
    std::string out;
    auto append = [&out](const std::string& part) {
        if (part.empty()) {
            return;
        }
        if (!out.empty()) {
            out += " · ";
        }
        out += part;
    };
    if (!s.step.empty()) {
        append("Step " + s.step);
    }
    if (!s.cost.empty()) {
        append(s.cost);
    }
    if (!s.elapsed.empty()) {
        append(s.elapsed);
    }
    if (out.empty() && s.tokens_in >= 0 && s.tokens_out >= 0 && s.tokens_limit > 0) {
        append("↑" + FormatTokens(s.tokens_in) + " ↓" + FormatTokens(s.tokens_out));
    }
    return out;
}

uint16_t HexToSwappedRgb565(uint32_t hex) {
    return gfx_color_to_native_u16(gfx_color_hex(hex), true);
}

void FillRect(uint16_t* buf, int w, int h, int x0, int y0, int rw, int rh, uint16_t color) {
    const int x1 = std::max(0, x0);
    const int y1 = std::max(0, y0);
    const int x2 = std::min(w, x0 + rw);
    const int y2 = std::min(h, y0 + rh);
    for (int y = y1; y < y2; ++y) {
        uint16_t* row = buf + y * w;
        for (int x = x1; x < x2; ++x) {
            row[x] = color;
        }
    }
}

void FillRoundedRect(uint16_t* buf, int w, int h, int x0, int y0, int rw, int rh, int radius,
                     uint16_t color) {
    if (rw <= 0 || rh <= 0) {
        return;
    }
    const int r = std::min(radius, std::min(rw / 2, rh / 2));
    const int x1 = std::max(0, x0);
    const int y1 = std::max(0, y0);
    const int x2 = std::min(w, x0 + rw);
    const int y2 = std::min(h, y0 + rh);
    const int r2 = r * r;
    for (int y = y1; y < y2; ++y) {
        const int ly = y - y0;
        int dy = 0;
        if (ly < r) {
            dy = r - ly;
        } else if (ly >= rh - r) {
            dy = ly - (rh - r - 1);
        }
        uint16_t* row = buf + y * w;
        for (int x = x1; x < x2; ++x) {
            if (dy != 0) {
                const int lx = x - x0;
                int dx = 0;
                if (lx < r) {
                    dx = r - lx;
                } else if (lx >= rw - r) {
                    dx = lx - (rw - r - 1);
                }
                if (dx != 0 && dx * dx + dy * dy > r2) {
                    continue;
                }
            }
            row[x] = color;
        }
    }
}

void FillCircle(uint16_t* buf, int w, int h, int cx, int cy, int r, uint16_t color) {
    const int r2 = r * r;
    for (int y = std::max(0, cy - r); y <= std::min(h - 1, cy + r); ++y) {
        const int dy = y - cy;
        uint16_t* row = buf + y * w;
        for (int x = std::max(0, cx - r); x <= std::min(w - 1, cx + r); ++x) {
            const int dx = x - cx;
            if (dx * dx + dy * dy <= r2) {
                row[x] = color;
            }
        }
    }
}

}  // namespace

EmoteAgentHud::EmoteAgentHud(EmoteDisplay* display) : display_(display) {}

EmoteAgentHud::~EmoteAgentHud() {
    std::lock_guard lock(mutex_);
    SetVisibleLocked(false);
    if (font_) {
        gfx_font_lv_delete(font_);
        font_ = nullptr;
    }
    if (canvas_) {
        heap_caps_free(canvas_);
        canvas_ = nullptr;
    }
}

bool EmoteAgentHud::EnsureObjectsLocked() {
    if (display_ == nullptr || display_->width() < 160 || display_->height() < 160) {
        return false;
    }
    emote_handle_t handle = display_->GetEmoteHandle();
    if (handle == nullptr) {
        return false;
    }
    if (canvas_ == nullptr) {
        canvas_w_ = display_->width();
        canvas_h_ = display_->height();
        const size_t bytes = static_cast<size_t>(canvas_w_) * canvas_h_ * sizeof(uint16_t);
        canvas_ =
            static_cast<uint16_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (canvas_ == nullptr) {
            ESP_LOGE(kTag, "Failed to allocate %u-byte HUD canvas", static_cast<unsigned>(bytes));
            return false;
        }
    }
    if (font_ == nullptr) {
        const uint8_t* font_data = nullptr;
        size_t font_size = 0;
        if (display_->GetAssetData("font_puhui_common_20_4.bin", font_data, font_size) &&
            font_data != nullptr && font_size > 0) {
            font_ = gfx_font_lv_load_from_binary(const_cast<uint8_t*>(font_data));
        }
    }
    if (bg_obj_ != nullptr) {
        return true;
    }

    bg_obj_ = emote_create_obj_by_type(handle, EMOTE_OBJ_TYPE_IMAGE, "agent_bg");
    title_obj_ = emote_create_obj_by_type(handle, EMOTE_OBJ_TYPE_LABEL, "agent_title");
    pct_obj_ = emote_create_obj_by_type(handle, EMOTE_OBJ_TYPE_LABEL, "agent_pct");
    task_obj_ = emote_create_obj_by_type(handle, EMOTE_OBJ_TYPE_LABEL, "agent_task");
    usage_obj_ = emote_create_obj_by_type(handle, EMOTE_OBJ_TYPE_LABEL, "agent_usage");
    meta_obj_ = emote_create_obj_by_type(handle, EMOTE_OBJ_TYPE_LABEL, "agent_meta");
    if (!bg_obj_ || !title_obj_ || !pct_obj_ || !task_obj_ || !usage_obj_ || !meta_obj_) {
        ESP_LOGE(kTag, "Failed to create Agent HUD objects");
        return false;
    }

    const int pad_x = 18;
    const int inner_w = canvas_w_ - pad_x * 2;
    const int pct_w = 56;
    const int title_w = std::max(80, inner_w - pct_w - 18);
    const int y_header = 16;
    const int y_task = 56;
    const int y_usage = std::min(canvas_h_ - 88, 152);
    const int y_meta = std::min(canvas_h_ - 42, 198);

    emote_lock(handle);
    gfx_obj_align(bg_obj_, GFX_ALIGN_TOP_LEFT, 0, 0);
    gfx_obj_set_size(bg_obj_, static_cast<uint16_t>(canvas_w_), static_cast<uint16_t>(canvas_h_));

    auto configure_label = [this](gfx_obj_t* obj, int x, int y, int w, int h,
                                  gfx_text_align_t align, gfx_label_long_mode_t long_mode,
                                  uint32_t color_hex) {
        gfx_obj_align(obj, GFX_ALIGN_TOP_LEFT, x, y);
        gfx_obj_set_size(obj, static_cast<uint16_t>(w), static_cast<uint16_t>(h));
        gfx_label_set_text_align(obj, align);
        gfx_label_set_long_mode(obj, long_mode);
        gfx_label_set_bg_enable(obj, false);
        gfx_label_set_color(obj, GFX_COLOR_HEX(color_hex));
        if (font_ != nullptr) {
            gfx_label_set_font(obj, font_);
        }
        gfx_obj_set_visible(obj, false);
    };

    configure_label(title_obj_, pad_x + 18, y_header, title_w, 28, GFX_TEXT_ALIGN_LEFT,
                    GFX_LABEL_LONG_CLIP, 0xF8FAFC);
    configure_label(pct_obj_, canvas_w_ - pad_x - pct_w, y_header, pct_w, 28, GFX_TEXT_ALIGN_RIGHT,
                    GFX_LABEL_LONG_CLIP, 0x38BDF8);
    configure_label(task_obj_, pad_x, y_task, inner_w, 56, GFX_TEXT_ALIGN_LEFT, GFX_LABEL_LONG_WRAP,
                    0xE2E8F0);
    gfx_label_set_line_spacing(task_obj_, 2);
    configure_label(usage_obj_, pad_x, y_usage, inner_w, 28, GFX_TEXT_ALIGN_LEFT,
                    GFX_LABEL_LONG_SCROLL, 0xCBD5E1);
    configure_label(meta_obj_, pad_x, y_meta, inner_w, 28, GFX_TEXT_ALIGN_LEFT,
                    GFX_LABEL_LONG_SCROLL, 0x94A3B8);
    gfx_obj_set_visible(bg_obj_, false);
    emote_unlock(handle);
    return true;
}

void EmoteAgentHud::RenderBackdropLocked(const AgentStatus& status) {
    const uint16_t outer_bg = HexToSwappedRgb565(0x0B1120);
    const uint16_t border = HexToSwappedRgb565(0x263859);
    const uint16_t card_bg = HexToSwappedRgb565(0x111C33);
    const uint16_t divider = HexToSwappedRgb565(0x233554);
    const uint16_t track_bg = HexToSwappedRgb565(0x1E293B);
    const uint16_t track_edge = HexToSwappedRgb565(0x334155);
    const uint32_t accent_hex = StatusAccentHex(status.status);
    const uint16_t accent = HexToSwappedRgb565(accent_hex);

    const int pad_x = 18;
    const int bar_w = canvas_w_ - pad_x * 2;
    const int y_bar = std::min(canvas_h_ - 122, 118);
    const int y_div2 = y_bar + 26;
    const int y_quota = std::min(canvas_h_ - 57, 183);

    FillRect(canvas_, canvas_w_, canvas_h_, 0, 0, canvas_w_, canvas_h_, outer_bg);
    FillRoundedRect(canvas_, canvas_w_, canvas_h_, 8, 8, canvas_w_ - 16, canvas_h_ - 16, 12,
                    border);
    FillRoundedRect(canvas_, canvas_w_, canvas_h_, 9, 9, canvas_w_ - 18, canvas_h_ - 18, 11,
                    card_bg);

    // Status dot in header
    FillCircle(canvas_, canvas_w_, canvas_h_, pad_x + 6, 29, 5, accent);

    // Dividers
    FillRect(canvas_, canvas_w_, canvas_h_, pad_x, 48, bar_w, 1, divider);
    FillRect(canvas_, canvas_w_, canvas_h_, pad_x, y_div2, bar_w, 1, divider);

    // Task progress bar
    FillRoundedRect(canvas_, canvas_w_, canvas_h_, pad_x, y_bar, bar_w, 14, 7, track_edge);
    FillRoundedRect(canvas_, canvas_w_, canvas_h_, pad_x + 1, y_bar + 1, bar_w - 2, 12, 6,
                    track_bg);
    if (status.progress >= 0) {
        const int pct = std::clamp(status.progress, 0, 100);
        const int fill_w = (bar_w - 4) * pct / 100;
        if (fill_w > 0) {
            FillRoundedRect(canvas_, canvas_w_, canvas_h_, pad_x + 2, y_bar + 2,
                            std::max(fill_w, 10), 10, 5, accent);
        }
    }

    // Token quota bar when tokens_limit > 0
    int64_t total_tokens = status.tokens;
    if (total_tokens < 0 && (status.tokens_in >= 0 || status.tokens_out >= 0)) {
        total_tokens =
            std::max<int64_t>(0, status.tokens_in) + std::max<int64_t>(0, status.tokens_out);
    }
    if (total_tokens >= 0 && status.tokens_limit > 0) {
        const int quota_pct =
            static_cast<int>(std::clamp<int64_t>(total_tokens * 100 / status.tokens_limit, 0, 100));
        uint32_t quota_hex = 0x34D399;
        if (quota_pct >= 85) {
            quota_hex = 0xF87171;
        } else if (quota_pct >= 65) {
            quota_hex = 0xFBBF24;
        }
        FillRoundedRect(canvas_, canvas_w_, canvas_h_, pad_x, y_quota, bar_w, 8, 4, track_bg);
        const int fill_w = (bar_w - 2) * quota_pct / 100;
        if (fill_w > 0) {
            FillRoundedRect(canvas_, canvas_w_, canvas_h_, pad_x + 1, y_quota + 1,
                            std::max(fill_w, 6), 6, 3, HexToSwappedRgb565(quota_hex));
        }
    }
}

void EmoteAgentHud::ApplyObjectsLocked(const AgentStatus& status, bool visible) {
    emote_handle_t handle = display_->GetEmoteHandle();
    if (handle == nullptr || bg_obj_ == nullptr) {
        return;
    }
    const std::string title =
        (status.agent.empty() ? "Agent" : status.agent) + " · " + StatusLabel(status.status);
    const std::string pct_text =
        status.progress >= 0 ? (std::to_string(std::clamp(status.progress, 0, 100)) + "%") : "--";
    const std::string task_text = status.task.empty() ? "Waiting for task..." : status.task;
    const std::string usage_text = BuildUsageLine(status);
    const std::string meta_text = BuildMetaLine(status);
    const uint32_t accent_hex = StatusAccentHex(status.status);

    emote_lock(handle);
    RenderBackdropLocked(status);
    canvas_dsc_ = {};
    canvas_dsc_.header.magic = C_ARRAY_HEADER_MAGIC;
    canvas_dsc_.header.cf = GFX_COLOR_FORMAT_RGB565;
    canvas_dsc_.header.w = static_cast<uint32_t>(canvas_w_);
    canvas_dsc_.header.h = static_cast<uint32_t>(canvas_h_);
    canvas_dsc_.header.stride = static_cast<uint32_t>(canvas_w_ * 2);
    canvas_dsc_.data_size = static_cast<uint32_t>(canvas_w_ * canvas_h_ * 2);
    canvas_dsc_.data = reinterpret_cast<const uint8_t*>(canvas_);
    const gfx_img_src_t src = {
        .type = GFX_IMG_SRC_TYPE_IMAGE_DSC,
        .data = &canvas_dsc_,
    };
    gfx_img_set_src_desc(bg_obj_, &src);

    gfx_label_set_text(title_obj_, title.c_str());
    gfx_label_set_color(pct_obj_, GFX_COLOR_HEX(accent_hex));
    gfx_label_set_text(pct_obj_, pct_text.c_str());
    gfx_label_set_text(task_obj_, task_text.c_str());
    gfx_label_set_text(usage_obj_, usage_text.c_str());
    gfx_label_set_text(meta_obj_, meta_text.c_str());

    gfx_obj_set_visible(bg_obj_, visible);
    gfx_obj_set_visible(title_obj_, visible);
    gfx_obj_set_visible(pct_obj_, visible);
    gfx_obj_set_visible(task_obj_, visible);
    gfx_obj_set_visible(usage_obj_, visible);
    gfx_obj_set_visible(meta_obj_, visible);
    visible_ = visible;
    emote_unlock(handle);
    emote_notify_all_refresh(handle);
}

void EmoteAgentHud::SetVisibleLocked(bool visible) {
    if (visible == visible_ || display_ == nullptr || bg_obj_ == nullptr) {
        return;
    }
    emote_handle_t handle = display_->GetEmoteHandle();
    if (handle == nullptr) {
        return;
    }
    emote_lock(handle);
    gfx_obj_set_visible(bg_obj_, visible);
    gfx_obj_set_visible(title_obj_, visible);
    gfx_obj_set_visible(pct_obj_, visible);
    gfx_obj_set_visible(task_obj_, visible);
    gfx_obj_set_visible(usage_obj_, visible);
    gfx_obj_set_visible(meta_obj_, visible);
    visible_ = visible;
    emote_unlock(handle);
    emote_notify_all_refresh(handle);
}

bool EmoteAgentHud::Update(const AgentStatus& status, bool visible) {
    std::lock_guard lock(mutex_);
    if (!EnsureObjectsLocked()) {
        return false;
    }
    ApplyObjectsLocked(status, visible);
    return true;
}

void EmoteAgentHud::Clear() {
    std::lock_guard lock(mutex_);
    SetVisibleLocked(false);
}

void EmoteAgentHud::SetVisible(bool visible) {
    std::lock_guard lock(mutex_);
    SetVisibleLocked(visible);
}

bool EmoteAgentHud::IsVisible() const {
    std::lock_guard lock(mutex_);
    return visible_;
}

}  // namespace emote
