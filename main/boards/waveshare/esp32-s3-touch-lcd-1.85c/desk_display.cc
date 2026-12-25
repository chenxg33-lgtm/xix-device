#include "desk_display.h"

#include "application.h"
#include "board.h"
#include "cjson_utils.h"
#include "lvgl_theme.h"
#include "ota.h"
#include "settings.h"
#include "system_info.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>

#define TAG "DeskDisplay"

LV_FONT_DECLARE(font_desk_clock_84);

namespace {
constexpr uint32_t kBackground = 0x0B0D11;
constexpr uint32_t kTrack = 0x232831;
constexpr uint32_t kText = 0xF2F4F7;
constexpr uint32_t kMuted = 0x8D95A3;
constexpr uint32_t kBlue = 0x7FA2FF;
constexpr uint32_t kAmber = 0xF0B04A;
constexpr uint32_t kRed = 0xF07B6E;
constexpr uint32_t kGreen = 0x5CC48B;

constexpr int kPollSeconds = 30;
constexpr int64_t kStaleUs = 5LL * 60 * 1000 * 1000;
constexpr int64_t kReturnToClockUs = 60LL * 1000 * 1000;
constexpr size_t kMaxBody = 8 * 1024;

constexpr uint8_t kTouchAddress = 0x15;  // CST816
constexpr int kSwipePixels = 50;
constexpr int kTapPixels = 25;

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

lv_obj_t* DeskDisplay::MakeLayer(lv_obj_t* parent) {
    auto layer = lv_obj_create(parent);
    lv_obj_set_size(layer, width_, height_);
    lv_obj_set_pos(layer, 0, 0);
    lv_obj_set_style_radius(layer, 0, 0);
    lv_obj_set_style_border_width(layer, 0, 0);
    lv_obj_set_style_pad_all(layer, 0, 0);
    lv_obj_set_style_bg_color(layer, lv_color_hex(kBackground), 0);
    lv_obj_set_style_bg_opa(layer, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(layer, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(layer, LV_OBJ_FLAG_SCROLLABLE);
    return layer;
}

lv_obj_t* DeskDisplay::MakeLabel(lv_obj_t* parent, int width, int y, uint32_t color) {
    auto label = lv_label_create(parent);
    lv_label_set_text(label, "");
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_width(label, width);
    // LONG_DOT only truncates to one line when the height is fixed.
    lv_obj_set_height(label, 28);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    SetColor(label, color);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
    return label;
}

void DeskDisplay::BuildClockPage() {
    auto page = pages_[0];
    seconds_arc_ = lv_arc_create(page);
    lv_obj_set_size(seconds_arc_, width_ - 12, height_ - 12);
    lv_obj_center(seconds_arc_);
    lv_arc_set_rotation(seconds_arc_, 270);
    lv_arc_set_bg_angles(seconds_arc_, 0, 360);
    lv_arc_set_range(seconds_arc_, 0, 60);
    lv_arc_set_value(seconds_arc_, 0);
    lv_obj_remove_style(seconds_arc_, nullptr, LV_PART_KNOB);
    lv_obj_remove_flag(seconds_arc_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(seconds_arc_, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_width(seconds_arc_, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(seconds_arc_, lv_color_hex(kTrack), LV_PART_MAIN);
    lv_obj_set_style_arc_color(seconds_arc_, lv_color_hex(kBlue), LV_PART_INDICATOR);

    date_ = MakeLabel(page, 220, 56, kMuted);
    clock_ = lv_label_create(page);
    lv_label_set_text(clock_, "--:--");
    lv_obj_set_style_text_font(clock_, &font_desk_clock_84, 0);
    SetColor(clock_, kText);
    lv_obj_align(clock_, LV_ALIGN_TOP_MID, 0, 92);

    count_waiting_ = MakeLabel(page, 92, 198, kAmber);
    lv_obj_align(count_waiting_, LV_ALIGN_TOP_MID, -88, 198);
    count_doing_ = MakeLabel(page, 92, 198, kBlue);
    count_stuck_ = MakeLabel(page, 92, 198, kRed);
    lv_obj_align(count_stuck_, LV_ALIGN_TOP_MID, 88, 198);
    next_ = MakeLabel(page, 250, 246, kText);
    link_ = MakeLabel(page, 160, 288, kMuted);
}

void DeskDisplay::BuildTasksPage() {
    auto page = pages_[1];
    tasks_title_ = MakeLabel(page, 200, 42, kMuted);
    for (int i = 0; i < kTaskRows; ++i) {
        task_rows_[i] = MakeLabel(page, 280, 98 + i * 50, kText);
    }
    tasks_empty_ = MakeLabel(page, 260, 150, kMuted);
}

void DeskDisplay::BuildProjectPage() {
    auto page = pages_[2];
    project_title_ = MakeLabel(page, 200, 42, kMuted);
    project_name_ = MakeLabel(page, 280, 92, kText);
    project_bar_ = lv_bar_create(page);
    lv_obj_set_size(project_bar_, 220, 8);
    lv_obj_align(project_bar_, LV_ALIGN_TOP_MID, 0, 140);
    lv_obj_set_style_bg_color(project_bar_, lv_color_hex(kTrack), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(project_bar_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(project_bar_, lv_color_hex(kBlue), LV_PART_INDICATOR);
    project_count_ = MakeLabel(page, 260, 166, kText);
    project_waiting_ = MakeLabel(page, 280, 208, kAmber);
    project_doing_ = MakeLabel(page, 250, 248, kMuted);
}

void DeskDisplay::BuildTalkPage() {
    talk_ring_ = lv_obj_create(talk_);
    lv_obj_set_size(talk_ring_, width_ - 8, height_ - 8);
    lv_obj_center(talk_ring_);
    lv_obj_set_style_radius(talk_ring_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(talk_ring_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(talk_ring_, 7, 0);
    lv_obj_remove_flag(talk_ring_, LV_OBJ_FLAG_SCROLLABLE);

    talk_status_ = MakeLabel(talk_, 180, 36, kMuted);
    talk_user_ = MakeLabel(talk_, 250, 74, kMuted);
    talk_text_ = MakeLabel(talk_, 284, 112, kText);
    lv_obj_set_height(talk_text_, 160);
    lv_obj_set_style_text_line_space(talk_text_, 6, 0);
    talk_hint_ = MakeLabel(talk_, 160, 292, kMuted);
}

void DeskDisplay::SetupUI() {
    if (setup_ui_called_) {
        return;
    }
    SpiLcdDisplay::SetupUI();
    {
        DisplayLockGuard lock(this);
        root_ = MakeLayer(lv_screen_active());
        for (auto& page : pages_) {
            page = MakeLayer(root_);
        }
        talk_ = MakeLayer(root_);
        BuildClockPage();
        BuildTasksPage();
        BuildProjectPage();
        BuildTalkPage();
        RenderData();
        Refresh();
    }
    // HTTP plus JSON parsing needs a real stack; the UI only sees finished results.
    if (xTaskCreate(FetchTask, "desk_fetch", 6144, this, 2, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the data task");
    }
}

// Must be called with the display lock held.
void DeskDisplay::Refresh() {
    if (root_ == nullptr) {
        return;
    }
    auto state = Application::GetInstance().GetDeviceState();
    // Errors and Wi-Fi setup instructions arrive as system messages and must stay readable.
    const bool talking = state != kDeviceStateIdle || system_message_;
    SetHidden(talk_, !talking);
    for (int i = 0; i < kPageCount; ++i) {
        SetHidden(pages_[i], talking || i != page_);
    }
    if (talking) {
        uint32_t color = kTrack;
        const char* hint = "";
        if (state == kDeviceStateListening) {
            color = kBlue;
        } else if (state == kDeviceStateSpeaking) {
            color = kGreen;
            hint = touch_ != nullptr ? "点屏幕打断" : "";
        } else if (state == kDeviceStateConnecting) {
            color = kAmber;
        }
        lv_obj_set_style_border_color(talk_ring_, lv_color_hex(color), 0);
        SetText(talk_hint_, hint);
    } else {
        RenderClock();
    }
}

void DeskDisplay::RenderClock() {
    time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year >= 2025 - 1900) {
        static const char* const kWeekdays[] = {"周日", "周一", "周二", "周三",
                                                "周四", "周五", "周六"};
        char text[48];
        snprintf(text, sizeof(text), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
        SetText(clock_, text);
        snprintf(text, sizeof(text), "%d月%d日 %s", tm_now.tm_mon + 1, tm_now.tm_mday,
                 kWeekdays[tm_now.tm_wday % 7]);
        SetText(date_, text);
        lv_arc_set_value(seconds_arc_, tm_now.tm_sec);
    }

    const int64_t now_us = esp_timer_get_time();
    const bool stale = !data_.valid || now_us - last_ok_us_ > kStaleUs;
    SetText(link_, stale ? "Iris 未连上" : "Iris");
    SetColor(link_, stale ? kAmber : kMuted);

    // Go back to the clock after a while so the desk view is predictable.
    if (page_ != 0 && now_us - page_changed_us_ > kReturnToClockUs) {
        page_ = 0;
        Refresh();
    }
}

void DeskDisplay::RenderData() {
    if (!data_.valid) {
        SetText(next_, "");
        SetText(tasks_title_, "待办");
        SetText(tasks_empty_, "还没有数据");
        SetText(project_title_, "项目进度");
        SetText(project_name_, "还没有数据");
        SetHidden(project_bar_, true);
        return;
    }
    SetText(count_waiting_, "等你 " + std::to_string(data_.waiting));
    SetText(count_doing_, "在做 " + std::to_string(data_.doing));
    SetText(count_stuck_, "卡住 " + std::to_string(data_.stuck));
    SetColor(count_stuck_, data_.stuck > 0 ? kRed : kMuted);
    SetText(next_, data_.next.empty() ? "没有等你的事" : "下一件：" + data_.next);

    SetText(tasks_title_, "等你处理 " + std::to_string(data_.waiting));
    for (int i = 0; i < kTaskRows; ++i) {
        const bool present = i < static_cast<int>(data_.tasks.size());
        SetHidden(task_rows_[i], !present);
        if (present) {
            const auto& task = data_.tasks[i];
            SetText(task_rows_[i], std::to_string(i + 1) + ". " + task.title);
            SetColor(task_rows_[i], task.state == "stuck" ? kRed : kText);
        }
    }
    SetText(tasks_empty_, data_.tasks.empty() ? "没有等你的事" : "");

    const int count = static_cast<int>(data_.projects.size());
    SetHidden(project_bar_, count == 0);
    if (count == 0) {
        SetText(project_title_, "项目进度");
        SetText(project_name_, "没有进行中的项目");
        SetText(project_count_, "");
        SetText(project_waiting_, "");
        SetText(project_doing_, "");
        return;
    }
    project_index_ = std::clamp(project_index_, 0, count - 1);
    const auto& project = data_.projects[project_index_];
    SetText(project_title_, "项目 " + std::to_string(project_index_ + 1) + "/" +
                                std::to_string(count));
    SetText(project_name_, project.name);
    lv_bar_set_range(project_bar_, 0, std::max(1, project.total));
    lv_bar_set_value(project_bar_, std::min(project.done, std::max(1, project.total)),
                     LV_ANIM_OFF);
    SetText(project_count_,
            std::to_string(project.done) + " / " + std::to_string(project.total) + " 完成");
    SetText(project_waiting_, project.waiting.empty() ? "" : "等你：" + project.waiting);
    SetText(project_doing_, project.doing);
}

void DeskDisplay::SetStatus(const char* status) {
    SpiLcdDisplay::SetStatus(status);
    DisplayLockGuard lock(this);
    if (talk_status_ != nullptr) {
        SetText(talk_status_, status);
        Refresh();
    }
}

void DeskDisplay::ShowNotification(const char* notification, int duration_ms) {
    SpiLcdDisplay::ShowNotification(notification, duration_ms);
    DisplayLockGuard lock(this);
    if (talk_status_ != nullptr) {
        SetText(talk_status_, notification);
    }
}

void DeskDisplay::SetChatMessage(const char* role, const char* content) {
    SpiLcdDisplay::SetChatMessage(role, content);
    DisplayLockGuard lock(this);
    if (talk_text_ == nullptr) {
        return;
    }
    const std::string text = content != nullptr ? content : "";
    if (strcmp(role, "user") == 0) {
        SetText(talk_user_, text);
        SetText(talk_text_, "");
    } else {
        SetText(talk_text_, text);
    }
    system_message_ = strcmp(role, "system") == 0 && !text.empty();
    Refresh();
}

void DeskDisplay::RemoveChatMessage(const char* role, const char* content) {
    SpiLcdDisplay::RemoveChatMessage(role, content);
    DisplayLockGuard lock(this);
    if (talk_text_ != nullptr && content != nullptr &&
        strcmp(lv_label_get_text(talk_text_), content) == 0) {
        SetText(talk_text_, "");
        system_message_ = false;
        Refresh();
    }
}

void DeskDisplay::ClearChatMessages() {
    SpiLcdDisplay::ClearChatMessages();
    DisplayLockGuard lock(this);
    if (talk_text_ != nullptr) {
        SetText(talk_user_, "");
        SetText(talk_text_, "");
        system_message_ = false;
        Refresh();
    }
}

// The desk layout has no face; accept emotions so callers do not report failures.
bool DeskDisplay::SetEmotion(const char* emotion) {
    return emotion != nullptr;
}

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
    if (root_ == nullptr || !lv_obj_has_flag(talk_, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    page_changed_us_ = esp_timer_get_time();
    const int projects = static_cast<int>(data_.projects.size());
    // Projects are stepped through one by one before leaving their page.
    if (page_ == 2 && direction > 0 && project_index_ + 1 < projects) {
        ++project_index_;
    } else if (page_ == 2 && direction < 0 && project_index_ > 0) {
        --project_index_;
    } else {
        page_ = (page_ + direction + kPageCount) % kPageCount;
        project_index_ = 0;
    }
    RenderData();
    Refresh();
}

void DeskDisplay::OnTap() {
    // Starts a conversation when idle, interrupts while the assistant is speaking.
    Application::GetInstance().ToggleChatState();
}

void DeskDisplay::StartTouch(i2c_master_bus_handle_t bus) {
    if (i2c_master_probe(bus, kTouchAddress, 100) != ESP_OK) {
        ESP_LOGW(TAG, "No touch controller at 0x%02x; use the BOOT button", kTouchAddress);
        return;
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
    bool down = false;
    int start_x = 0, start_y = 0, x = 0, y = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(25));
        const uint8_t reg = 0x02;
        uint8_t raw[5] = {};
        // A failed read counts as "no finger": some controllers sleep despite the setting.
        const bool ok =
            i2c_master_transmit_receive(self->touch_, &reg, 1, raw, sizeof(raw), 20) == ESP_OK;
        const int fingers = ok ? (raw[0] & 0x0F) : 0;
        if (fingers == 1) {
            x = ((raw[1] & 0x0F) << 8) | raw[2];
            y = ((raw[3] & 0x0F) << 8) | raw[4];
            if (!down) {
                down = true;
                start_x = x;
                start_y = y;
            }
        } else if (down) {
            down = false;
            const int dx = x - start_x;
            const int dy = y - start_y;
            if (std::abs(dx) >= kSwipePixels && std::abs(dx) > std::abs(dy)) {
                self->OnSwipe(dx < 0 ? 1 : -1);
            } else if (std::abs(dx) <= kTapPixels && std::abs(dy) <= kTapPixels) {
                self->OnTap();
            }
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
    out.next = JsonString(root.get(), "next");
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, cJSON_GetObjectItem(root.get(), "tasks")) {
        if (out.tasks.size() >= kTaskRows) {
            break;
        }
        out.tasks.push_back({JsonString(item, "title"), JsonString(item, "state")});
    }
    cJSON_ArrayForEach(item, cJSON_GetObjectItem(root.get(), "projects")) {
        if (out.projects.size() >= 8) {
            break;
        }
        Project project;
        project.name = JsonString(item, "name");
        project.waiting = JsonString(item, "waiting");
        project.doing = JsonString(item, "doing");
        project.done = JsonInt(item, "done");
        project.total = JsonInt(item, "total");
        out.projects.push_back(std::move(project));
    }
    out.valid = true;
    return true;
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
