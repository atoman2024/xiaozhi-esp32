#include "emote_display.h"

// Standard C++ headers
#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstring>
#include <memory>
#include <tuple>
#include <unordered_map>

// Standard C headers
#include <sys/time.h>
#include <time.h>

// ESP-IDF headers
#include <esp_heap_caps.h>
#include <esp_lcd_panel_io.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>

// FreeRTOS headers
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// Project headers
#include "assets.h"
#include "assets/lang_config.h"
#include "board.h"
#include "expression_emote.h"
#include "gfx.h"

namespace emote {

// ============================================================================
// Constants and Type Definitions
// ============================================================================

static const char* TAG = "EmoteDisplay";

// ============================================================================
// Forward Declarations
// ============================================================================

class EmoteDisplay;

// ============================================================================
// Helper Functions
// ============================================================================

static bool OnFlushIoReady(const esp_lcd_panel_io_handle_t panel_io,
                           esp_lcd_panel_io_event_data_t* const edata, void* user_ctx) {
    emote_handle_t handle = static_cast<emote_handle_t>(user_ctx);
    if (handle) {
        emote_notify_flush_finished(handle);
    }
    return true;
}

// Flush bookkeeping, so that a display which has stopped flushing can be noticed.
//
// Nothing in the tree watches the render task: no task is subscribed to the task watchdog and
// CONFIG_ESP_TASK_WDT_PANIC is off, and a task blocked on an event group yields the CPU, so the
// idle-task watchdog sees nothing wrong. These two values are the minimum a board needs to tell
// a live display from a wedged one.
static std::atomic<uint32_t> s_flush_count{0};
static std::atomic<int64_t> s_last_flush_us{0};

// Flush callback for emote
static void OnFlushCallback(int x_start, int y_start, int x_end, int y_end, const void* data,
                            emote_handle_t handle) {
    esp_lcd_panel_handle_t panel = (esp_lcd_panel_handle_t)emote_get_user_data(handle);

    // Every exit from here must end in a flush-finished report, one way or the other.
    //
    // The renderer clears the flush-done bit, calls this, then waits on that bit with
    // portMAX_DELAY (esp_emote_gfx, gfx_render.c) - and the only thing that sets it is
    // emote_notify_flush_finished, which is reached only from the panel's on_color_trans_done
    // callback. So a block that never reaches the bus is not a dropped frame: the render task
    // waits for it forever, holding the graphics lock, and every caller of gfx_emote_lock
    // queues up behind it. The device keeps answering pings and WebSocket pongs the whole
    // time, because those are other tasks - so it looks alive and the screen is simply frozen
    // on one frame. Reporting completion here is safe: the bit is set before the renderer
    // reaches its wait, and a pre-set bit makes that wait return at once.
    if (panel == nullptr) {
        emote_notify_flush_finished(handle);
        return;
    }

    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, x_start, y_start, x_end, y_end, data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "draw_bitmap failed (%s) for (%d,%d)-(%d,%d); reporting flush done so the "
                      "render task is not left waiting for a transfer that never started",
                 esp_err_to_name(err), x_start, y_start, x_end, y_end);
        emote_notify_flush_finished(handle);
        return;
    }

    s_flush_count.fetch_add(1, std::memory_order_relaxed);
    s_last_flush_us.store(esp_timer_get_time(), std::memory_order_relaxed);
}

uint32_t GetFlushCount() {
    return s_flush_count.load(std::memory_order_relaxed);
}

int64_t GetMicrosecondsSinceLastFlush() {
    int64_t last = s_last_flush_us.load(std::memory_order_relaxed);
    if (last == 0) {
        return -1;  // nothing has been flushed yet; not the same as "a long time ago"
    }
    return esp_timer_get_time() - last;
}

// ============================================================================
// Graphics Initialization Functions
// ============================================================================

static emote_handle_t InitializeEmote(const esp_lcd_panel_handle_t panel, const int width,
                                      const int height) {
    if (!panel) {
        ESP_LOGE(TAG, "Invalid panel");
        return nullptr;
    }

    emote_config_t emote_cfg = {
        .flags =
            {
                .swap = true,
                .double_buffer = true,
                .buff_dma = false,
            },
        .gfx_emote =
            {
                .h_res = width,
                .v_res = height,
                .fps = 30,
            },
        .buffers =
            {
                .buf_pixels = static_cast<size_t>(width * 16),
            },
        .task =
            {
                .task_priority = 5,
                .task_stack = 6 * 1024,
                .task_affinity = 0,
                .task_stack_in_ext = false,
            },
        .flush_cb = OnFlushCallback,
        .user_data = (void*)panel,
    };

    emote_handle_t emote_handle = emote_init(&emote_cfg);
    if (!emote_handle) {
        ESP_LOGE(TAG, "Failed to initialize emote");
        return nullptr;
    }

    return emote_handle;
}

// ============================================================================
// EmoteDisplay Class Implementation
// ============================================================================

EmoteDisplay::EmoteDisplay(const esp_lcd_panel_handle_t panel,
                           const esp_lcd_panel_io_handle_t panel_io, const int width,
                           const int height) {
    width_ = width;
    height_ = height;
    emote_handle_ = InitializeEmote(panel, width, height);

    const esp_lcd_panel_io_callbacks_t cbs = {
        .on_color_trans_done = OnFlushIoReady,
    };
    esp_lcd_panel_io_register_event_callbacks(panel_io, &cbs, emote_handle_);
#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
    agent_hud_ = std::make_unique<EmoteAgentHud>(this);
#endif
}

EmoteDisplay::~EmoteDisplay() {
    if (preview_timer_) {
        esp_timer_stop(preview_timer_);
        esp_timer_delete(preview_timer_);
        preview_timer_ = nullptr;
    }
    ClearPreviewImage();
#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
    agent_hud_.reset();
#endif
    if (emote_handle_) {
        emote_deinit(emote_handle_);
        emote_handle_ = nullptr;
    }
}

bool EmoteDisplay::SetEmotion(const char* const emotion) {
    ESP_LOGI(TAG, "SetEmotion: %s", emotion);
    if (emote_handle_ == nullptr || emotion == nullptr || strlen(emotion) == 0) {
        return false;
    }
    // The result was already being produced and discarded. An emotion the mounted asset pack
    // does not carry fails inside emote_set_emoji_animation, and callers had no way to find
    // out: an MCP tool, a server-driven emotion or a board's own avatar mapping all saw the
    // same silence as a success.
    esp_err_t err = emote_set_anim_emoji(emote_handle_, emotion);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "emotion \"%s\" not set: %s", emotion, esp_err_to_name(err));
        return false;
    }
    return true;
}

void EmoteDisplay::SetChatMessage(const char* const role, const char* const content) {
    ESP_LOGI(TAG, "SetChatMessage: %s, %s", role, content);
    if (emote_handle_ && content && strlen(content) > 0) {
        if ((std::strcmp(role, "system") == 0) && std::strstr(content, "xiaozhi.me")) {
            size_t len = strlen(content);
            char* new_content = new char[len + 1];
            strcpy(new_content, content);
            std::replace(new_content, new_content + len, static_cast<char>(0x0A),
                         static_cast<char>(0x20));
            emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_SYS, new_content);
            delete[] new_content;
        } else {
            emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_SPEAK, content);
        }
    }
}

void EmoteDisplay::SetStatus(const char* const status) {
    ESP_LOGI(TAG, "SetStatus: %s", status);
    if (emote_handle_ && status && strlen(status) > 0) {
        if (std::strcmp(status, Lang::Strings::LISTENING) == 0) {
            emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_LISTEN, NULL);
        } else if (std::strcmp(status, Lang::Strings::STANDBY) == 0) {
            emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_IDLE, NULL);
        } else if (std::strcmp(status, Lang::Strings::SPEAKING) == 0) {
            emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_SPEAK, NULL);
        } else if (std::strcmp(status, Lang::Strings::ERROR) == 0) {
            emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_SET, NULL);
        } else {
            // Surface board/feature status text (e.g. audio-test countdown, network
            // setup) that has no dedicated emote state, instead of dropping it.
            emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_SYS, status);
        }
    }
}

void EmoteDisplay::ShowNotification(const char* notification, int duration_ms) {
    ESP_LOGI(TAG, "ShowNotification: %s", notification);
    if (emote_handle_ && notification && strlen(notification) > 0) {
        emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_SYS, notification);
    }
}

void EmoteDisplay::UpdateStatusBar(bool update_all) {
    ESP_LOGD(TAG, "UpdateStatusBar: %s", update_all ? "true" : "false");
    if (!emote_handle_) {
        return;
    }
}

void EmoteDisplay::SetPowerSaveMode(bool on) {
    ESP_LOGI(TAG, "SetPowerSaveMode: %s", on ? "ON" : "OFF");
    if (!emote_handle_) {
        return;
    }
}

void EmoteDisplay::SetPreviewImage(const void* image) {
    if (image) {
        ESP_LOGI(TAG, "SetPreviewImage: Preview image not supported, using default icon");
    }
}

void EmoteDisplay::ClearPreviewImage() {
    uint8_t* old_buf = nullptr;
    {
        std::lock_guard<std::mutex> lock(preview_mutex_);
        preview_active_ = false;
        if (emote_handle_ && preview_img_obj_) {
            emote_lock(emote_handle_);
            gfx_obj_set_visible(preview_img_obj_, false);
            preview_img_dsc_.data = nullptr;
            preview_img_dsc_.data_size = 0;
            old_buf = preview_img_buf_;
            preview_img_buf_ = nullptr;
            emote_unlock(emote_handle_);
            emote_notify_all_refresh(emote_handle_);
        } else {
            old_buf = preview_img_buf_;
            preview_img_buf_ = nullptr;
        }
    }
    if (old_buf) {
        heap_caps_free(old_buf);
    }
}

bool EmoteDisplay::SetPreviewRgb565(uint8_t* data, size_t size, int width, int height, int stride,
                                    int duration_ms) {
    if (data == nullptr) {
        if (preview_timer_) {
            esp_timer_stop(preview_timer_);
        }
        ClearPreviewImage();
        return true;
    }
    if (emote_handle_ == nullptr || width <= 0 || height <= 0 || stride < width * 2 ||
        size < static_cast<size_t>(stride) * static_cast<size_t>(height)) {
        return false;
    }

    // Pack rows tightly and swap RGB565_LE to match EmoteDisplay's native swapped framebuffer.
    uint16_t* dst = reinterpret_cast<uint16_t*>(data);
    for (int y = 0; y < height; ++y) {
        const uint16_t* src_row =
            reinterpret_cast<const uint16_t*>(data + static_cast<size_t>(y) * stride);
        uint16_t* dst_row = dst + static_cast<size_t>(y) * width;
        for (int x = 0; x < width; ++x) {
            dst_row[x] = __builtin_bswap16(src_row[x]);
        }
    }

    uint8_t* old_buf = nullptr;
    {
        std::lock_guard<std::mutex> lock(preview_mutex_);
#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
        if (agent_hud_) {
            agent_hud_->SetVisible(false);
        }
#endif
        preview_active_ = true;
        if (preview_timer_) {
            esp_timer_stop(preview_timer_);
        }
        if (preview_img_obj_ == nullptr) {
            preview_img_obj_ =
                emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, "preview_img");
            if (preview_img_obj_ == nullptr) {
                ESP_LOGE(TAG, "Failed to create preview_img object");
                return false;
            }
        }
        emote_lock(emote_handle_);
        preview_img_dsc_ = {};
        preview_img_dsc_.header.magic = C_ARRAY_HEADER_MAGIC;
        preview_img_dsc_.header.cf = GFX_COLOR_FORMAT_RGB565;
        preview_img_dsc_.header.w = static_cast<uint32_t>(width);
        preview_img_dsc_.header.h = static_cast<uint32_t>(height);
        preview_img_dsc_.header.stride = static_cast<uint32_t>(width * 2);
        preview_img_dsc_.data_size = static_cast<uint32_t>(width * height * 2);
        preview_img_dsc_.data = data;
        const gfx_img_src_t src = {
            .type = GFX_IMG_SRC_TYPE_IMAGE_DSC,
            .data = &preview_img_dsc_,
        };
        gfx_img_set_src_desc(preview_img_obj_, &src);
        gfx_obj_set_size(preview_img_obj_, static_cast<uint16_t>(width),
                         static_cast<uint16_t>(height));
        gfx_obj_align(preview_img_obj_, GFX_ALIGN_CENTER, 0, 0);
        gfx_obj_set_visible(preview_img_obj_, true);
        old_buf = preview_img_buf_;
        preview_img_buf_ = data;
        emote_unlock(emote_handle_);
        emote_notify_all_refresh(emote_handle_);

        if (duration_ms > 0) {
            if (preview_timer_ == nullptr) {
                esp_timer_create_args_t timer_args = {
                    .callback =
                        [](void* arg) { static_cast<EmoteDisplay*>(arg)->ClearPreviewImage(); },
                    .arg = this,
                    .dispatch_method = ESP_TIMER_TASK,
                    .name = "emote_preview",
                    .skip_unhandled_events = true,
                };
                ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_create(&timer_args, &preview_timer_));
            }
            if (preview_timer_) {
                esp_timer_start_once(preview_timer_, static_cast<uint64_t>(duration_ms) * 1000ULL);
            }
        }
    }
    if (old_buf) {
        heap_caps_free(old_buf);
    }
    ESP_LOGI(TAG, "Showing preview image %dx%d for %d ms", width, height, duration_ms);
    return true;
}

#if CONFIG_USB_HOST_BRIDGE_AGENT_HUD
bool EmoteDisplay::SetAgentStatus(const AgentStatus& status) {
    if (!agent_hud_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(preview_mutex_);
    return agent_hud_->Update(status, !preview_active_);
}

void EmoteDisplay::ClearAgentStatus() {
    if (agent_hud_) {
        agent_hud_->Clear();
    }
}

void EmoteDisplay::SetAgentHudVisible(bool visible) {
    if (!agent_hud_) {
        return;
    }
    std::lock_guard<std::mutex> lock(preview_mutex_);
    agent_hud_->SetVisible(visible && !preview_active_);
}

bool EmoteDisplay::IsAgentHudVisible() const {
    return agent_hud_ != nullptr && agent_hud_->IsVisible();
}
#endif

bool EmoteDisplay::MountAssets(const char* partition_label) {
    if (emote_handle_ == nullptr || partition_label == nullptr) {
        return false;
    }
    const emote_data_t data = {
        .type = EMOTE_SOURCE_PARTITION,
        .source =
            {
                .partition_label = partition_label,
            },
        .flags =
            {
                .mmap_enable = true,
            },
    };
    return emote_mount_assets(emote_handle_, &data) == ESP_OK;
}

void EmoteDisplay::UnmountAssets() {
    if (emote_handle_ != nullptr) {
        emote_unmount_assets(emote_handle_);
    }
}

bool EmoteDisplay::GetAssetData(const std::string& name, const uint8_t*& data, size_t& size) {
    if (emote_handle_ == nullptr) {
        return false;
    }
    return emote_get_asset_data_by_name(emote_handle_, name.c_str(), &data, &size) == ESP_OK;
}

void EmoteDisplay::LoadAssets() {
    if (emote_handle_ != nullptr) {
        emote_load_assets(emote_handle_);
    }
}

void EmoteDisplay::SetTheme(Theme* const theme) { ESP_LOGI(TAG, "SetTheme: %p", theme); }

bool EmoteDisplay::Lock(const int timeout_ms) {
    (void)timeout_ms;
    return true;
}

void EmoteDisplay::Unlock() {}

bool EmoteDisplay::StopAnimDialog() {
    ESP_LOGI(TAG, "StopAnimDialog");
    if (emote_handle_) {
        // esp_err_t, where ESP_OK is 0: returned as bool it reports false on success and true on
        // failure. GetAssetData and SetEmotion compare against ESP_OK for the same reason.
        return emote_stop_anim_dialog(emote_handle_) == ESP_OK;
    }
    return false;
}

bool EmoteDisplay::InsertAnimDialog(const char* emoji_name, uint32_t duration_ms) {
    ESP_LOGI(TAG, "InsertAnimDialog: %s, %" PRIu32, emoji_name, duration_ms);
    if (emote_handle_ && emoji_name) {
        return emote_insert_anim_dialog(emote_handle_, emoji_name, duration_ms) == ESP_OK;
    }
    return false;
}

void EmoteDisplay::RefreshAll() {
    if (emote_handle_) {
        emote_notify_all_refresh(emote_handle_);
        return;
    }
}

}  // namespace emote
