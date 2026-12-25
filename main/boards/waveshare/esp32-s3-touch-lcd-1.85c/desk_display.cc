#include "desk_display.h"

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "lvgl_theme.h"
#include "ota.h"
#include "settings.h"
#include "system_info.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>

#define TAG "DeskDisplay"

LV_FONT_DECLARE(font_desk_clock_84);

namespace {
constexpr uint32_t kText = 0xF2F4F7;
constexpr uint32_t kMuted = 0x8D95A3;
constexpr uint32_t kAmber = 0xF0B04A;
constexpr uint32_t kRed = 0xF07B6E;

constexpr int kPollSeconds = 30;
constexpr int64_t kStaleUs = 5LL * 60 * 1000 * 1000;
constexpr int64_t kReturnToClockUs = 60LL * 1000 * 1000;
constexpr size_t kMaxBody = 8 * 1024;

constexpr uint8_t kTouchAddress = 0x15;  // CST816
constexpr gpio_num_t kTouchSda = GPIO_NUM_1;
constexpr gpio_num_t kTouchScl = GPIO_NUM_3;
constexpr int kSwipePixels = 50;
constexpr int kTapPixels = 25;
constexpr int64_t kLongPressUs = 700 * 1000;
constexpr int kPixelsPerVolumeStep = 3;
constexpr int kMinVolume = 10;

constexpr int kTaskTop = 98;
constexpr int kTaskPitch = 56;

// The sphere needs a smooth rate; the resting ring moves slowly enough for a lower one, which
// leaves the CPU to the wake word engine.
constexpr int64_t kTalkFrameUs = 40 * 1000;
constexpr int64_t kRestFrameUs = 90 * 1000;

// A caption shows about two lines at a time and advances at speaking pace.
constexpr int kCaptionUnits = 42;  // one unit is half a CJK character
constexpr int64_t kCaptionUnitUs = 110 * 1000;

// Latest block loudness and its time, index 0 microphone, 1 speaker.
std::atomic<uint32_t> g_audio_mean[2];
std::atomic<uint32_t> g_audio_ms[2];

std::vector<std::string> SplitCaption(const std::string& text) {
    std::vector<std::string> parts;
    std::string part;
    int units = 0;
    for (size_t i = 0; i < text.size();) {
        const uint8_t lead = text[i];
        const size_t length = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        const int width = length >= 3 ? 2 : 1;
        if (units + width > kCaptionUnits) {
            parts.push_back(std::move(part));
            part.clear();
            units = 0;
        }
        part.append(text, i, length);
        units += width;
        i += length;
    }
    if (!part.empty()) {
        parts.push_back(std::move(part));
    }
    return parts;
}

void SetText(lv_obj_t* label, const std::string& text) {
    if (strcmp(lv_label_get_text(label), text.c_str()) != 0) {
        lv_label_set_text(label, text.c_str());
    }
}

void SetHidden(lv_obj_t* obj, bool hidden) {
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) == hidden) {
        return;
    }
    if (hidden) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

void SetColor(lv_obj_t* label, uint32_t color) {
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
}

int JsonInt(const cJSON* object, const char* key) {
    auto item = cJSON_GetObjectItem(object, key);
    return cJSON_IsNumber(item) ? std::max(0, item->valueint) : 0;
}

std::string JsonString(const cJSON* object, const char* key) {
    auto item = cJSON_GetObjectItem(object, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}
}  // namespace

DeskDisplay::DeskDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                         int width, int height, int offset_x, int offset_y, bool mirror_x,
                         bool mirror_y, bool swap_xy)
    : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y, mirror_x, mirror_y,
                    swap_xy) {}

void DeskDisplay::FeedAudio(bool playback, const int16_t* data, int samples) {
    if (samples <= 0) {
        return;
    }
    uint32_t sum = 0;
    int count = 0;
    for (int i = 0; i < samples; i += 4) {
        sum += std::abs(static_cast<int>(data[i]));
        ++count;
    }
    g_audio_mean[playback].store(sum / count, std::memory_order_relaxed);
    g_audio_ms[playback].store(static_cast<uint32_t>(esp_timer_get_time() / 1000),
                               std::memory_order_relaxed);
}

// Self-calibrating: tracks the noise floor and the recent peak, so neither the microphone gain
// nor the voice's mastering level has to be known.
float DeskDisplay::ReadLevel(bool playback) {
    const uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    if (now_ms - g_audio_ms[playback].load(std::memory_order_relaxed) > 200) {
        return 0;
    }
    const float mean = static_cast<float>(g_audio_mean[playback].load(std::memory_order_relaxed));
    float& floor = level_floor_[playback];
    float& peak = level_peak_[playback];
    floor += (mean - floor) * (mean < floor ? 0.3f : 0.004f);
    peak = std::max({mean, peak * 0.99f, floor * 4.0f, 250.0f});
    const float level = (mean - floor * 1.6f) / (peak - floor * 1.6f);
    return std::sqrt(std::clamp(level, 0.0f, 1.0f));
}

lv_obj_t* DeskDisplay::MakeLayer(lv_obj_t* parent, bool opaque) {
    auto layer = lv_obj_create(parent);
    lv_obj_set_size(layer, width_, height_);
    lv_obj_set_pos(layer, 0, 0);
    lv_obj_set_style_radius(layer, 0, 0);
    lv_obj_set_style_border_width(layer, 0, 0);
    lv_obj_set_style_pad_all(layer, 0, 0);
    lv_obj_set_style_bg_color(layer, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(layer, opaque ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(layer, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(layer, LV_OBJ_FLAG_SCROLLABLE);
    return layer;
}

lv_obj_t* DeskDisplay::MakeLabel(lv_obj_t* parent, int width, int height, int y, uint32_t color) {
    auto label = lv_label_create(parent);
    lv_label_set_text(label, "");
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    // LONG_DOT only truncates when the height is fixed.
    lv_obj_set_size(label, width, height);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(label, 6, 0);
    SetColor(label, color);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
    return label;
}

void DeskDisplay::BuildPages() {
    for (auto& page : pages_) {
        page = MakeLayer(root_, false);
    }

    auto page = pages_[static_cast<int>(Page::kClock)];
    clock_ = lv_label_create(page);
    lv_label_set_text(clock_, "--:--");
    lv_obj_set_style_text_font(clock_, &font_desk_clock_84, 0);
    SetColor(clock_, kText);
    lv_obj_align(clock_, LV_ALIGN_TOP_MID, 0, 118);
    clock_line_ = MakeLabel(page, 220, 28, 222, kMuted);

    page = pages_[static_cast<int>(Page::kTasks)];
    for (int i = 0; i < kTaskRows; ++i) {
        const int top = kTaskTop + i * kTaskPitch;
        auto dot = lv_obj_create(page);
        lv_obj_set_size(dot, 8, 8);
        lv_obj_set_pos(dot, 54, top + 10);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(dot, 0, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        task_dots_[i] = dot;
        task_rows_[i] = MakeLabel(page, 232, 28, top, kText);
        lv_obj_set_style_text_align(task_rows_[i], LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_align(task_rows_[i], LV_ALIGN_TOP_LEFT, 76, top);
    }
    tasks_empty_ = MakeLabel(page, 240, 28, 166, kMuted);

    page = pages_[static_cast<int>(Page::kProject)];
    project_name_ = MakeLabel(page, 250, 28, 144, kText);
    project_line_ = MakeLabel(page, 230, 28, 186, kMuted);

    caption_ = MakeLabel(root_, 236, 58, 266, kText);
    notice_ = MakeLabel(root_, 264, 200, 88, kText);
    volume_ = MakeLabel(root_, 160, 28, 166, kText);
}

void DeskDisplay::SetupUI() {
    if (setup_ui_called_) {
        return;
    }
    SpiLcdDisplay::SetupUI();
    {
        DisplayLockGuard lock(this);
        root_ = MakeLayer(lv_screen_active(), true);
        auto pixels = static_cast<uint16_t*>(heap_caps_calloc(width_ * height_, sizeof(uint16_t),
                                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (pixels != nullptr) {
            canvas_ = lv_canvas_create(root_);
            lv_canvas_set_buffer(canvas_, pixels, width_, height_, LV_COLOR_FORMAT_RGB565);
            lv_obj_set_pos(canvas_, 0, 0);
            orb_ = std::make_unique<ParticleOrb>(pixels, width_);
        } else {
            ESP_LOGE(TAG, "No memory for the particle scene");
        }
        BuildPages();
        RenderData();
        Refresh();
        lv_timer_create(
            [](lv_timer_t* timer) {
                static_cast<DeskDisplay*>(lv_timer_get_user_data(timer))->Animate();
            },
            20, this);
    }
    // HTTP plus JSON parsing needs a real stack; the UI only sees finished results.
    if (xTaskCreate(FetchTask, "desk_fetch", 6144, this, 2, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the data task");
    }
}

// Runs in the LVGL task, which already holds the display lock.
void DeskDisplay::Animate() {
    const int64_t now = esp_timer_get_time();
    const auto state = Application::GetInstance().GetDeviceState();
    const bool resting = state == kDeviceStateIdle || !system_text_.empty();
    const bool lively = !resting || now < volume_until_us_ || now - page_changed_us_ < 1500 * 1000;
    if (now - last_frame_us_ < (lively ? kTalkFrameUs : kRestFrameUs)) {
        return;
    }
    const float dt = last_frame_us_ == 0 ? 0.04f : (now - last_frame_us_) / 1e6f;
    last_frame_us_ = now;
    RenderCaption();
    if (volume_until_us_ != 0 && now >= volume_until_us_) {
        volume_until_us_ = 0;
        Refresh();
    }
    if (orb_ == nullptr || lv_obj_has_flag(root_, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }

    auto mode = ParticleOrb::Mode::kThinking;
    float level = 0;
    if (resting) {
        mode = ParticleOrb::Mode::kRing;
    } else if (state == kDeviceStateSpeaking) {
        mode = ParticleOrb::Mode::kSpeaking;
        level = ReadLevel(true);
    } else if (state == kDeviceStateListening && !thinking_) {
        mode = ParticleOrb::Mode::kListening;
        level = ReadLevel(false);
    }
    float fill = -1;
    if (volume_until_us_ != 0) {
        fill = volume_value_ / 100.0f;
    } else if (page_ == static_cast<int>(Page::kProject) && !data_.projects.empty()) {
        const auto& project = data_.projects[project_index_];
        fill = project.total > 0 ? std::min(1.0f, project.done / float(project.total)) : 0.0f;
    }
    orb_->SetMode(mode);
    orb_->SetLevel(level);
    orb_->SetRingFill(fill);
    orb_->Step(dt);
    lv_obj_invalidate(canvas_);
}

// Must be called with the display lock held.
void DeskDisplay::Refresh() {
    if (root_ == nullptr) {
        return;
    }
    auto& app = Application::GetInstance();
    const auto state = app.GetDeviceState();
    if (state == kDeviceStateIdle) {
        thinking_ = false;
        end_requested_ = false;
    } else if (state == kDeviceStateSpeaking) {
        thinking_ = false;
    } else if (state == kDeviceStateListening && end_requested_) {
        // The long press interrupted the answer first; now the channel can be closed.
        end_requested_ = false;
        app.ToggleChatState();
    }

    // Errors and Wi-Fi setup instructions arrive as system messages and must stay readable.
    const bool notice = !system_text_.empty();
    const bool volume = volume_until_us_ != 0;
    const bool idle = state == kDeviceStateIdle;
    for (int i = 0; i < kPageCount; ++i) {
        SetHidden(pages_[i], !idle || notice || volume || i != page_);
    }
    SetHidden(notice_, !notice);
    SetText(notice_, system_text_);
    SetHidden(volume_, !volume || notice);
    SetHidden(caption_, idle || notice);
    if (idle) {
        RenderClock();
    }
}

void DeskDisplay::SetCaption(const std::string& text, bool from_user) {
    caption_parts_ = SplitCaption(text);
    caption_start_us_ = esp_timer_get_time();
    SetColor(caption_, from_user ? kMuted : kText);
    RenderCaption();
}

void DeskDisplay::RenderCaption() {
    if (caption_ == nullptr) {
        return;
    }
    if (caption_parts_.empty()) {
        // The sphere already tells listening from speaking; only name the unusual states.
        const auto state = Application::GetInstance().GetDeviceState();
        const bool plain = state == kDeviceStateIdle || state == kDeviceStateListening ||
                           state == kDeviceStateSpeaking || state == kDeviceStateConnecting;
        SetText(caption_, plain ? "" : status_);
        return;
    }
    const int64_t elapsed = esp_timer_get_time() - caption_start_us_;
    const size_t index = static_cast<size_t>(elapsed / (kCaptionUnits * kCaptionUnitUs));
    SetText(caption_, caption_parts_[std::min(index, caption_parts_.size() - 1)]);
}

void DeskDisplay::RenderClock() {
    time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    std::string line;
    if (tm_now.tm_year >= 2025 - 1900) {
        static const char* const kWeekdays[] = {"周日", "周一", "周二", "周三",
                                                "周四", "周五", "周六"};
        char text[48];
        snprintf(text, sizeof(text), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
        SetText(clock_, text);
        snprintf(text, sizeof(text), "%d月%d日 %s", tm_now.tm_mon + 1, tm_now.tm_mday,
                 kWeekdays[tm_now.tm_wday % 7]);
        line = text;
    }

    // One line only: what needs attention, otherwise the date.
    const int64_t now_us = esp_timer_get_time();
    uint32_t color = kMuted;
    if (!data_.valid || now_us - last_ok_us_ > kStaleUs) {
        line = "Iris 未连上";
    } else if (data_.waiting > 0) {
        line = std::to_string(data_.waiting) + " 件等你";
        color = kAmber;
    }
    SetText(clock_line_, line);
    SetColor(clock_line_, color);

    // Go back to the clock after a while so the desk view is predictable.
    if (page_ != 0 && now_us - page_changed_us_ > kReturnToClockUs) {
        page_ = 0;
        project_index_ = 0;
        Refresh();
    }
}

void DeskDisplay::RenderData() {
    for (int i = 0; i < kTaskRows; ++i) {
        const bool present = i < static_cast<int>(data_.tasks.size());
        SetHidden(task_rows_[i], !present);
        SetHidden(task_dots_[i], !present);
        if (present) {
            const auto& task = data_.tasks[i];
            SetText(task_rows_[i], task.title);
            lv_obj_set_style_bg_color(task_dots_[i],
                                      lv_color_hex(task.state == "stuck"         ? kRed
                                                   : task.state == "in_progress" ? kMuted
                                                                                 : kAmber),
                                      0);
        }
    }
    const char* empty = data_.valid ? "没有等你的事" : "还没有数据";
    SetText(tasks_empty_, data_.tasks.empty() ? empty : "");

    if (data_.projects.empty()) {
        project_index_ = 0;
        SetText(project_name_, data_.valid ? "没有进行中的项目" : "还没有数据");
        SetText(project_line_, "");
        return;
    }
    project_index_ = std::clamp(project_index_, 0, static_cast<int>(data_.projects.size()) - 1);
    const auto& project = data_.projects[project_index_];
    SetText(project_name_, project.name);
    std::string line;
    if (project.total > 0) {
        line = std::to_string(project.done) + "/" + std::to_string(project.total);
    }
    if (project.waiting > 0) {
        line += (line.empty() ? "" : "   ") + std::to_string(project.waiting) + " 件等你";
    } else if (project.doing > 0) {
        line += (line.empty() ? "" : "   ") + std::to_string(project.doing) + " 件在做";
    }
    SetText(project_line_, line);
    SetColor(project_line_, project.waiting > 0 ? kAmber : kMuted);
}

void DeskDisplay::SetStatus(const char* status) {
    SpiLcdDisplay::SetStatus(status);
    DisplayLockGuard lock(this);
    status_ = status != nullptr ? status : "";
    Refresh();
}

void DeskDisplay::SetChatMessage(const char* role, const char* content) {
    SpiLcdDisplay::SetChatMessage(role, content);
    DisplayLockGuard lock(this);
    if (root_ == nullptr) {
        return;
    }
    const std::string text = content != nullptr ? content : "";
    if (strcmp(role, "system") == 0) {
        system_text_ = text;
    } else {
        const bool from_user = strcmp(role, "user") == 0;
        // Between the end of the question and the first spoken word.
        thinking_ = from_user && !text.empty();
        system_text_.clear();
        SetCaption(text, from_user);
    }
    Refresh();
}

void DeskDisplay::RemoveChatMessage(const char* role, const char* content) {
    SpiLcdDisplay::RemoveChatMessage(role, content);
    DisplayLockGuard lock(this);
    if (root_ != nullptr && content != nullptr && system_text_ == content) {
        system_text_.clear();
        Refresh();
    }
}

void DeskDisplay::ClearChatMessages() {
    SpiLcdDisplay::ClearChatMessages();
    DisplayLockGuard lock(this);
    if (root_ != nullptr) {
        system_text_.clear();
        SetCaption("", false);
        Refresh();
    }
}

// The desk layout has no face; accept emotions so callers do not report failures.
bool DeskDisplay::SetEmotion(const char* emotion) { return emotion != nullptr; }

void DeskDisplay::SetTheme(Theme* theme) {
    // The base class rebinds the screen font, which the desk layer inherits.
    SpiLcdDisplay::SetTheme(theme);
}

void DeskDisplay::UpdateStatusBar(bool update_all) {
    SpiLcdDisplay::UpdateStatusBar(update_all);
    DisplayLockGuard lock(this);
    Refresh();
}

void DeskDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    const bool showing = image != nullptr;
    SpiLcdDisplay::SetPreviewImage(std::move(image));
    DisplayLockGuard lock(this);
    if (root_ != nullptr) {
        SetHidden(root_, showing);
    }
}

void DeskDisplay::OnSwipe(int direction) {
    DisplayLockGuard lock(this);
    if (root_ == nullptr || Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        return;
    }
    page_changed_us_ = esp_timer_get_time();
    const int project_page = static_cast<int>(Page::kProject);
    const int projects = static_cast<int>(data_.projects.size());
    // Projects are stepped through one by one before leaving their page.
    if (page_ == project_page && direction > 0 && project_index_ + 1 < projects) {
        ++project_index_;
    } else if (page_ == project_page && direction < 0 && project_index_ > 0) {
        --project_index_;
    } else {
        page_ = (page_ + direction + kPageCount) % kPageCount;
        project_index_ = 0;
    }
    RenderData();
    Refresh();
}

void DeskDisplay::OnTap(int y) {
    auto& app = Application::GetInstance();
    std::string question;
    {
        DisplayLockGuard lock(this);
        if (app.GetDeviceState() == kDeviceStateIdle && system_text_.empty()) {
            const int row = (y - kTaskTop + (kTaskPitch - 28) / 2) / kTaskPitch;
            if (page_ == static_cast<int>(Page::kTasks) && y >= kTaskTop - 14 &&
                row < static_cast<int>(data_.tasks.size())) {
                question = "说说这件事：" + data_.tasks[row].title;
            } else if (page_ == static_cast<int>(Page::kProject) && !data_.projects.empty()) {
                question = "说说这个项目的进展：" + data_.projects[project_index_].name;
            }
        }
    }
    if (question.empty()) {
        // Starts a conversation when idle, interrupts while the assistant is speaking.
        app.ToggleChatState();
    } else {
        // Sent to the server as if it had been said aloud.
        app.WakeWordInvoke(question);
    }
}

void DeskDisplay::OnLongPress() {
    auto& app = Application::GetInstance();
    const auto state = app.GetDeviceState();
    if (state == kDeviceStateSpeaking) {
        DisplayLockGuard lock(this);
        end_requested_ = true;
        app.ToggleChatState();
    } else if (state == kDeviceStateListening) {
        app.ToggleChatState();
    }
}

void DeskDisplay::OnVolumeDrag(int volume, bool done) {
    if (done) {
        // Saved once per gesture: every call writes to NVS.
        Board::GetInstance().GetAudioCodec()->SetOutputVolume(volume);
    }
    DisplayLockGuard lock(this);
    volume_value_ = volume;
    volume_until_us_ = esp_timer_get_time() + 1200 * 1000;
    SetText(volume_, "音量 " + std::to_string(volume));
    Refresh();
}

void DeskDisplay::StartTouch(i2c_master_bus_handle_t bus) {
    if (i2c_master_probe(bus, kTouchAddress, 100) != ESP_OK) {
        // V1 boards wire the touch controller to its own pins instead of the shared bus.
        i2c_master_bus_config_t bus_config = {};
        bus_config.i2c_port = I2C_NUM_1;
        bus_config.sda_io_num = kTouchSda;
        bus_config.scl_io_num = kTouchScl;
        bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
        bus_config.glitch_ignore_cnt = 7;
        bus_config.flags.enable_internal_pullup = true;
        i2c_master_bus_handle_t touch_bus = nullptr;
        if (i2c_new_master_bus(&bus_config, &touch_bus) != ESP_OK) {
            ESP_LOGW(TAG, "Could not open the touch bus; use the BOOT button");
            return;
        }
        if (i2c_master_probe(touch_bus, kTouchAddress, 100) != ESP_OK) {
            i2c_del_master_bus(touch_bus);
            ESP_LOGW(TAG, "No touch controller at 0x%02x; use the BOOT button", kTouchAddress);
            return;
        }
        bus = touch_bus;
    }
    i2c_device_config_t config = {};
    config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    config.device_address = kTouchAddress;
    config.scl_speed_hz = 400 * 1000;
    if (i2c_master_bus_add_device(bus, &config, &touch_) != ESP_OK) {
        touch_ = nullptr;
        return;
    }
    // Keep the controller awake: asleep it does not acknowledge register reads.
    const uint8_t stay_awake[] = {0xFE, 0x01};
    if (i2c_master_transmit(touch_, stay_awake, sizeof(stay_awake), 50) != ESP_OK) {
        ESP_LOGW(TAG, "Could not disable touch auto-sleep");
    }
    if (xTaskCreate(TouchTask, "desk_touch", 4096, this, 3, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the touch task");
        return;
    }
    ESP_LOGI(TAG, "Touch ready");
}

void DeskDisplay::TouchTask(void* arg) {
    auto self = static_cast<DeskDisplay*>(arg);
    enum class Gesture { kNone, kPending, kVolume, kDone };
    auto gesture = Gesture::kNone;
    int start_x = 0, start_y = 0, x = 0, y = 0;
    int start_volume = 0, volume = 0;
    int misses = 0;
    int64_t start_us = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(20));
        const uint8_t reg = 0x02;
        uint8_t raw[5] = {};
        // A failed read counts as "no finger": some controllers sleep despite the setting.
        const bool ok =
            i2c_master_transmit_receive(self->touch_, &reg, 1, raw, sizeof(raw), 20) == ESP_OK;
        const bool down = ok && (raw[0] & 0x0F) == 1;
        if (!down) {
            // One missed sample must not split a gesture in two.
            if (gesture == Gesture::kNone || ++misses < 2) {
                continue;
            }
            const int dx = x - start_x, dy = y - start_y;
            if (gesture == Gesture::kVolume) {
                self->OnVolumeDrag(volume, true);
            } else if (gesture == Gesture::kPending) {
                if (std::abs(dx) >= kSwipePixels && std::abs(dx) > std::abs(dy)) {
                    self->OnSwipe(dx < 0 ? 1 : -1);
                } else if (std::abs(dx) <= kTapPixels && std::abs(dy) <= kTapPixels) {
                    self->OnTap(start_y);
                }
            }
            gesture = Gesture::kNone;
            DisplayLockGuard lock(self);
            if (self->orb_ != nullptr) {
                self->orb_->SetTouch(false, 0, 0);
            }
            continue;
        }

        misses = 0;
        x = ((raw[1] & 0x0F) << 8) | raw[2];
        y = ((raw[3] & 0x0F) << 8) | raw[4];
        if (gesture == Gesture::kNone) {
            gesture = Gesture::kPending;
            start_x = x;
            start_y = y;
            start_us = esp_timer_get_time();
            start_volume = Board::GetInstance().GetAudioCodec()->output_volume();
        }
        const int dx = x - start_x, dy = y - start_y;
        if (gesture == Gesture::kPending) {
            if (std::abs(dy) >= kSwipePixels && std::abs(dy) > std::abs(dx) * 2) {
                gesture = Gesture::kVolume;
                start_y = y;
            } else if (std::abs(dx) <= kTapPixels && std::abs(dy) <= kTapPixels &&
                       esp_timer_get_time() - start_us >= kLongPressUs) {
                gesture = Gesture::kDone;
                self->OnLongPress();
            }
        }
        if (gesture == Gesture::kVolume) {
            // Never drag down to silence: a muted assistant looks broken.
            volume =
                std::clamp(start_volume + (start_y - y) / kPixelsPerVolumeStep, kMinVolume, 100);
            self->OnVolumeDrag(volume, false);
        }
        DisplayLockGuard lock(self);
        if (self->orb_ != nullptr) {
            self->orb_->SetTouch(true, x, y);
        }
    }
}

bool DeskDisplay::Parse(const std::string& body, Data& out) {
    CJsonUniquePtr root(cJSON_Parse(body.c_str()));
    if (root == nullptr || JsonInt(root.get(), "v") != 1) {
        return false;
    }
    out.waiting = JsonInt(root.get(), "waiting");
    out.doing = JsonInt(root.get(), "doing");
    out.stuck = JsonInt(root.get(), "stuck");
    out.volume = JsonInt(root.get(), "volume");
    out.volume_rev = JsonInt(root.get(), "volume_rev");
    out.next = JsonString(root.get(), "next");
    const cJSON* item = nullptr;
    cJSON_ArrayForEach (item, cJSON_GetObjectItem(root.get(), "tasks")) {
        if (out.tasks.size() >= kTaskRows) {
            break;
        }
        out.tasks.push_back({JsonString(item, "title"), JsonString(item, "state")});
    }
    cJSON_ArrayForEach (item, cJSON_GetObjectItem(root.get(), "projects")) {
        if (out.projects.size() >= 8) {
            break;
        }
        Project project;
        project.name = JsonString(item, "name");
        project.waiting = JsonInt(item, "waiting");
        project.doing = JsonInt(item, "doing");
        project.done = JsonInt(item, "done");
        project.total = JsonInt(item, "total");
        out.projects.push_back(std::move(project));
    }
    out.valid = true;
    return true;
}

void DeskDisplay::ApplyVolume(const Data& data) {
    if (data.volume_rev <= 0 || data.volume < kMinVolume || data.volume > 100) {
        return;
    }
    // Applied once per change on the Iris devices page, so that it never undoes a later drag.
    Settings settings("desk", true);
    if (settings.GetInt("volume_rev") == data.volume_rev) {
        return;
    }
    Board::GetInstance().GetAudioCodec()->SetOutputVolume(data.volume);
    settings.SetInt("volume_rev", data.volume_rev);
}

bool DeskDisplay::Fetch() {
    // .../xiaozhi/ota/ -> .../xiaozhi/desk
    std::string url = Ota().GetCheckVersionUrl();
    const auto pos = url.rfind("/ota");
    if (pos == std::string::npos) {
        return false;
    }
    url = url.substr(0, pos) + "/desk";

    std::string token;
    {
        Settings settings("websocket", false);
        token = settings.GetString("token");
    }
    // Without a token this is not a self-hosted server that knows the desk endpoint.
    if (token.empty()) {
        return false;
    }
    if (token.find(' ') == std::string::npos) {
        token = "Bearer " + token;
    }

    auto& board = Board::GetInstance();
    auto http = board.GetNetwork()->CreateHttp(0);
    if (http == nullptr) {
        return false;
    }
    http->SetTimeout(8000);
    http->SetHeader("Authorization", token);
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    http->SetHeader("Client-Id", board.GetUuid());
    http->SetHeader("X-Volume", std::to_string(board.GetAudioCodec()->output_volume()));
    if (!http->Open("GET", url)) {
        return false;
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        ESP_LOGW(TAG, "Desk data unavailable, status %d", status ? *status : -1);
        http->Close();
        return false;
    }
    const std::string body = http->ReadAll();
    http->Close();
    Data fresh;
    if (body.size() > kMaxBody || !Parse(body, fresh)) {
        ESP_LOGW(TAG, "Desk data is malformed");
        return false;
    }
    ApplyVolume(fresh);
    DisplayLockGuard lock(this);
    data_ = std::move(fresh);
    last_ok_us_ = esp_timer_get_time();
    RenderData();
    Refresh();
    return true;
}

void DeskDisplay::FetchTask(void* arg) {
    auto self = static_cast<DeskDisplay*>(arg);
    while (true) {
        // Only while idle: a conversation needs the network and memory for audio.
        if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
            self->Fetch();
            vTaskDelay(pdMS_TO_TICKS(kPollSeconds * 1000));
        } else {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
}
