#ifndef DESK_DISPLAY_H
#define DESK_DISPLAY_H

#include "display/lcd_display.h"

#include <driver/i2c_master.h>
#include <string>
#include <vector>

// Always-on desk companion UI for the round 360x360 panel.
//
// The stock widgets stay alive underneath (the base class keeps updating them); this class
// covers them with its own full-screen layer:
//   idle    -> three pages: clock, to-dos, project progress
//   talking -> what the user said and what the assistant answers
class DeskDisplay : public SpiLcdDisplay {
public:
    DeskDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                bool swap_xy);

    void SetupUI() override;
    void SetStatus(const char* status) override;
    void ShowNotification(const char* notification, int duration_ms = 3000) override;
    using LvglDisplay::ShowNotification;
    void SetChatMessage(const char* role, const char* content) override;
    void RemoveChatMessage(const char* role, const char* content) override;
    void ClearChatMessages() override;
    bool SetEmotion(const char* emotion) override;
    void SetTheme(Theme* theme) override;
    void UpdateStatusBar(bool update_all = false) override;
    void SetPreviewImage(std::unique_ptr<LvglImage> image) override;

    // Starts polling the touch controller. Safe to call when no controller answers.
    void StartTouch(i2c_master_bus_handle_t bus);

private:
    static constexpr int kPageCount = 3;
    static constexpr int kTaskRows = 3;

    struct Task {
        std::string title;
        std::string state;
    };
    struct Project {
        std::string name;
        std::string waiting;
        std::string doing;
        int done = 0;
        int total = 0;
    };
    struct Data {
        bool valid = false;
        int waiting = 0;
        int doing = 0;
        int stuck = 0;
        std::string next;
        std::vector<Task> tasks;
        std::vector<Project> projects;
    };

    lv_obj_t* MakeLayer(lv_obj_t* parent);
    lv_obj_t* MakeLabel(lv_obj_t* parent, int width, int y, uint32_t color);
    void BuildClockPage();
    void BuildTasksPage();
    void BuildProjectPage();
    void BuildTalkPage();
    void Refresh();
    void RenderClock();
    void RenderData();
    void OnSwipe(int direction);
    void OnTap();

    static void FetchTask(void* arg);
    static void TouchTask(void* arg);
    bool Fetch();
    static bool Parse(const std::string& body, Data& out);

    lv_obj_t* root_ = nullptr;
    lv_obj_t* pages_[kPageCount] = {};
    lv_obj_t* talk_ = nullptr;

    lv_obj_t* date_ = nullptr;
    lv_obj_t* clock_ = nullptr;
    lv_obj_t* seconds_arc_ = nullptr;
    lv_obj_t* count_waiting_ = nullptr;
    lv_obj_t* count_doing_ = nullptr;
    lv_obj_t* count_stuck_ = nullptr;
    lv_obj_t* next_ = nullptr;
    lv_obj_t* link_ = nullptr;

    lv_obj_t* tasks_title_ = nullptr;
    lv_obj_t* task_rows_[kTaskRows] = {};
    lv_obj_t* tasks_empty_ = nullptr;

    lv_obj_t* project_title_ = nullptr;
    lv_obj_t* project_name_ = nullptr;
    lv_obj_t* project_bar_ = nullptr;
    lv_obj_t* project_count_ = nullptr;
    lv_obj_t* project_waiting_ = nullptr;
    lv_obj_t* project_doing_ = nullptr;

    lv_obj_t* talk_ring_ = nullptr;
    lv_obj_t* talk_status_ = nullptr;
    lv_obj_t* talk_user_ = nullptr;
    lv_obj_t* talk_text_ = nullptr;
    lv_obj_t* talk_hint_ = nullptr;

    // All fields below are guarded by the display lock.
    Data data_;
    int page_ = 0;
    int project_index_ = 0;
    int64_t page_changed_us_ = 0;
    int64_t last_ok_us_ = 0;
    bool system_message_ = false;

    i2c_master_dev_handle_t touch_ = nullptr;
};

#endif
