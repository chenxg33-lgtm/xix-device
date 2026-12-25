#ifndef DESK_DISPLAY_H
#define DESK_DISPLAY_H

#include "display/lcd_display.h"
#include "particle_orb.h"
#include "pc_link.h"
#include "usb_mic.h"

#include <driver/i2c_master.h>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

// Always-on desk companion UI for the round 360x360 panel.
//
// The stock widgets stay alive underneath (the base class keeps updating them); this class
// covers them with one particle scene and at most a few words:
//   idle    -> clock, overview, one to-do or one project, with the particles on the rim
//   talking -> a particle sphere driven by the voice, with the words centred on top of it
//
// Every text fades and slides in and out, and the scene darkens behind it while it shows.
//
// Touch: tap talks, interrupts or asks about the item on screen; swiping sideways changes the
// page; swiping up or down steps through to-dos or projects, and changes the volume elsewhere;
// the computer and settings pages open more pages with a tap, and swiping down leaves them;
// a long press turns the panel off and "do not disturb" on or off, ending any conversation.
class DeskDisplay : public SpiLcdDisplay {
public:
    DeskDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y, bool swap_xy);

    void SetupUI() override;
    void SetStatus(const char* status) override;
    void SetChatMessage(const char* role, const char* content) override;
    void RemoveChatMessage(const char* role, const char* content) override;
    void ClearChatMessages() override;
    bool SetEmotion(const char* emotion) override;
    void SetTheme(Theme* theme) override;
    void UpdateStatusBar(bool update_all = false) override;
    void SetPreviewImage(std::unique_ptr<LvglImage> image) override;

    // Starts polling the touch controller. Safe to call when no controller answers.
    void StartTouch(i2c_master_bus_handle_t bus);

    // Reports the loudness of a block of samples. Called from the audio tasks; lock-free.
    static void FeedAudio(bool playback, const int16_t* data, int samples);

private:
    static constexpr int kPageCount = 14;
    static constexpr int kMaxItems = 8;

    struct Task {
        std::string title;
        std::string state;
    };
    struct Project {
        std::string name;
        int waiting = 0;
        int doing = 0;
        int done = 0;
        int total = 0;
    };
    struct Data {
        bool valid = false;
        int waiting = 0;
        int doing = 0;
        int stuck = 0;
        int volume = 0;
        int volume_rev = 0;
        bool quiet = false;
        int quiet_rev = 0;
        std::string next;
        std::vector<Task> tasks;
        std::vector<Project> projects;
    };

    enum class Page {
        kClock,
        kBoard,
        kTasks,
        kProject,
        kPc,
        kSettings,
        // Behind the computer page.
        kMic,
        kPcStats,
        // Behind the settings page.
        kVolume,
        kBrightness,
        kScreenOff,
        kQuiet,
        kWakeWord,
        kWifi,
    };
    // Swiping sideways stays inside a group; swiping down leaves it for its parent.
    struct PageGroup {
        int first;
        int count;
        int parent;  // -1: the main pages
    };
    static PageGroup GroupOf(int page);

    // Fades and slides one object in or out.
    struct Fader {
        lv_obj_t* obj = nullptr;
        bool want = false;
        float shown = 0;  // 0 hidden, 1 fully shown
        int from_x = 0, from_y = 14;

        bool moving() const { return shown != (want ? 1.0f : 0.0f); }
        void Step(float dt);
    };

    lv_obj_t* MakeLayer(lv_obj_t* parent, bool opaque);
    lv_obj_t* MakePanel(lv_obj_t* parent);
    lv_obj_t* MakeLabel(lv_obj_t* parent, int width, int height, int y, uint32_t color);
    lv_obj_t* MakeSmallLabel(lv_obj_t* parent, int y, uint32_t color);
    lv_obj_t* MakeBigNumber(lv_obj_t* parent, int y);
    void MakeDots();
    bool On(Page page) const { return page_ == static_cast<int>(page); }
    void RenderPc();
    void RenderWifi();
    void RenderSettings();
    void RenderWakeWord();
    void TapWakeWord();
    bool TapSetting(int x);
    // How full the rim is for the setting on screen, negative when it is not a number.
    float SettingFill() const;
    // Dark right away, until a touch or the next conversation.
    void Sleep();
    void ReadWifi();
    void ToggleMic();
    bool MicOn() const {
        return mic_.state() == UsbMic::State::kOn || pc_.mic() == PcLink::Mic::kOn;
    }
    bool TapWifi();
    void SetPage(int page, int direction);
    void SetTitle(lv_obj_t* label, const std::string& text);
    int ItemCount() const;
    bool StepsItems() const;
    void BuildPages();
    void Refresh();
    void RenderClock();
    void RenderData();
    void RenderCaption();
    void Animate();
    void UpdateSession(int64_t now);
    bool UpdateScreenPower(int64_t now);
    float ReadLevel(bool playback);
    void SetCaption(const std::string& text, bool from_user);

    void OnTap(int x);
    void OnSwipe(int direction);
    void OnStep(int direction);
    void SetQuiet(bool on);
    void OnVolumeDrag(int volume, bool done);

    static void FetchTask(void* arg);
    static void TouchTask(void* arg);
    bool Fetch();
    static bool Parse(const std::string& body, Data& out);
    static bool IsNewSetting(const char* key, int rev);
    static void ApplyVolume(const Data& data);

    lv_obj_t* root_ = nullptr;
    lv_obj_t* canvas_ = nullptr;
    lv_obj_t* clock_ = nullptr;
    lv_obj_t* clock_line_ = nullptr;
    lv_obj_t* board_count_ = nullptr;
    lv_obj_t* board_label_ = nullptr;
    lv_obj_t* board_line_ = nullptr;
    lv_obj_t* task_state_ = nullptr;
    lv_obj_t* task_title_ = nullptr;
    lv_obj_t* project_stage_ = nullptr;
    lv_obj_t* project_name_ = nullptr;
    lv_obj_t* project_line_ = nullptr;
    lv_obj_t* pc_line_ = nullptr;
    lv_obj_t* mic_title_ = nullptr;
    lv_obj_t* mic_line_ = nullptr;
    lv_obj_t* pc_values_[3] = {};
    lv_obj_t* setting_values_[3] = {};  // volume, brightness, seconds until dark
    lv_obj_t* setting_unit_ = nullptr;
    lv_obj_t* quiet_title_ = nullptr;
    lv_obj_t* quiet_line_ = nullptr;
    lv_obj_t* wake_title_ = nullptr;
    lv_obj_t* wake_line_ = nullptr;
    lv_obj_t* wifi_title_ = nullptr;
    lv_obj_t* wifi_line_ = nullptr;
    lv_obj_t* setup_code_ = nullptr;
    lv_obj_t* setup_name_ = nullptr;
    lv_obj_t* setup_line_ = nullptr;
    lv_obj_t* caption_ = nullptr;
    lv_obj_t* notice_ = nullptr;
    lv_obj_t* volume_ = nullptr;
    lv_obj_t* page_dots_[kPageCount] = {};
    lv_obj_t* item_dots_[kMaxItems] = {};

    // All fields below are guarded by the display lock.
    std::unique_ptr<ParticleOrb> orb_;
    Data data_;
    // Do not disturb: the panel stays dark and neither the name nor a tap starts a conversation.
    bool quiet_ = false;
    bool quiet_starting_ = false;  // the finger that asked for it is still down
    int64_t quiet_end_us_ = 0;
    PcLink pc_;
    UsbMic mic_;
    // The network in use, and the board's own hotspot while a new network is being chosen.
    std::string wifi_ssid_;
    std::string setup_ssid_;
    std::string setup_shown_;  // in the QR code
    // Changing or leaving takes a second tap until this moment.
    int64_t wifi_confirm_until_us_ = 0;
    int64_t wake_confirm_until_us_ = 0;  // going back to the previous wake word
    int page_ = 0;
    int item_index_ = 0;  // on the to-do and project pages
    int64_t page_changed_us_ = 0;
    int64_t last_ok_us_ = 0;
    int64_t last_frame_us_ = 0;
    int64_t volume_until_us_ = 0;
    int volume_value_ = 0;
    Fader page_fade_[kPageCount];
    Fader caption_fade_;
    Fader notice_fade_;
    Fader setup_fade_;
    Fader volume_fade_;
    Fader dots_fade_;
    std::string caption_text_;  // what the caption is showing or fading out
    uint32_t caption_color_ = 0;
    int caption_half_height_ = 0;
    std::string status_;
    std::string system_text_;
    struct Phrase {
        std::string text;
        int64_t end_us;  // relative to caption_start_us_
    };
    static std::vector<Phrase> SplitPhrases(const std::string& text);
    std::vector<Phrase> phrases_;
    bool caption_from_user_ = false;
    int64_t caption_start_us_ = 0;
    bool thinking_ = false;
    bool was_listening_ = false;
    bool was_speaking_ = false;
    bool follow_up_ = false;  // listening again after an answer
    int64_t listen_since_us_ = 0;
    int64_t heard_us_ = 0;
    float mic_level_ = 0;
    int64_t active_us_ = 0;
    uint8_t lit_brightness_ = 75;
    int screen_off_s_ = 30;  // 0: never
    bool talking_ = false;
    // The conversation started on a dark panel or on the clock, and the panel goes dark again right
    // after it.
    bool called_dark_ = false;
    bool sleep_ = false;
    int64_t sleep_us_ = 0;
    float level_floor_[2] = {};
    float level_peak_[2] = {};

    // Shared with the touch task without the display lock, which is held while a frame renders.
    std::atomic<bool> dark_{false};
    std::atomic<bool> touch_down_{false};
    std::atomic<int> touch_x_{0};
    std::atomic<int> touch_y_{0};
    i2c_master_dev_handle_t touch_ = nullptr;
};

#endif
