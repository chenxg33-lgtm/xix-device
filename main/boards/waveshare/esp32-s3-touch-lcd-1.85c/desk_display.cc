#include "desk_display.h"

#include "application.h"
#include "audio/wake_words/wake_model_store.h"
#include "audio_codec.h"
#include "backlight.h"
#include "board.h"
#include "cjson_utils.h"
#include "lvgl_theme.h"
#include "mcp_server.h"
#include "ota.h"
#include "settings.h"
#include "system_info.h"
#include "wifi_board.h"

#include <driver/usb_serial_jtag.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <wifi_manager.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>

#define TAG "DeskDisplay"

LV_FONT_DECLARE(font_desk_clock_84);
LV_FONT_DECLARE(font_desk_ui_20);

namespace {
constexpr uint32_t kText = 0xF2F4F7;
constexpr uint32_t kMuted = 0x8D95A3;
constexpr uint32_t kAmber = 0xF0B04A;
constexpr uint32_t kRed = 0xF07B6E;
constexpr uint32_t kGreen = 0x5AD78C;

constexpr int kPollSeconds = 30;
constexpr int64_t kStaleUs = 5LL * 60 * 1000 * 1000;
constexpr int64_t kReturnToClockUs = 60LL * 1000 * 1000;
// A conversation closes by itself after this much silence, and the panel goes dark later.
// Voice detection alone also fires on room noise, so speech must be loud enough too.
constexpr float kSpeechLevel = 0.5f;
constexpr int64_t kSilenceUs = 10LL * 1000 * 1000;
constexpr int64_t kAnswerTimeoutUs = 30LL * 1000 * 1000;
// Loudness cannot tell the user from people talking nearby, so listening also ends when no words
// were recognized for this long: after being called, and after an answer.
constexpr int64_t kMaxListenUs = 30LL * 1000 * 1000;
constexpr int64_t kMaxFollowUpUs = 15LL * 1000 * 1000;
// Choices for how long the panel stays lit after the last touch or conversation. 0: always.
constexpr int kScreenOffSeconds[] = {15, 30, 60, 120, 300, 0};
// After a conversation that started on a dark panel or on the clock. The backlight then fades for
// up to 0.5 s.
constexpr int64_t kCalledOffUs = 100 * 1000;
// How long to wait for a last word before closing the conversation that turned the panel off.
constexpr int64_t kLastWordUs = 3 * 1000 * 1000;
constexpr size_t kMaxBody = 8 * 1024;

constexpr uint8_t kTouchAddress = 0x15;  // CST816
constexpr gpio_num_t kTouchSda = GPIO_NUM_1;
constexpr gpio_num_t kTouchScl = GPIO_NUM_3;
constexpr int kSwipePixels = 50;
constexpr int kTapPixels = 25;
constexpr int64_t kLongPressUs = 700 * 1000;
// How long a touch lights the panel while "do not disturb" is on.
constexpr int64_t kQuietLitUs = 5 * 1000 * 1000;
// Below this the panel cannot be told from one that is off, so it is never lit with less.
constexpr uint8_t kMinBrightness = 10;
constexpr int kSettingStep = 10;
// People tap again when the first tap seems to do nothing. That must not end the conversation.
constexpr int64_t kIgnoreCloseUs = 3 * 1000 * 1000;
constexpr int64_t kWifiConfirmUs = 5 * 1000 * 1000;
constexpr int kPixelsPerVolumeStep = 3;
constexpr int kMinVolume = 10;

// Text of a page lies between this distance from the top and from the bottom.
constexpr int kPanelTop = 74;

// Seconds for text to appear and to leave.
constexpr float kFadeIn = 0.24f;
constexpr float kFadeOut = 0.12f;

// The sphere needs a smooth rate; the resting ring moves slowly enough for a lower one, which
// leaves the CPU to the wake word engine.
constexpr int64_t kTalkFrameUs = 40 * 1000;
constexpr int64_t kRestFrameUs = 90 * 1000;

// Captions advance phrase by phrase at speaking pace. One unit is half a CJK character.
constexpr int kLineUnits = 17;
constexpr int kPhraseMinUnits = 14;
constexpr int kPhraseMaxUnits = kLineUnits * 3;
constexpr int64_t kUnitUs = 110 * 1000;
constexpr int64_t kLastPhraseHoldUs = 2500 * 1000;

// Latest block loudness and its time, index 0 microphone, 1 speaker.
std::atomic<uint32_t> g_audio_mean[2];
std::atomic<uint32_t> g_audio_ms[2];

size_t CharLength(uint8_t lead) { return lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4; }

int TextUnits(const std::string& text) {
    int units = 0;
    for (size_t i = 0; i < text.size(); i += CharLength(text[i])) {
        units += CharLength(text[i]) >= 3 ? 2 : 1;
    }
    return units;
}

// Cuts to at most max_units and marks the cut.
std::string Shorten(const std::string& text, int max_units) {
    if (TextUnits(text) <= max_units) {
        return text;
    }
    std::string out;
    int units = 0;
    for (size_t i = 0; i < text.size();) {
        const size_t length = CharLength(text[i]);
        units += length >= 3 ? 2 : 1;
        if (units > max_units - 2) {
            break;
        }
        out.append(text, i, length);
        i += length;
    }
    return out + "...";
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

lv_obj_t* MakeDot(lv_obj_t* parent, int size, float degrees, int radius, int center) {
    const float angle = degrees * 3.14159265f / 180;
    auto dot = lv_obj_create(parent);
    lv_obj_set_size(dot, size, size);
    lv_obj_set_pos(dot, center + std::lround(std::cos(angle) * radius) - size / 2,
                   center + std::lround(std::sin(angle) * radius) - size / 2);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(kText), 0);
    return dot;
}

void SetColor(lv_obj_t* label, uint32_t color) {
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
}

int JsonInt(const cJSON* object, const char* key) {
    auto item = cJSON_GetObjectItem(object, key);
    return cJSON_IsNumber(item) ? std::max(0, item->valueint) : 0;
}

// Diagnostics: where the time of a frame goes. Only touched by the LVGL task.
int64_t g_diag_refresh_us = 0, g_diag_wait_us = 0;
int g_diag_refreshes = 0;

void DiagDisplayEvent(lv_event_t* e) {
    static int64_t refresh_start = 0, wait_start = 0;
    const int64_t now = esp_timer_get_time();
    switch (lv_event_get_code(e)) {
        case LV_EVENT_REFR_START:
            refresh_start = now;
            break;
        case LV_EVENT_REFR_READY:
            g_diag_refresh_us += now - refresh_start;
            ++g_diag_refreshes;
            break;
        case LV_EVENT_FLUSH_WAIT_START:
            wait_start = now;
            break;
        case LV_EVENT_FLUSH_WAIT_FINISH:
            g_diag_wait_us += now - wait_start;
            break;
        default:
            break;
    }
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
    if (!playback) {
        UsbMic::Feed(data, samples);
        PcLink::Feed(data, samples);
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

// Holds the text of a page. Fading redraws the whole object, so it is no larger than needed.
lv_obj_t* DeskDisplay::MakePanel(lv_obj_t* parent) {
    auto panel = MakeLayer(parent, false);
    lv_obj_set_size(panel, 270, height_ - 2 * kPanelTop);
    lv_obj_set_pos(panel, (width_ - 270) / 2, kPanelTop);
    return panel;
}

lv_obj_t* DeskDisplay::MakeLabel(lv_obj_t* parent, int width, int height, int y, uint32_t color) {
    auto label = lv_label_create(parent);
    lv_label_set_text(label, "");
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    // LONG_DOT only truncates when the height is fixed.
    lv_obj_set_size(label, width, height);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(label, 0, 0);
    SetColor(label, color);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
    return label;
}

lv_obj_t* DeskDisplay::MakeSmallLabel(lv_obj_t* parent, int y, uint32_t color) {
    auto label = MakeLabel(parent, 230, 28, y, color);
    lv_obj_set_style_text_font(label, &font_desk_ui_20, 0);
    return label;
}

lv_obj_t* DeskDisplay::MakeBigNumber(lv_obj_t* parent, int y) {
    auto label = lv_label_create(parent);
    lv_label_set_text(label, "");
    lv_obj_set_style_text_font(label, &font_desk_clock_84, 0);
    SetColor(label, kText);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
    return label;
}

// Page dots follow the lower rim, item dots the right one.
void DeskDisplay::MakeDots() {
    auto layer = MakeLayer(root_, false);
    for (auto& dot : page_dots_) {
        dot = MakeDot(layer, 6, 0, 143, width_ / 2);
    }
    for (int i = 0; i < kMaxItems; ++i) {
        // Positioned by RenderData, which knows how many there are.
        item_dots_[i] = MakeDot(layer, 6, 0, 143, width_ / 2);
    }
    dots_fade_.obj = layer;
    dots_fade_.from_y = 0;
}

void DeskDisplay::BuildPages() {
    for (auto& fade : page_fade_) {
        fade.obj = MakePanel(root_);
        fade.from_y = 0;
    }

    auto page = page_fade_[static_cast<int>(Page::kClock)].obj;
    clock_ = MakeBigNumber(page, 118 - kPanelTop);
    lv_label_set_text(clock_, "--:--");
    clock_line_ = MakeSmallLabel(page, 224 - kPanelTop, kMuted);

    page = page_fade_[static_cast<int>(Page::kBoard)].obj;
    board_count_ = MakeBigNumber(page, 110 - kPanelTop);
    board_label_ = MakeSmallLabel(page, 204 - kPanelTop, kAmber);
    board_line_ = MakeSmallLabel(page, 248 - kPanelTop, kMuted);

    page = page_fade_[static_cast<int>(Page::kTasks)].obj;
    task_state_ = MakeSmallLabel(page, 84 - kPanelTop, kAmber);
    task_title_ = MakeLabel(page, 264, LV_SIZE_CONTENT, 0, kText);

    page = page_fade_[static_cast<int>(Page::kProject)].obj;
    project_stage_ = MakeSmallLabel(page, 84 - kPanelTop, kMuted);
    project_name_ = MakeLabel(page, 264, LV_SIZE_CONTENT, 0, kText);
    project_line_ = MakeSmallLabel(page, 250 - kPanelTop, kMuted);

    page = page_fade_[static_cast<int>(Page::kPc)].obj;
    SetTitle(MakeLabel(page, 264, LV_SIZE_CONTENT, 0, kText), "电脑");
    pc_line_ = MakeSmallLabel(page, 206 - kPanelTop, kMuted);

    page = page_fade_[static_cast<int>(Page::kSettings)].obj;
    SetTitle(MakeLabel(page, 264, LV_SIZE_CONTENT, 0, kText), "设置");
    SetText(MakeSmallLabel(page, 206 - kPanelTop, kMuted), "点一下打开");

    static const struct {
        Page page;
        const char* name;
    } kNumbers[3] = {
        {Page::kVolume, "音量"}, {Page::kBrightness, "亮度"}, {Page::kScreenOff, "息屏时间"}};
    for (int i = 0; i < 3; ++i) {
        page = page_fade_[static_cast<int>(kNumbers[i].page)].obj;
        SetText(MakeSmallLabel(page, 84 - kPanelTop, kMuted), kNumbers[i].name);
        setting_values_[i] = MakeBigNumber(page, 130 - kPanelTop);
        // The outer thirds of the panel are the buttons, see TapSetting().
        for (const bool more : {false, true}) {
            auto sign = MakeLabel(page, 40, 44, 0, kMuted);
            SetText(sign, more ? "+" : "-");
            lv_obj_align(sign, more ? LV_ALIGN_RIGHT_MID : LV_ALIGN_LEFT_MID, 0, 0);
        }
    }
    setting_unit_ =
        MakeSmallLabel(page_fade_[static_cast<int>(Page::kScreenOff)].obj, 224 - kPanelTop, kMuted);

    page = page_fade_[static_cast<int>(Page::kQuiet)].obj;
    quiet_title_ = MakeLabel(page, 264, LV_SIZE_CONTENT, 0, kText);
    quiet_line_ = MakeSmallLabel(page, 206 - kPanelTop, kMuted);

    page = page_fade_[static_cast<int>(Page::kWakeWord)].obj;
    wake_title_ = MakeLabel(page, 264, LV_SIZE_CONTENT, 0, kText);
    wake_line_ = MakeSmallLabel(page, 206 - kPanelTop, kMuted);

    page = page_fade_[static_cast<int>(Page::kWifi)].obj;
    wifi_title_ = MakeLabel(page, 264, LV_SIZE_CONTENT, 0, kText);
    wifi_line_ = MakeSmallLabel(page, 206 - kPanelTop, kMuted);

    page = page_fade_[static_cast<int>(Page::kMic)].obj;
    mic_title_ = MakeLabel(page, 264, LV_SIZE_CONTENT, 0, kText);
    mic_line_ = MakeSmallLabel(page, 206 - kPanelTop, kMuted);

    page = page_fade_[static_cast<int>(Page::kPcStats)].obj;
    static const struct {
        const char* name;
        uint32_t color;
    } kRows[3] = {{"CPU", 0x3CE1EB}, {"内存", 0x5C94FF}, {"显卡", 0xB282FF}};
    for (int i = 0; i < 3; ++i) {
        const int y = 122 - kPanelTop + i * 58;
        auto name = MakeLabel(page, 80, 28, 0, kRows[i].color);
        lv_obj_set_style_text_font(name, &font_desk_ui_20, 0);
        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_align(name, LV_ALIGN_TOP_LEFT, 58, y - 14);
        SetText(name, kRows[i].name);
        pc_values_[i] = MakeLabel(page, 100, 44, 0, kText);
        lv_obj_set_style_text_align(pc_values_[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_align(pc_values_[i], LV_ALIGN_TOP_RIGHT, -58, y - 21);
    }

    MakeDots();
    caption_ = MakeLabel(root_, 264, LV_SIZE_CONTENT, 0, kText);
    caption_fade_.obj = caption_;
    notice_ = MakeLabel(root_, 264, 220, 74, kText);
    notice_fade_.obj = notice_;
    // Choosing a network: scanning the code joins the board's hotspot, whose page lists networks.
    auto setup = MakeLayer(root_, false);
    SetText(MakeSmallLabel(setup, 46, kText), "扫码选 Wi-Fi");
    auto frame = lv_obj_create(setup);
    lv_obj_set_size(frame, 172, 172);
    lv_obj_align(frame, LV_ALIGN_TOP_MID, 0, 82);
    lv_obj_set_style_bg_color(frame, lv_color_white(), 0);
    lv_obj_set_style_border_width(frame, 0, 0);
    lv_obj_set_style_radius(frame, 10, 0);
    lv_obj_set_style_pad_all(frame, 0, 0);
    lv_obj_set_scrollbar_mode(frame, LV_SCROLLBAR_MODE_OFF);
    setup_code_ = lv_qrcode_create(frame);
    lv_qrcode_set_size(setup_code_, 145);
    lv_qrcode_set_dark_color(setup_code_, lv_color_black());
    lv_qrcode_set_light_color(setup_code_, lv_color_white());
    lv_obj_center(setup_code_);
    setup_name_ = MakeSmallLabel(setup, 262, kText);
    setup_line_ = MakeSmallLabel(setup, 290, kMuted);
    setup_fade_.obj = setup;
    setup_fade_.from_y = 0;

    auto layer = MakePanel(root_);
    volume_ = MakeBigNumber(layer, 118 - kPanelTop);
    SetText(MakeSmallLabel(layer, 224 - kPanelTop, kMuted), "音量");
    volume_fade_.obj = layer;
    volume_fade_.from_y = 0;

    for (auto fade : {&caption_fade_, &notice_fade_, &setup_fade_, &volume_fade_, &dots_fade_}) {
        SetHidden(fade->obj, true);
    }
    for (auto& fade : page_fade_) {
        SetHidden(fade.obj, true);
    }
}

// Narrows the label until its lines come out about equally long, and centres it on the panel.
void DeskDisplay::SetTitle(lv_obj_t* label, const std::string& text) {
    const std::string shown = Shorten(text, kPhraseMaxUnits - 1);
    if (shown == lv_label_get_text(label)) {
        return;
    }
    const auto font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    lv_point_t size;
    lv_text_get_size(&size, shown.c_str(), font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    const int full = size.x;
    const int lines = std::clamp((full + 255) / 256, 1, 3);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    // Half a character of slack, or rounding would push the last one onto a line of its own.
    lv_obj_set_width(label, lines == 1 ? 270 : std::min(270, full / lines + 30));
    lv_label_set_text(label, shown.c_str());
    lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
}

void DeskDisplay::Fader::Step(float dt) {
    if (obj == nullptr || !moving()) {
        return;
    }
    shown = want ? std::min(1.0f, shown + dt / kFadeIn) : std::max(0.0f, shown - dt / kFadeOut);
    SetHidden(obj, shown <= 0);
    const float ease = shown * shown * (3 - 2 * shown);
    // Text rises into place and keeps rising as it leaves.
    const float offset = want ? 1 - ease : ease - 1;
    lv_obj_set_style_opa(obj, static_cast<lv_opa_t>(ease * 255), 0);
    lv_obj_set_style_translate_x(obj, std::lround(offset * from_x), 0);
    lv_obj_set_style_translate_y(obj, std::lround(offset * from_y), 0);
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
            lv_display_add_event_cb(display_, DiagDisplayEvent, LV_EVENT_ALL, nullptr);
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
    pc_.Start();
    mic_.Start();
    if (Settings("display", false).GetInt("brightness", 100) < kMinBrightness) {
        Board::GetInstance().GetBacklight()->SetBrightness(kMinBrightness, true);
    }
    McpServer::GetInstance().AddTool(
        "self.screen.turn_off",
        "Turn the screen off now and end the conversation. Use it when the user asks for a dark "
        "screen (息屏, 关屏). Saying the assistant's name or touching the screen lights it again.",
        PropertyList(), [this](const PropertyList&) -> ReturnValue {
            DisplayLockGuard lock(this);
            Sleep();
            return true;
        });
    screen_off_s_ = Settings("desk", false).GetInt("off_s", screen_off_s_);
    // Survives a restart, which may happen at night without anyone noticing.
    quiet_ = Settings("desk", false).GetInt("quiet") != 0;
    Application::GetInstance().IgnoreWakeWord(quiet_);
    if (xTaskCreate(FetchTask, "desk_fetch", 6144, this, 2, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the data task");
    }
}

// Runs in the LVGL task, which already holds the display lock.
void DeskDisplay::Animate() {
    const int64_t now = esp_timer_get_time();
    UpdateSession(now);
    if (!UpdateScreenPower(now)) {
        return;
    }
    const auto state = Application::GetInstance().GetDeviceState();
    const bool resting = state == kDeviceStateIdle || !system_text_.empty();
    bool fading = caption_fade_.moving() || notice_fade_.moving() || setup_fade_.moving() ||
                  volume_fade_.moving() || dots_fade_.moving();
    for (const auto& fade : page_fade_) {
        fading |= fade.moving();
    }
    // Every page without a gauge of its own shows what the computer hears.
    const bool mic_ring =
        resting && volume_until_us_ == 0 && MicOn() &&
        (On(Page::kClock) || On(Page::kPc) || On(Page::kSettings) || On(Page::kMic));
    const bool lively = !resting || mic_ring || fading || now < volume_until_us_ ||
                        now - page_changed_us_ < 1500 * 1000;
    if (now - last_frame_us_ < (lively ? kTalkFrameUs : kRestFrameUs)) {
        return;
    }
    const float dt = last_frame_us_ == 0 ? 0.04f : (now - last_frame_us_) / 1e6f;
    last_frame_us_ = now;
    RenderCaption();
    // The cap only guards against a stall: a slow frame must not stretch the transition.
    const float fade_dt = std::min(dt, 0.12f);
    // A page waits for the one before it, and for the conversation, to clear the panel.
    bool leaving = !caption_fade_.want && caption_fade_.shown > 0;
    for (auto& fade : page_fade_) {
        if (!fade.want) {
            fade.Step(fade_dt);
            leaving |= fade.shown > 0;
        }
    }
    for (auto fade : {&caption_fade_, &notice_fade_, &setup_fade_, &volume_fade_, &dots_fade_}) {
        fade->Step(fade_dt);
    }
    for (auto& fade : page_fade_) {
        if (fade.want && !leaving) {
            fade.Step(fade_dt);
        }
    }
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
        mic_level_ = level;
    }
    float fill = -1;
    if (volume_until_us_ != 0) {
        fill = volume_value_ / 100.0f;
    } else if (resting && SettingFill() >= 0) {
        fill = SettingFill();
    } else if (resting && page_ == static_cast<int>(Page::kProject) && !data_.projects.empty()) {
        const auto& project = data_.projects[item_index_];
        fill = project.total > 0 ? std::min(1.0f, project.done / float(project.total)) : 0.0f;
    }
    orb_->SetMode(mode);
    orb_->SetLevel(level);
    orb_->SetRingFill(fill);
    if (resting && fill < 0 && page_ == static_cast<int>(Page::kBoard)) {
        orb_->SetRingShares(data_.waiting, data_.doing, data_.stuck);
    } else if (mic_ring || (resting && fill < 0 && On(Page::kMic))) {
        orb_->SetRingMic(mic_ring);
        level = mic_ring ? ReadLevel(false) : 0;
        orb_->SetLevel(level);
    } else if (resting && fill < 0 && On(Page::kPcStats)) {
        const auto stats = pc_.stats();
        const float scale = stats.fresh ? 0.01f : 0.0f;
        orb_->SetRingGauges(stats.cpu * scale, stats.memory * scale, stats.gpu * scale);
    } else {
        orb_->SetRingShares(0, 0, 0);
    }
    orb_->SetVeil(caption_fade_.want && !resting ? caption_half_height_ : 0);
    orb_->SetTouch(touch_down_, touch_x_, touch_y_);
    const int64_t step_start = esp_timer_get_time();
    orb_->Step(dt);
    static int frames = 0;
    static int64_t step_us = 0, gap_max = 0, gap_sum = 0;
    step_us += esp_timer_get_time() - step_start;
    gap_sum += static_cast<int64_t>(dt * 1e6f);
    gap_max = std::max(gap_max, static_cast<int64_t>(dt * 1e6f));
    if (++frames == 50) {
        ESP_LOGI(TAG,
                 "diag: ui step avg=%d us, frame gap avg=%d max=%d ms, resting=%d, "
                 "refresh avg=%d us, of which waiting for the panel %d us, refreshes=%d",
                 int(step_us / frames), int(gap_sum / frames / 1000), int(gap_max / 1000), resting,
                 int(g_diag_refresh_us / std::max(g_diag_refreshes, 1)),
                 int(g_diag_wait_us / std::max(g_diag_refreshes, 1)), g_diag_refreshes);
        g_diag_refresh_us = g_diag_wait_us = 0;
        g_diag_refreshes = 0;
        frames = 0;
        step_us = gap_max = gap_sum = 0;
    }
    orb_->ForEachDirty([this](int x1, int y1, int x2, int y2) {
        const lv_area_t area = {x1, y1, x2, y2};
        lv_obj_invalidate_area(canvas_, &area);
    });
}

// Ends the conversation once nobody speaks any more.
void DeskDisplay::UpdateSession(int64_t now) {
    auto& app = Application::GetInstance();
    const auto state = app.GetDeviceState();
    if (quiet_ && (state == kDeviceStateListening || state == kDeviceStateSpeaking)) {
        // The first toggle interrupts an answer, the next one closes the channel.
        if (now - quiet_end_us_ > 1000 * 1000) {
            quiet_end_us_ = now;
            app.ToggleChatState();
        }
        return;
    }
    const bool listening = state == kDeviceStateListening;
    if (listening && !was_listening_) {
        listen_since_us_ = heard_us_ = now;
        mic_level_ = 0;
        follow_up_ = was_speaking_;
    }
    if (listening && sleep_ && (was_speaking_ || now - sleep_us_ > kLastWordUs)) {
        // The state changes later in the main task; do not toggle again before that.
        was_speaking_ = false;
        sleep_us_ = now;
        app.ToggleChatState();
        return;
    }
    was_listening_ = listening;
    was_speaking_ = state == kDeviceStateSpeaking;
    if (!listening) {
        return;
    }
    if (!thinking_ && app.IsVoiceDetected() && mic_level_ > kSpeechLevel) {
        heard_us_ = now;
    }
    if (now - heard_us_ > (thinking_ ? kAnswerTimeoutUs : kSilenceUs) ||
        (!thinking_ && now - listen_since_us_ > (follow_up_ ? kMaxFollowUpUs : kMaxListenUs))) {
        ESP_LOGI(TAG, "Nobody is speaking, ending the conversation");
        // The state changes later in the main task; do not toggle again before that.
        listen_since_us_ = heard_us_ = now;
        app.ToggleChatState();
    }
}

// Turns the backlight off when nothing happens and on again for a touch or a conversation.
// Returns whether there is anything to draw.
bool DeskDisplay::UpdateScreenPower(int64_t now) {
    // The load page is meant to be watched, for as long as the computer reports.
    // So does a microphone that is being recorded: nobody should forget that it is on.
    const bool watching = (On(Page::kPcStats) && pc_.stats().fresh) || UsbMic::Recording() ||
                          pc_.mic() == PcLink::Mic::kOn;
    const auto state = Application::GetInstance().GetDeviceState();
    const bool setup = state == kDeviceStateWifiConfiguring;
    const bool talking = state == kDeviceStateConnecting || state == kDeviceStateListening ||
                         state == kDeviceStateSpeaking;
    if (talking != talking_) {
        talking_ = talking;
        if (talking) {
            // Only a page that was opened by hand is worth going back to. A panel that is set to
            // stay lit shows the clock.
            called_dark_ = called_dark_ || dark_ || (page_ == 0 && screen_off_s_ > 0);
            sleep_ = false;
        } else {
            // Back to the page the conversation started on, for as long as after a touch.
            page_changed_us_ = now;
            ESP_LOGI(TAG, "Conversation over, %s", called_dark_ ? "going dark" : "staying lit");
        }
    }
    if (touch_down_) {
        sleep_ = false;
        called_dark_ = called_dark_ && talking;
    }
    const bool busy =
        watching || !system_text_.empty() || volume_until_us_ != 0 || state != kDeviceStateIdle;
    // Saying the name for a recording is not a call.
    Application::GetInstance().IgnoreWakeWord(
        quiet_ || (pc_.recording_names() && pc_.mic() == PcLink::Mic::kOn));
    if (active_us_ == 0 || touch_down_ || (busy && !quiet_) || setup) {
        active_us_ = now;
    }
    quiet_starting_ = quiet_starting_ && touch_down_;
    auto backlight = Board::GetInstance().GetBacklight();
    if (backlight == nullptr) {
        return true;
    }
    if (quiet_starting_) {
        active_us_ = now - kQuietLitUs - 1;
    }
    int64_t lit_us = screen_off_s_ * 1000LL * 1000;
    if (quiet_) {
        lit_us = kQuietLitUs;
    } else if (called_dark_ && !talking) {
        lit_us = kCalledOffUs;
    }
    const bool dark = (sleep_ && !setup) || (lit_us > 0 && now - active_us_ > lit_us);
    if (dark && !dark_) {
        dark_ = true;
        if (backlight->brightness() > 0) {
            lit_brightness_ = backlight->brightness();
        }
        backlight->SetBrightness(0);
    } else if (!dark && dark_) {
        dark_ = false;
        ESP_LOGI(TAG, "Lit by %s", touch_down_ ? "touch" : talking ? "conversation" : "other");
        last_frame_us_ = 0;
        backlight->SetBrightness(std::max(lit_brightness_, kMinBrightness));
    }
    if (dark_ && backlight->brightness() == 0) {
        // Wakes up on the clock. Not drawing also leaves the CPU to the wake word engine.
        if (page_ != 0) {
            SetPage(0, -1);
        }
        return false;
    }
    return true;
}

// Must be called with the display lock held.
void DeskDisplay::Refresh() {
    if (root_ == nullptr) {
        return;
    }
    const auto state = Application::GetInstance().GetDeviceState();
    if (state == kDeviceStateIdle || state == kDeviceStateSpeaking) {
        thinking_ = false;
    }

    // Errors and Wi-Fi setup instructions arrive as system messages and must stay readable.
    const bool setup = state == kDeviceStateWifiConfiguring && !setup_ssid_.empty();
    const bool notice = !system_text_.empty() && !setup;
    const bool volume = volume_until_us_ != 0;
    const bool idle = state == kDeviceStateIdle;
    for (int i = 0; i < kPageCount; ++i) {
        page_fade_[i].want = idle && !notice && !volume && i == page_;
    }
    dots_fade_.want = idle && !notice && !volume;
    setup_fade_.want = setup;
    notice_fade_.want = notice;
    if (notice) {
        // The instructions name a hotspot that is gone once a network has been chosen.
        SetText(notice_, state == kDeviceStateWifiConfiguring ? "正在连 Wi-Fi" : system_text_);
    }
    volume_fade_.want = volume && !notice && !setup;
    if (idle) {
        RenderClock();
        RenderPc();
        RenderSettings();
    }
    if (idle || setup) {
        RenderWifi();
    }
}

// Breaks an answer into phrases the way lyrics are, so that each one fits on the panel.
std::vector<DeskDisplay::Phrase> DeskDisplay::SplitPhrases(const std::string& text) {
    static const char* const kStops[] = {"。", "！", "？", "；", "\n", "!", "?", ";"};
    static const char* const kPauses[] = {"，", "、", "：", ",", ":"};
    static const char* const kSilent[] = {"。", "；", "，", "、", "：", ";", ",", ":", " "};
    std::vector<Phrase> phrases;
    std::string part;
    int units = 0;
    int64_t end_us = 0;
    auto flush = [&]() {
        while (!part.empty() && part.front() == ' ') {
            part.erase(0, 1);
        }
        // The break already shows the pause; only questions and exclamations keep their mark.
        for (bool trimmed = true; trimmed;) {
            trimmed = false;
            for (const std::string mark : kSilent) {
                if (part.size() >= mark.size() &&
                    part.compare(part.size() - mark.size(), mark.size(), mark) == 0) {
                    part.resize(part.size() - mark.size());
                    trimmed = true;
                }
            }
        }
        end_us += units * kUnitUs;
        if (!part.empty()) {
            phrases.push_back({std::move(part), end_us});
        }
        part.clear();
        units = 0;
    };
    for (size_t i = 0; i < text.size();) {
        const size_t length = CharLength(text[i]);
        const std::string character = text.substr(i, length);
        i += length;
        const auto is = [&](const char* mark) { return character == mark; };
        const bool stop = std::any_of(std::begin(kStops), std::end(kStops), is);
        const bool pause = std::any_of(std::begin(kPauses), std::end(kPauses), is);
        if (character != "\n") {
            part += character;
        }
        units += length >= 3 ? 2 : 1;
        // A dot or comma inside a number or a word is not a pause.
        const bool inside = length == 1 && character != " " && i < text.size() &&
                            std::isalnum(static_cast<unsigned char>(text[i]));
        if ((stop && !inside) || (pause && !inside && units >= kPhraseMinUnits) ||
            (character == " " && units >= kLineUnits * 2) || units >= kPhraseMaxUnits - 2) {
            flush();
        }
    }
    flush();
    return phrases;
}

void DeskDisplay::SetCaption(const std::string& text, bool from_user) {
    phrases_ = SplitPhrases(text);
    caption_from_user_ = from_user;
    caption_start_us_ = esp_timer_get_time();
}

// Picks the words for this moment. A change fades the old words out before the new ones appear.
void DeskDisplay::RenderCaption() {
    if (caption_ == nullptr) {
        return;
    }
    const auto state = Application::GetInstance().GetDeviceState();
    std::string text;
    uint32_t color = kText;
    if (state == kDeviceStateIdle || !system_text_.empty()) {
        // Nothing: the pages take over.
    } else if (phrases_.empty()) {
        // The sphere alone did not make clear that it is the user's turn.
        // Connecting already records, so to the user it is the same as listening.
        const bool hearing = state == kDeviceStateListening || state == kDeviceStateConnecting;
        text = hearing ? "在听" : state == kDeviceStateSpeaking ? "" : status_;
    } else {
        const int64_t elapsed = esp_timer_get_time() - caption_start_us_;
        size_t index = 0;
        while (index + 1 < phrases_.size() && elapsed >= phrases_[index].end_us) {
            ++index;
        }
        // The last words stay while they are being answered or spoken, then make way.
        const bool done = elapsed > phrases_.back().end_us + kLastPhraseHoldUs;
        if (!done || thinking_ || state == kDeviceStateSpeaking) {
            text = phrases_[index].text;
        }
        color = caption_from_user_ ? kMuted : kText;
    }

    if (text == caption_text_ && color == caption_color_) {
        caption_fade_.want = !text.empty();
    } else if (caption_fade_.shown > 0) {
        caption_fade_.want = false;
    } else {
        caption_text_ = text;
        caption_color_ = color;
        if (!text.empty()) {
            SetTitle(caption_, text);
            SetColor(caption_, color);
            lv_obj_update_layout(caption_);
            caption_half_height_ = lv_obj_get_height(caption_) / 2;
        }
        caption_fade_.want = !text.empty();
    }
}

void DeskDisplay::RenderPc() {
    const auto stats = pc_.stats();
    const auto state = mic_.state();
    const auto wireless = pc_.mic();
    const bool mic = MicOn();
    char text[48];
    if (stats.fresh) {
        snprintf(text, sizeof(text), "麦克风%s    CPU %d%%", mic ? "开" : "关", stats.cpu);
    } else {
        snprintf(text, sizeof(text), "%s", mic ? "麦克风开" : "电脑未连上");
    }
    SetText(pc_line_, text);
    SetTitle(mic_title_, mic ? "麦克风已开" : "麦克风已关");
    SetColor(mic_title_, mic ? kGreen : kText);
    std::string line = "点一下打开";
    if (wireless == PcLink::Mic::kOn) {
        // Says who is listening.
        line = "发给 " + pc_.name();
    } else if (wireless == PcLink::Mic::kNoCable) {
        line = "电脑要先装驱动";
    } else if (mic) {
        line = "点一下关";
    } else if (state == UsbMic::State::kConnecting) {
        line = "连接中";
    } else if (state == UsbMic::State::kNoComputer || wireless == PcLink::Mic::kNoComputer) {
        line = "没连上电脑";
    }
    SetText(mic_line_, line);
    const int values[3] = {stats.cpu, stats.memory, stats.gpu};
    for (int i = 0; i < 3; ++i) {
        // Negative: this computer cannot report it.
        snprintf(text, sizeof(text), "%d%%", values[i]);
        SetText(pc_values_[i], stats.fresh && values[i] >= 0 ? text : "-");
    }
}

void DeskDisplay::RenderWifi() {
    const bool confirm = esp_timer_get_time() < wifi_confirm_until_us_;
    SetTitle(wifi_title_, confirm              ? "换 Wi-Fi？"
                          : wifi_ssid_.empty() ? "Wi-Fi 未连上"
                                               : wifi_ssid_);
    SetText(wifi_line_, confirm ? "再点一下确认" : "点一下换 Wi-Fi");
    if (setup_ssid_.empty()) {
        return;
    }
    if (setup_shown_ != setup_ssid_) {
        setup_shown_ = setup_ssid_;
        const std::string code = "WIFI:T:nopass;S:" + setup_ssid_ + ";;";
        lv_qrcode_update(setup_code_, code.data(), code.size());
        SetText(setup_name_, setup_ssid_);
    }
    // The hotspot opens its page by itself on most phones; the address is for the others.
    SetText(setup_line_, confirm ? "再点一下退出" : "192.168.4.1");
}

void DeskDisplay::RenderSettings() {
    auto& board = Board::GetInstance();
    if (On(Page::kVolume)) {
        SetText(setting_values_[0], std::to_string(board.GetAudioCodec()->output_volume()));
    } else if (On(Page::kBrightness) && !dark_) {
        SetText(setting_values_[1],
                std::to_string(Settings("display", false).GetInt("brightness", 75)));
    } else if (On(Page::kScreenOff)) {
        const bool minutes = screen_off_s_ >= 60;
        SetText(setting_values_[2], screen_off_s_ == 0 ? "-"
                                    : minutes          ? std::to_string(screen_off_s_ / 60)
                                                       : std::to_string(screen_off_s_));
        SetText(setting_unit_, screen_off_s_ == 0 ? "不息屏" : minutes ? "分钟" : "秒");
    } else if (On(Page::kQuiet)) {
        SetTitle(quiet_title_, quiet_ ? "勿扰已开" : "勿扰已关");
        SetText(quiet_line_, quiet_ ? "点一下关" : "点一下打开");
    } else if (On(Page::kWakeWord)) {
        RenderWakeWord();
    }
}

void DeskDisplay::RenderWakeWord() {
    const int own = WakeModelStore::GetInstance().count();
    const bool confirm = esp_timer_get_time() < wake_confirm_until_us_;
    const auto model = pc_.model();
    uint32_t color = kMuted;
    std::string line = own > 0 ? "点一下退回上一个" : "用电脑上的程序训练";
    if (model == PcLink::Model::kReceiving) {
        line = "正在装 " + std::to_string(pc_.model_percent()) + "%";
    } else if (model == PcLink::Model::kOffered) {
        line = "有新的 点一下装上";
        color = kGreen;
    } else if (confirm) {
        line = "再点一下确认";
    } else if (model == PcLink::Model::kFailed) {
        line = "没装上 在电脑上重试";
        color = kRed;
    }
    SetTitle(wake_title_, own > 0 ? "自己训练的唤醒词" : "自带的唤醒词");
    SetText(wake_line_, line);
    SetColor(wake_line_, color);
}

// Only a tap here installs what the computer offers.
void DeskDisplay::TapWakeWord() {
    const int64_t now = esp_timer_get_time();
    const auto model = pc_.model();
    if (model == PcLink::Model::kOffered) {
        pc_.AcceptModel();
    } else if (model != PcLink::Model::kReceiving && WakeModelStore::GetInstance().count() > 0) {
        if (now < wake_confirm_until_us_) {
            wake_confirm_until_us_ = 0;
            WakeModelStore::GetInstance().Revert();
        } else {
            wake_confirm_until_us_ = now + kWifiConfirmUs;
        }
    }
}

float DeskDisplay::SettingFill() const {
    if (On(Page::kVolume)) {
        return Board::GetInstance().GetAudioCodec()->output_volume() / 100.0f;
    }
    if (On(Page::kBrightness)) {
        return Board::GetInstance().GetBacklight()->brightness() / 100.0f;
    }
    if (On(Page::kScreenOff)) {
        const auto choice =
            std::find(std::begin(kScreenOffSeconds), std::end(kScreenOffSeconds), screen_off_s_);
        const float count = std::size(kScreenOffSeconds);
        return std::min(1.0f, (choice - std::begin(kScreenOffSeconds) + 1) / count);
    }
    return -1;
}

// Changes the setting on screen: left is less, right is more. Returns false on other pages.
// The display lock must be held.
bool DeskDisplay::TapSetting(int x) {
    const int step = x < width_ / 3 ? -1 : x > width_ * 2 / 3 ? 1 : 0;
    auto& board = Board::GetInstance();
    // To the next multiple of the step, whatever a voice command had set.
    const auto next = [step](int value, int low) {
        const int multiple =
            step > 0 ? value / kSettingStep + 1 : (value + kSettingStep - 1) / kSettingStep - 1;
        return std::clamp(multiple * kSettingStep, low, 100);
    };
    if (On(Page::kVolume)) {
        if (step != 0) {
            auto codec = board.GetAudioCodec();
            codec->SetOutputVolume(next(codec->output_volume(), kMinVolume));
        }
    } else if (On(Page::kBrightness)) {
        if (step != 0) {
            const int value = Settings("display", false).GetInt("brightness", 75);
            board.GetBacklight()->SetBrightness(next(value, kMinBrightness), true);
        }
    } else if (On(Page::kScreenOff)) {
        const int last = std::size(kScreenOffSeconds) - 1;
        const auto choice =
            std::find(std::begin(kScreenOffSeconds), std::end(kScreenOffSeconds), screen_off_s_);
        const int index = std::min<int>(choice - std::begin(kScreenOffSeconds), last);
        if (step != 0) {
            screen_off_s_ = kScreenOffSeconds[std::clamp(index + step, 0, last)];
            Settings("desk", true).SetInt("off_s", screen_off_s_);
        }
    } else if (On(Page::kQuiet)) {
        SetQuiet(!quiet_);
        return true;
    } else if (On(Page::kWakeWord)) {
        TapWakeWord();
    } else {
        return false;
    }
    page_changed_us_ = esp_timer_get_time();
    RenderSettings();
    return true;
}

// The display lock must be held.
void DeskDisplay::Sleep() {
    ESP_LOGI(TAG, "Screen off");
    sleep_ = true;
    sleep_us_ = esp_timer_get_time();
}

// Through the cable when there is a computer at its other end, otherwise over Wi-Fi.
void DeskDisplay::ToggleMic() {
    const auto state = mic_.state();
    const bool wired = state == UsbMic::State::kOn || state == UsbMic::State::kConnecting;
    // Names are recorded over Wi-Fi: Windows changes the sound of a USB microphone.
    if (wired || (pc_.mic() != PcLink::Mic::kOn && !pc_.recording_names() &&
                  usb_serial_jtag_is_connected())) {
        pc_.StopMic();
        mic_.Toggle();
    } else {
        pc_.ToggleMic();
    }
}

// Must be called without the display lock: the Wi-Fi manager's callbacks take it.
void DeskDisplay::ReadWifi() {
    auto& wifi = WifiManager::GetInstance();
    const std::string setup = wifi.IsInitialized() ? wifi.GetApSsid() : "";
    const std::string ssid = setup.empty() && wifi.IsConnected() ? wifi.GetSsid() : "";
    DisplayLockGuard lock(this);
    if (setup != setup_ssid_) {
        wifi_confirm_until_us_ = 0;
    }
    setup_ssid_ = setup;
    wifi_ssid_ = ssid;
}

// Offers other networks, or leaves that offer. Returns false when the tap means something else.
bool DeskDisplay::TapWifi() {
    const bool setup = Application::GetInstance().GetDeviceState() == kDeviceStateWifiConfiguring;
    {
        DisplayLockGuard lock(this);
        const bool idle = Application::GetInstance().GetDeviceState() == kDeviceStateIdle &&
                          system_text_.empty() && On(Page::kWifi);
        if (!setup && !idle) {
            return false;
        }
        const int64_t now = esp_timer_get_time();
        page_changed_us_ = now;
        if (now >= wifi_confirm_until_us_) {
            wifi_confirm_until_us_ = now + kWifiConfirmUs;
            RenderWifi();
            return true;
        }
        wifi_confirm_until_us_ = 0;
        RenderWifi();
    }
    if (setup) {
        // Goes back to the networks it knows. Stopping the web server takes a moment.
        xTaskCreate(
            [](void*) {
                WifiManager::GetInstance().StopConfigAp();
                vTaskDelete(nullptr);
            },
            "wifi_leave", 4096, nullptr, 3, nullptr);
    } else {
        static_cast<WifiBoard&>(Board::GetInstance()).EnterWifiConfigMode();
    }
    return true;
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
    if (quiet_) {
        line = "勿扰中 长按恢复";
    } else if (!data_.valid || now_us - last_ok_us_ > kStaleUs) {
        line = "Iris 未连上";
    } else if (data_.waiting > 0) {
        line = std::to_string(data_.waiting) + " 件等你";
        color = kAmber;
    }
    SetText(clock_line_, line);
    SetColor(clock_line_, color);

    // Go back to the clock after a while so the desk view is predictable.
    const bool watching = On(Page::kPcStats) && pc_.stats().fresh;
    if (wifi_confirm_until_us_ != 0 && now_us > wifi_confirm_until_us_) {
        wifi_confirm_until_us_ = 0;
        RenderWifi();
    }
    if (page_ != 0 && !watching && now_us - page_changed_us_ > kReturnToClockUs) {
        SetPage(0, -1);
    }
}

int DeskDisplay::ItemCount() const {
    const size_t count = page_ == static_cast<int>(Page::kTasks)     ? data_.tasks.size()
                         : page_ == static_cast<int>(Page::kProject) ? data_.projects.size()
                                                                     : 0;
    return static_cast<int>(count);
}

DeskDisplay::PageGroup DeskDisplay::GroupOf(int page) {
    constexpr int kMic = static_cast<int>(Page::kMic), kVolume = static_cast<int>(Page::kVolume);
    if (page >= kVolume) {
        return {kVolume, kPageCount - kVolume, static_cast<int>(Page::kSettings)};
    }
    if (page >= kMic) {
        return {kMic, kVolume - kMic, static_cast<int>(Page::kPc)};
    }
    return {0, kMic, -1};
}

bool DeskDisplay::StepsItems() const {
    return Application::GetInstance().GetDeviceState() == kDeviceStateIdle &&
           system_text_.empty() && (ItemCount() > 0 || GroupOf(page_).parent >= 0);
}

void DeskDisplay::SetPage(int page, int direction) {
    page_fade_[page_].from_x = direction * 28;
    page_fade_[page_].from_y = 0;
    page_ = page;
    wifi_confirm_until_us_ = wake_confirm_until_us_ = 0;
    item_index_ = 0;
    page_fade_[page_].from_x = direction * 28;
    page_fade_[page_].from_y = 0;
    page_changed_us_ = esp_timer_get_time();
    RenderData();
    Refresh();
}

void DeskDisplay::RenderData() {
    const int count = ItemCount();
    item_index_ = std::clamp(item_index_, 0, std::max(0, count - 1));

    char text[64];
    snprintf(text, sizeof(text), "%d", data_.waiting);
    SetText(board_count_, data_.valid ? text : "-");
    SetText(board_label_, data_.valid ? "件等你" : "还没有数据");
    SetColor(board_label_, data_.waiting > 0 ? kAmber : kMuted);
    snprintf(text, sizeof(text), "在做 %d    卡住 %d", data_.doing, data_.stuck);
    SetText(board_line_, data_.valid ? text : "");

    // The page being left keeps its own item, so only the current page is redrawn.
    if (page_ == static_cast<int>(Page::kTasks)) {
        if (data_.tasks.empty()) {
            SetTitle(task_title_, data_.valid ? "没有待办" : "还没有数据");
            SetText(task_state_, "");
        } else {
            const auto& task = data_.tasks[item_index_];
            const bool stuck = task.state == "stuck", doing = task.state == "in_progress",
                       waiting = task.state == "waiting_me";
            SetTitle(task_title_, task.title);
            SetText(task_state_, stuck ? "卡住" : doing ? "在做" : waiting ? "等你" : "待办");
            SetColor(task_state_, stuck ? kRed : waiting ? kAmber : kMuted);
        }
    } else if (page_ == static_cast<int>(Page::kProject)) {
        if (data_.projects.empty()) {
            SetTitle(project_name_, data_.valid ? "没有进行中的项目" : "还没有数据");
            SetText(project_stage_, "");
            SetText(project_line_, "");
        } else {
            const auto& project = data_.projects[item_index_];
            SetTitle(project_name_, project.name);
            snprintf(text, sizeof(text), "%d/%d 段", project.done, project.total);
            SetText(project_stage_, project.total > 0 ? text : "");
            const bool waiting = project.waiting > 0;
            snprintf(text, sizeof(text), waiting ? "%d 件等你" : "%d 件在做",
                     waiting ? project.waiting : project.doing);
            SetText(project_line_, waiting || project.doing > 0 ? text : "");
            SetColor(project_line_, waiting ? kAmber : kMuted);
        }
    }

    const auto group = GroupOf(page_);
    const int first = group.first, shown = group.count;
    for (int i = 0; i < kPageCount; ++i) {
        const int place = i - first;
        SetHidden(page_dots_[i], place < 0 || place >= shown);
        const float angle = (90 - (place - (shown - 1) / 2.0f) * 6) * 3.14159265f / 180;
        lv_obj_set_pos(page_dots_[i], width_ / 2 + std::lround(std::cos(angle) * 143) - 3,
                       height_ / 2 + std::lround(std::sin(angle) * 143) - 3);
        lv_obj_set_style_bg_opa(page_dots_[i], i == page_ ? 230 : 70, 0);
    }
    const int dots = count > 1 ? std::min(count, kMaxItems) : 0;
    for (int i = 0; i < kMaxItems; ++i) {
        SetHidden(item_dots_[i], i >= dots);
        const float angle = (i - (dots - 1) / 2.0f) * 6 * 3.14159265f / 180;
        lv_obj_set_pos(item_dots_[i], width_ / 2 + std::lround(std::cos(angle) * 143) - 3,
                       height_ / 2 + std::lround(std::sin(angle) * 143) - 3);
        lv_obj_set_style_bg_opa(item_dots_[i], i == item_index_ ? 230 : 70, 0);
    }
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
        listen_since_us_ = heard_us_ = esp_timer_get_time();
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
    ReadWifi();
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
    const auto group = GroupOf(page_);
    const int place = (page_ - group.first + direction + group.count) % group.count;
    SetPage(group.first + place, direction);
}

// Up or down on the to-do and project pages: the next or previous item, sliding vertically.
void DeskDisplay::OnStep(int direction) {
    DisplayLockGuard lock(this);
    if (const int parent = GroupOf(page_).parent; parent >= 0) {
        if (direction < 0) {
            SetPage(parent, -1);
        }
        return;
    }
    const int count = ItemCount();
    if (count == 0) {
        return;
    }
    page_changed_us_ = esp_timer_get_time();
    if (count > 1) {
        item_index_ = (item_index_ + direction + count) % count;
        auto& fade = page_fade_[page_];
        fade.from_x = 0;
        fade.from_y = direction * 28;
        fade.shown = 0;
        RenderData();
    }
}

void DeskDisplay::OnTap(int x) {
    if (TapWifi()) {
        return;
    }
    auto& app = Application::GetInstance();
    std::string question;
    {
        DisplayLockGuard lock(this);
        const bool idle =
            Application::GetInstance().GetDeviceState() == kDeviceStateIdle && system_text_.empty();
        if (idle && On(Page::kPc)) {
            SetPage(static_cast<int>(Page::kMic), 1);
            return;
        }
        if (idle && On(Page::kSettings)) {
            SetPage(static_cast<int>(Page::kVolume), 1);
            return;
        }
        if (idle && TapSetting(x)) {
            return;
        }
        if (idle && On(Page::kMic)) {
            ToggleMic();
            page_changed_us_ = esp_timer_get_time();
            RenderPc();
            return;
        }
        if (quiet_) {
            return;
        }
        if (Application::GetInstance().GetDeviceState() == kDeviceStateListening && !follow_up_ &&
            esp_timer_get_time() - listen_since_us_ < kIgnoreCloseUs) {
            return;
        }
        if (StepsItems() && ItemCount() > 0) {
            question = page_ == static_cast<int>(Page::kTasks)
                           ? "说说这件事：" + data_.tasks[item_index_].title
                           : "说说这个项目的进展：" + data_.projects[item_index_].name;
        }
    }
    if (question.empty()) {
        // Starts a conversation when idle, interrupts while the assistant is speaking.
        ESP_LOGI(TAG, "Tap, state %d", static_cast<int>(app.GetDeviceState()));
        app.ToggleChatState();
    } else {
        // Sent to the server as if it had been said aloud.
        app.WakeWordInvoke(question);
    }
}

// The display lock must be held.
void DeskDisplay::SetQuiet(bool on) {
    ESP_LOGI(TAG, "Do not disturb: %s", on ? "on" : "off");
    quiet_ = quiet_starting_ = on;
    sleep_ = called_dark_ = false;
    Application::GetInstance().IgnoreWakeWord(on);
    Settings("desk", true).SetInt("quiet", on);
    SetPage(0, -1);
    Refresh();
    // Dark at once when it starts, lit when it ends.
    const int64_t now = esp_timer_get_time();
    active_us_ = on ? now - kQuietLitUs - 1 : now;
}

void DeskDisplay::OnVolumeDrag(int volume, bool done) {
    if (done) {
        // Saved once per gesture: every call writes to NVS.
        Board::GetInstance().GetAudioCodec()->SetOutputVolume(volume);
    }
    DisplayLockGuard lock(this);
    volume_value_ = volume;
    volume_until_us_ = esp_timer_get_time() + 1200 * 1000;
    SetText(volume_, std::to_string(volume));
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
    enum class Gesture { kNone, kPending, kLighting, kVolume, kDone };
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
                    self->OnTap(x);
                }
            }
            gesture = Gesture::kNone;
            self->touch_down_ = false;
            continue;
        }

        misses = 0;
        x = ((raw[1] & 0x0F) << 8) | raw[2];
        y = ((raw[3] & 0x0F) << 8) | raw[4];
        self->touch_x_ = x;
        self->touch_y_ = y;
        if (gesture == Gesture::kNone) {
            // The touch that lights a dark panel does nothing else, unless it is a long one.
            gesture = self->dark_ ? Gesture::kLighting : Gesture::kPending;
            start_x = x;
            start_y = y;
            start_us = esp_timer_get_time();
            start_volume = Board::GetInstance().GetAudioCodec()->output_volume();
        }
        self->touch_down_ = true;
        const int dx = x - start_x, dy = y - start_y;
        const bool still = std::abs(dx) <= kTapPixels && std::abs(dy) <= kTapPixels;
        if ((gesture == Gesture::kPending || gesture == Gesture::kLighting) && still &&
            esp_timer_get_time() - start_us >= kLongPressUs) {
            gesture = Gesture::kDone;
            DisplayLockGuard lock(self);
            self->SetQuiet(!self->quiet_);
        }
        if (gesture == Gesture::kPending) {
            const bool vertical = std::abs(dy) >= kSwipePixels && std::abs(dy) > std::abs(dx) * 2;
            bool steps_items = false;
            if (vertical) {
                DisplayLockGuard lock(self);
                steps_items = self->StepsItems();
            }
            if (vertical && steps_items) {
                gesture = Gesture::kDone;
                self->OnStep(dy < 0 ? 1 : -1);
            } else if (vertical) {
                gesture = Gesture::kVolume;
                start_y = y;
            }
        }
        if (gesture == Gesture::kVolume) {
            // Never drag down to silence: a muted assistant looks broken.
            volume =
                std::clamp(start_volume + (start_y - y) / kPixelsPerVolumeStep, kMinVolume, 100);
            self->OnVolumeDrag(volume, false);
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
    out.quiet = cJSON_IsTrue(cJSON_GetObjectItem(root.get(), "quiet"));
    out.quiet_rev = JsonInt(root.get(), "quiet_rev");
    out.next = JsonString(root.get(), "next");
    const cJSON* item = nullptr;
    cJSON_ArrayForEach (item, cJSON_GetObjectItem(root.get(), "tasks")) {
        if (out.tasks.size() >= kMaxItems) {
            break;
        }
        out.tasks.push_back({JsonString(item, "title"), JsonString(item, "state")});
    }
    cJSON_ArrayForEach (item, cJSON_GetObjectItem(root.get(), "projects")) {
        if (out.projects.size() >= kMaxItems) {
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

// Each change on the Iris devices page is applied once, so that it never undoes what is done on
// the device later.
bool DeskDisplay::IsNewSetting(const char* key, int rev) {
    Settings settings("desk", true);
    if (rev <= 0 || settings.GetInt(key) == rev) {
        return false;
    }
    settings.SetInt(key, rev);
    return true;
}

void DeskDisplay::ApplyVolume(const Data& data) {
    if (data.volume >= kMinVolume && data.volume <= 100 &&
        IsNewSetting("volume_rev", data.volume_rev)) {
        Board::GetInstance().GetAudioCodec()->SetOutputVolume(data.volume);
    }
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
    {
        DisplayLockGuard lock(this);
        http->SetHeader("X-Quiet", quiet_ ? "1" : "0");
    }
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
    const bool set_quiet = IsNewSetting("quiet_rev", fresh.quiet_rev);
    DisplayLockGuard lock(this);
    data_ = std::move(fresh);
    last_ok_us_ = esp_timer_get_time();
    if (set_quiet && data_.quiet != quiet_) {
        SetQuiet(data_.quiet);
    }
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
