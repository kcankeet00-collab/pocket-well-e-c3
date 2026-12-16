#pragma once

#include <lvgl.h>

#include <cstdint>
#include <string>

#include "display/oled_display.h"

// Animated robot face (eyes + mouth) for the Pocket WALL-E OLED.
// Designed for a 128x64 panel: 50 px of face on top, a 14 px text line below.
class PocketOledDisplay : public OledDisplay {
public:
    enum class FaceMode : uint8_t {
        kNeutral,
        kListening,
        kThinking,
        kSpeaking,
        kHappy,
        kSad,
        kAngry,
        kSleepy,     // droopy eyes, still awake
        kSleeping,   // eyes closed, floating "z Z", low frame rate
        kSurprised,  // wide eyes, round mouth
        kLaughing,   // squint + shake + big mouth
        kLove,       // pulsing eyes + smile
        kConfused,   // lopsided eyes, wandering gaze
    };

    PocketOledDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                      int height, bool mirror_x, bool mirror_y);
    ~PocketOledDisplay() override;

    void SetupUI() override;
    void SetStatus(const char* status) override;
    void SetEmotion(const char* emotion) override;
    void SetChatMessage(const char* role, const char* content) override;
    void ClearChatMessages() override;

    // ---- New public API (all thread-safe, safe to call from MCP/motor tasks) ----

    // Point the eyes somewhere. x/y are -100..100 (left/up are negative).
    // Gaze is held for hold_ms, then idle wandering resumes. Wakes the robot.
    void LookAt(int x_percent, int y_percent, uint32_t hold_ms = 2000);
    void Blink();
    void Wink();
    // Accepts the same names as SetEmotion(), plus "listening"/"speaking"/"sleeping".
    // Returns false if the name was not recognised (face is left neutral).
    bool SetExpression(const char* name);
    // Fall asleep after this much idle time in neutral. 0 disables auto-sleep.
    void SetAutoSleep(uint32_t timeout_ms);
    // Cancel sleep / reset the idle timer.
    void WakeUp();

private:
    struct Timeout {
        uint32_t until_ms = 0;
        bool active = false;
        void Start(uint32_t now, uint32_t duration_ms) {
            until_ms = now + duration_ms;
            active = true;
        }
        bool Active(uint32_t now) {
            if (active && static_cast<int32_t>(now - until_ms) >= 0) {
                active = false;
            }
            return active;
        }
    };

    // Everything that gets drawn in one frame. The display is only touched when this
    // changes, which keeps I2C traffic (and power) down while the face is still.
    struct FaceFrame {
        int left_x = 0, right_x = 0, left_y = 0, right_y = 0;
        int left_h = 0, right_h = 0;
        bool top_lids = false;
        int left_tilt = 0, right_tilt = 0;
        bool bottom_lids = false;
        int mouth_x = 0, mouth_y = 0, mouth_w = 0, mouth_h = 0;
        int zzz_step = 0;  // 0 = hidden

        bool operator==(const FaceFrame& o) const {
            return left_x == o.left_x && right_x == o.right_x &&
                   left_y == o.left_y && right_y == o.right_y &&
                   left_h == o.left_h && right_h == o.right_h &&
                   top_lids == o.top_lids &&
                   left_tilt == o.left_tilt && right_tilt == o.right_tilt &&
                   bottom_lids == o.bottom_lids &&
                   mouth_x == o.mouth_x && mouth_y == o.mouth_y &&
                   mouth_w == o.mouth_w && mouth_h == o.mouth_h &&
                   zzz_step == o.zzz_step;
        }
    };

    static void AnimationTimerCallback(lv_timer_t* timer);
    void HideBaseStatusBar(lv_obj_t* screen);
    void ApplyLayout();
    void UpdateAnimationFrame();
    void ApplyFrame(const FaceFrame& frame);
    void SetFaceMode(FaceMode mode, bool refresh = true);
    bool ApplyEmotion(const char* emotion);
    void NotifyActivity();
    FaceMode FaceModeFromEmotion(const char* emotion) const;
    uint32_t NextRandom();

    int screen_width_ = 128;
    int screen_height_ = 64;

    lv_obj_t* face_layer_ = nullptr;
    lv_obj_t* left_eye_ = nullptr;
    lv_obj_t* right_eye_ = nullptr;
    lv_obj_t* left_top_lid_ = nullptr;
    lv_obj_t* right_top_lid_ = nullptr;
    lv_obj_t* left_bottom_lid_ = nullptr;
    lv_obj_t* right_bottom_lid_ = nullptr;
    lv_obj_t* mouth_ = nullptr;
    lv_obj_t* mouth_inner_ = nullptr;
    lv_obj_t* zzz_label_ = nullptr;
    lv_obj_t* chat_line_ = nullptr;
    lv_timer_t* animation_timer_ = nullptr;

    FaceMode face_mode_ = FaceMode::kNeutral;
    bool has_chat_text_ = false;
    std::string last_status_;

    uint32_t animation_tick_ = 0;
    uint32_t random_state_ = 2463534242U;

    int current_eye_height_ = 28;        // left eye
    int current_right_eye_height_ = 28;  // right eye (differs while winking / confused)
    int current_mouth_width_ = 22;
    int current_mouth_height_ = 3;
    int current_look_x_ = 0;
    int current_look_y_ = 0;
    int target_look_x_ = 0;
    int target_look_y_ = 0;

    uint32_t next_blink_ms_ = 0;
    uint32_t next_idle_ms_ = 0;
    uint32_t last_activity_ms_ = 0;
    uint32_t auto_sleep_ms_ = 60000;
    Timeout blink_;
    Timeout wink_;
    Timeout look_hold_;
    bool was_holding_look_ = false;

    FaceFrame last_frame_;
};
