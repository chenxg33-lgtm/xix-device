#ifndef DESK_DISPLAY_H
#define DESK_DISPLAY_H

#include "display/lcd_display.h"
#include "particle_orb.h"

#include <driver/i2c_master.h>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

// Always-on desk companion UI for the round 360x360 panel.
//
// The stock widgets stay alive underneath (the base class keeps updating them); this class
// covers them with one particle scene and at most a few words:
//   idle    -> clock, to-dos or one project, with the particles resting on the rim
//   talking -> a particle sphere driven by the voice, plus a two-line caption
//
// Touch: tap talks, interrupts or asks about the touched item; swiping sideways changes the
// page, swiping up or down changes the volume, and a long press ends the conversation.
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
    static constexpr int kPageCount = 3;
    static constexpr int kTaskRows = 3;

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
        std::string next;
        std::vector<Task> tasks;
        std::vector<Project> projects;
    };

    enum class Page { kClock, kTasks, kProject };

    lv_obj_t* MakeLayer(lv_obj_t* parent, bool opaque);
    lv_obj_t* MakeLabel(lv_obj_t* parent, int width, int height, int y, uint32_t color);
    void BuildPages();
    void Refresh();
    void RenderClock();
    void RenderData();
    void RenderCaption();
    void Animate();
    float ReadLevel(bool playback);
    void SetCaption(const std::string& text, bool from_user);

    void OnTap(int y);
    void OnSwipe(int direction);
    void OnLongPress();
    void OnVolumeDrag(int volume, bool done);

    static void FetchTask(void* arg);
    static void TouchTask(void* arg);
    bool Fetch();
    static bool Parse(const std::string& body, Data& out);
    static void ApplyVolume(const Data& data);

    lv_obj_t* root_ = nullptr;
    lv_obj_t* canvas_ = nullptr;
    lv_obj_t* pages_[kPageCount] = {};
    lv_obj_t* clock_ = nullptr;
    lv_obj_t* clock_line_ = nullptr;
    lv_obj_t* task_dots_[kTaskRows] = {};
    lv_obj_t* task_rows_[kTaskRows] = {};
    lv_obj_t* tasks_empty_ = nullptr;
    lv_obj_t* project_name_ = nullptr;
    lv_obj_t* project_line_ = nullptr;
    lv_obj_t* caption_ = nullptr;
    lv_obj_t* notice_ = nullptr;
    lv_obj_t* volume_ = nullptr;

    // All fields below are guarded by the display lock.
    std::unique_ptr<ParticleOrb> orb_;
    Data data_;
    int page_ = 0;
    int project_index_ = 0;
    int64_t page_changed_us_ = 0;
    int64_t last_ok_us_ = 0;
    int64_t last_frame_us_ = 0;
    int64_t volume_until_us_ = 0;
    int volume_value_ = 0;
    std::string status_;
    std::string system_text_;
    std::vector<std::string> caption_parts_;
    int64_t caption_start_us_ = 0;
    bool thinking_ = false;
    bool end_requested_ = false;
    float level_floor_[2] = {};
    float level_peak_[2] = {};

    i2c_master_dev_handle_t touch_ = nullptr;
};

#endif
