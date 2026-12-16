#include "application.h"
#include "audio/codecs/no_audio_codec.h"
#include "config.h"
#include "mcp_server.h"
#include "pocket_oled_display.h"
#include "wifi_board.h"

#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <driver/ledc.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#define TAG "DipenPocketAI"

namespace {

// The C3 has one I2S controller, so the INMP441 and MAX98357A share BCLK/WS.
// Run both directions at 24 kHz, then let AudioService resample microphone audio
// to WakeNet/cloud's 16 kHz. A small digital gain compensates for the INMP441
// sitting behind the pocket enclosure without making ordinary speech clip.
class PocketAudioCodec : public NoAudioCodecDuplex {
private:
    int32_t previous_input_ = 0;
    int32_t previous_output_ = 0;
    int32_t gain_q12_ = 4096;

public:
    PocketAudioCodec(int sample_rate, gpio_num_t bclk, gpio_num_t ws,
                     gpio_num_t dout, gpio_num_t din)
        : NoAudioCodecDuplex(sample_rate, sample_rate, bclk, ws, dout, din) {}

protected:
    int Read(int16_t* dest, int samples) override {
        std::vector<int32_t> raw(samples);
        size_t bytes_read = 0;
        if (i2s_channel_read(rx_handle_, raw.data(), raw.size() * sizeof(int32_t),
                             &bytes_read, 200) != ESP_OK) {
            return 0;
        }

        const int count = static_cast<int>(bytes_read / sizeof(int32_t));
        if (count <= 0) {
            return 0;
        }

        std::vector<int32_t> filtered(count);
        int32_t peak = 1;

        for (int i = 0; i < count; ++i) {
            const int32_t input = raw[i] >> 14;
            const int32_t high_pass = input - previous_input_ +
                static_cast<int32_t>((static_cast<int64_t>(previous_output_) * 32604) >> 15);
            previous_input_ = input;
            previous_output_ = high_pass;
            filtered[i] = high_pass;
            const int32_t magnitude = high_pass < 0 ? -high_pass : high_pass;
            if (magnitude > peak) {
                peak = magnitude;
            }
        }

        int32_t target_gain_q12 = static_cast<int32_t>((14000LL << 12) / peak);
        if (target_gain_q12 < 2048) target_gain_q12 = 2048;
        if (target_gain_q12 > 24576) target_gain_q12 = 24576;
        if (target_gain_q12 < gain_q12_) {
            gain_q12_ = (gain_q12_ + target_gain_q12 * 3) / 4;
        } else {
            gain_q12_ = (gain_q12_ * 7 + target_gain_q12) / 8;
        }

        for (int i = 0; i < count; ++i) {
            const int32_t amplified = static_cast<int32_t>(
                (static_cast<int64_t>(filtered[i]) * gain_q12_) >> 12);
            if (amplified > INT16_MAX) {
                dest[i] = INT16_MAX;
            } else if (amplified < INT16_MIN) {
                dest[i] = INT16_MIN;
            } else {
                dest[i] = static_cast<int16_t>(amplified);
            }
        }
        return count;
    }
};

struct MusicNote {
    int freq_hz;
    int duration_ms;
    int motor_action;  // 0=stop, 1=forward, 2=backward, 3=left, 4=right
};

void PlayTonePcm(int freq_hz, int duration_ms) {
    constexpr int kSampleRate = 16000;
    const int total_samples = (kSampleRate * duration_ms) / 1000;
    if (total_samples <= 0) {
        return;
    }

    std::vector<int16_t> pcm(total_samples, 0);
    if (freq_hz > 0) {
        const double phase_step = (2.0 * 3.14159265358979323846 * freq_hz) / kSampleRate;
        const int fade_samples = std::min(total_samples / 6, 160);
        for (int i = 0; i < total_samples; ++i) {
            double env = 1.0;
            if (i < fade_samples) {
                env = static_cast<double>(i) / fade_samples;
            } else if (i > total_samples - fade_samples) {
                env = static_cast<double>(total_samples - i) / fade_samples;
            }
            // Warm square-like chiptune blend (fundamental + 3rd harmonic)
            const double p = i * phase_step;
            const double wave = std::sin(p) + 0.30 * std::sin(3.0 * p);
            pcm[i] = static_cast<int16_t>(wave * 7500.0 * env);
        }
    }
    Application::GetInstance().GetAudioService().PlayPcm(pcm.data(), pcm.size(), kSampleRate);
}

class L298NMotorDriver {
private:
    static constexpr ledc_mode_t kPwmMode = LEDC_LOW_SPEED_MODE;
    static constexpr ledc_timer_t kPwmTimer = LEDC_TIMER_0;
    static constexpr int kPwmMaxDuty = 255;
    static constexpr int kDefaultSpeedPercent = 40;  // ~40% speed (safe & smooth)

    esp_timer_handle_t stop_timer_ = nullptr;
    esp_timer_handle_t talk_gesture_timer_ = nullptr;
    std::atomic<bool> manual_moving_{false};
    std::atomic<bool> talk_gesture_enabled_{true};
    std::atomic<bool> routine_running_{false};
    std::atomic<bool> routine_cancel_{false};
    std::atomic<int> speed_duty_{(kDefaultSpeedPercent * kPwmMaxDuty) / 100};
    bool gesture_flip_ = false;

    static void StopTimerCallback(void* arg) {
        auto* self = static_cast<L298NMotorDriver*>(arg);
        self->StopInternal(false);
    }

    static void TalkGestureTimerCallback(void* arg) {
        auto* self = static_cast<L298NMotorDriver*>(arg);
        self->OnTalkGestureTick();
    }

    void SetChannelDuty(ledc_channel_t channel, int active) {
        const uint32_t duty = active ? static_cast<uint32_t>(speed_duty_.load()) : 0;
        ledc_set_duty(kPwmMode, channel, duty);
        ledc_update_duty(kPwmMode, channel);
    }

    void SetPins(int in1, int in2, int in3, int in4) {
        SetChannelDuty(LEDC_CHANNEL_0, in1);
        SetChannelDuty(LEDC_CHANNEL_1, in2);
        SetChannelDuty(LEDC_CHANNEL_2, in3);
        SetChannelDuty(LEDC_CHANNEL_3, in4);
    }

    void StopInternal(bool clear_manual) {
        if (clear_manual && stop_timer_ != nullptr) {
            esp_timer_stop(stop_timer_);
        }
        manual_moving_.store(false);
        SetPins(0, 0, 0, 0);
    }

    void ScheduleAutoStop(int duration_ms, bool is_manual) {
        manual_moving_.store(is_manual);
        if (stop_timer_ == nullptr) {
            return;
        }
        esp_timer_stop(stop_timer_);
        if (duration_ms > 0) {
            ESP_ERROR_CHECK(esp_timer_start_once(stop_timer_, static_cast<uint64_t>(duration_ms) * 1000ULL));
        }
    }

    void OnTalkGestureTick() {
        if (!talk_gesture_enabled_.load() || manual_moving_.load() || routine_running_.load()) {
            return;
        }
        if (Application::GetInstance().GetDeviceState() != kDeviceStateSpeaking) {
            return;
        }
        // Subtle 70 ms micro-nudge while speaking so the robot feels alive
        gesture_flip_ = !gesture_flip_;
        if (gesture_flip_) {
            SetPins(0, 1, 1, 0);
        } else {
            SetPins(1, 0, 0, 1);
        }
        ScheduleAutoStop(70, false);
    }

    void ApplyRoutineAction(int action) {
        switch (action) {
            case 1:  // Forward
                SetPins(1, 0, 1, 0);
                break;
            case 2:  // Backward
                SetPins(0, 1, 0, 1);
                break;
            case 3:  // Turn Left
                SetPins(0, 1, 1, 0);
                break;
            case 4:  // Turn Right
                SetPins(1, 0, 0, 1);
                break;
            default:  // Stop
                SetPins(0, 0, 0, 0);
                break;
        }
    }

public:
    void Initialize() {
        ledc_timer_config_t timer_conf = {};
        timer_conf.speed_mode = kPwmMode;
        timer_conf.duty_resolution = LEDC_TIMER_8_BIT;
        timer_conf.timer_num = kPwmTimer;
        timer_conf.freq_hz = 1000;
        timer_conf.clk_cfg = LEDC_AUTO_CLK;
        ESP_ERROR_CHECK(ledc_timer_config(&timer_conf));

        const int gpios[4] = {MOTOR_IN1_GPIO, MOTOR_IN2_GPIO, MOTOR_IN3_GPIO, MOTOR_IN4_GPIO};
        const ledc_channel_t channels[4] = {LEDC_CHANNEL_0, LEDC_CHANNEL_1, LEDC_CHANNEL_2, LEDC_CHANNEL_3};
        for (int i = 0; i < 4; ++i) {
            ledc_channel_config_t ch_conf = {};
            ch_conf.gpio_num = gpios[i];
            ch_conf.speed_mode = kPwmMode;
            ch_conf.channel = channels[i];
            ch_conf.intr_type = LEDC_INTR_DISABLE;
            ch_conf.timer_sel = kPwmTimer;
            ch_conf.duty = 0;
            ch_conf.hpoint = 0;
            ESP_ERROR_CHECK(ledc_channel_config(&ch_conf));
        }

        StopInternal(true);

        esp_timer_create_args_t stop_args = {};
        stop_args.callback = &L298NMotorDriver::StopTimerCallback;
        stop_args.arg = this;
        stop_args.name = "l298n_auto_stop";
        ESP_ERROR_CHECK(esp_timer_create(&stop_args, &stop_timer_));

        esp_timer_create_args_t gesture_args = {};
        gesture_args.callback = &L298NMotorDriver::TalkGestureTimerCallback;
        gesture_args.arg = this;
        gesture_args.name = "l298n_talk_gesture";
        ESP_ERROR_CHECK(esp_timer_create(&gesture_args, &talk_gesture_timer_));
        ESP_ERROR_CHECK(esp_timer_start_periodic(talk_gesture_timer_, 2400000ULL));

        ESP_LOGI(TAG, "L298N PWM motor driver initialized (GPIO %d, %d, %d, %d, speed %d%%)",
                 MOTOR_IN1_GPIO, MOTOR_IN2_GPIO, MOTOR_IN3_GPIO, MOTOR_IN4_GPIO, kDefaultSpeedPercent);
    }

    void SetSpeedPercent(int percent) {
        if (percent < 20) percent = 20;
        if (percent > 100) percent = 100;
        speed_duty_.store((percent * kPwmMaxDuty) / 100);
        ESP_LOGI(TAG, "Motor speed set to %d%% (duty=%d)", percent, speed_duty_.load());
    }

    int GetSpeedPercent() const {
        return (speed_duty_.load() * 100) / kPwmMaxDuty;
    }

    void SetTalkGestureEnabled(bool enabled) {
        talk_gesture_enabled_.store(enabled);
        if (!enabled && !manual_moving_.load() && !routine_running_.load()) {
            StopInternal(true);
        }
    }

    bool IsTalkGestureEnabled() const { return talk_gesture_enabled_.load(); }
    bool IsRoutineRunning() const { return routine_running_.load(); }

    void CancelRoutine() {
        if (routine_running_.load()) {
            routine_cancel_.store(true);
            for (int i = 0; i < 20 && routine_running_.load(); ++i) {
                vTaskDelay(pdMS_TO_TICKS(25));
            }
        }
    }

    void Stop() {
        CancelRoutine();
        StopInternal(true);
        ESP_LOGI(TAG, "Motors: STOP");
    }

    void Forward(int duration_ms) {
        CancelRoutine();
        SetPins(1, 0, 1, 0);
        ScheduleAutoStop(duration_ms, true);
        ESP_LOGI(TAG, "Motors: FORWARD (%d ms)", duration_ms);
    }

    void Backward(int duration_ms) {
        CancelRoutine();
        SetPins(0, 1, 0, 1);
        ScheduleAutoStop(duration_ms, true);
        ESP_LOGI(TAG, "Motors: BACKWARD (%d ms)", duration_ms);
    }

    void TurnLeft(int duration_ms) {
        CancelRoutine();
        SetPins(0, 1, 1, 0);
        ScheduleAutoStop(duration_ms, true);
        ESP_LOGI(TAG, "Motors: TURN LEFT (%d ms)", duration_ms);
    }

    void TurnRight(int duration_ms) {
        CancelRoutine();
        SetPins(1, 0, 0, 1);
        ScheduleAutoStop(duration_ms, true);
        ESP_LOGI(TAG, "Motors: TURN RIGHT (%d ms)", duration_ms);
    }

    void StartDance(const std::string& style, Display* display) {
        CancelRoutine();
        struct DanceCtx {
            L298NMotorDriver* driver;
            Display* display;
            std::string style;
        };
        auto* ctx = new DanceCtx{this, display, style};
        routine_cancel_.store(false);
        routine_running_.store(true);

        BaseType_t ok = xTaskCreate([](void* arg) {
            auto* c = static_cast<DanceCtx*>(arg);
            auto* drv = c->driver;
            Display* disp = c->display;
            std::string style = c->style;
            delete c;

            if (disp != nullptr) {
                disp->SetEmotion("happy");
            }
            drv->StopInternal(true);

            // Multi-step choreographed dance with cheerful music notes!
            static const MusicNote kPartySteps[] = {
                {523, 220, 3}, {659, 220, 4}, {784, 220, 3}, {1047, 260, 4},  // Wiggle L-R-L-R
                {784, 220, 1}, {659, 220, 2}, {784, 220, 1}, {523, 260, 2},   // Forward-Back bounce
                {587, 240, 3}, {698, 240, 3}, {880, 240, 3}, {1047, 300, 0},  // Spin Left + pause
                {1047, 240, 4}, {880, 240, 4}, {698, 240, 4}, {587, 300, 0},  // Spin Right + pause
                {659, 180, 3}, {784, 180, 4}, {880, 180, 3}, {1047, 320, 1},  // Fast wiggle + step
                {880, 180, 2}, {1047, 380, 0},                                 // Step back + finale
            };

            static const MusicNote kSpinSteps[] = {
                {523, 250, 3}, {659, 250, 3}, {784, 250, 3}, {1047, 350, 3},
                {1047, 250, 4}, {784, 250, 4}, {659, 250, 4}, {523, 350, 4},
                {659, 200, 1}, {784, 200, 2}, {1047, 350, 0},
            };

            static const MusicNote kRobotSteps[] = {
                {440, 260, 1}, {0, 90, 0}, {554, 260, 3}, {0, 90, 0},
                {659, 260, 2}, {0, 90, 0}, {880, 260, 4}, {0, 90, 0},
                {659, 220, 3}, {554, 220, 4}, {440, 220, 1}, {880, 350, 2},
            };

            const MusicNote* steps = kPartySteps;
            size_t count = sizeof(kPartySteps) / sizeof(kPartySteps[0]);
            if (style == "spin") {
                steps = kSpinSteps;
                count = sizeof(kSpinSteps) / sizeof(kSpinSteps[0]);
            } else if (style == "robot") {
                steps = kRobotSteps;
                count = sizeof(kRobotSteps) / sizeof(kRobotSteps[0]);
            }

            for (size_t i = 0; i < count; ++i) {
                if (drv->routine_cancel_.load()) {
                    break;
                }
                drv->ApplyRoutineAction(steps[i].motor_action);
                if (steps[i].freq_hz > 0) {
                    PlayTonePcm(steps[i].freq_hz, steps[i].duration_ms);
                }
                vTaskDelay(pdMS_TO_TICKS(steps[i].duration_ms));
            }

            drv->StopInternal(true);
            if (disp != nullptr) {
                disp->SetEmotion("neutral");
            }
            drv->routine_running_.store(false);
            vTaskDelete(nullptr);
        }, "robot_dance", 4096, ctx, 4, nullptr);

        if (ok != pdPASS) {
            delete ctx;
            routine_running_.store(false);
            ESP_LOGE(TAG, "Failed to start dance task");
        }
    }

    void StartPatrol(Display* display) {
        CancelRoutine();
        struct PatrolCtx {
            L298NMotorDriver* driver;
            Display* display;
        };
        auto* ctx = new PatrolCtx{this, display};
        routine_cancel_.store(false);
        routine_running_.store(true);

        BaseType_t ok = xTaskCreate([](void* arg) {
            auto* c = static_cast<PatrolCtx*>(arg);
            auto* drv = c->driver;
            Display* disp = c->display;
            delete c;

            if (disp != nullptr) {
                disp->SetEmotion("thinking");
            }
            drv->StopInternal(true);

            for (int leg = 0; leg < 4; ++leg) {
                if (drv->routine_cancel_.load()) break;
                drv->ApplyRoutineAction(1);  // Forward
                PlayTonePcm(523 + leg * 60, 140);
                for (int t = 0; t < 6 && !drv->routine_cancel_.load(); ++t) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
                if (drv->routine_cancel_.load()) break;
                drv->ApplyRoutineAction(4);  // Turn right ~90 deg
                vTaskDelay(pdMS_TO_TICKS(360));
            }

            drv->StopInternal(true);
            if (disp != nullptr) {
                disp->SetEmotion("neutral");
            }
            drv->routine_running_.store(false);
            vTaskDelete(nullptr);
        }, "robot_patrol", 4096, ctx, 4, nullptr);

        if (ok != pdPASS) {
            delete ctx;
            routine_running_.store(false);
            ESP_LOGE(TAG, "Failed to start patrol task");
        }
    }

    void PlayMelody(const std::string& melody) {
        struct MelodyCtx {
            std::string melody;
        };
        auto* ctx = new MelodyCtx{melody};
        BaseType_t ok = xTaskCreate([](void* arg) {
            auto* c = static_cast<MelodyCtx*>(arg);
            std::string m = c->melody;
            delete c;

            static const MusicNote kHappy[] = {
                {523, 160, 0}, {659, 160, 0}, {784, 160, 0}, {1047, 320, 0},
            };
            static const MusicNote kVictory[] = {
                {523, 140, 0}, {523, 140, 0}, {523, 140, 0}, {659, 240, 0},
                {587, 140, 0}, {659, 360, 0},
            };
            static const MusicNote kAlert[] = {
                {880, 150, 0}, {659, 150, 0}, {880, 220, 0},
            };

            const MusicNote* notes = kHappy;
            size_t count = sizeof(kHappy) / sizeof(kHappy[0]);
            if (m == "victory") {
                notes = kVictory;
                count = sizeof(kVictory) / sizeof(kVictory[0]);
            } else if (m == "alert") {
                notes = kAlert;
                count = sizeof(kAlert) / sizeof(kAlert[0]);
            }

            for (size_t i = 0; i < count; ++i) {
                PlayTonePcm(notes[i].freq_hz, notes[i].duration_ms);
                vTaskDelay(pdMS_TO_TICKS(notes[i].duration_ms + 30));
            }
            vTaskDelete(nullptr);
        }, "robot_melody", 3072, ctx, 3, nullptr);

        if (ok != pdPASS) {
            delete ctx;
            ESP_LOGE(TAG, "Failed to start melody task");
        }
    }
};

}  // namespace

class PocketWallEC3Board : public WifiBoard {
private:
    i2c_master_bus_handle_t display_i2c_bus_ = nullptr;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    L298NMotorDriver motor_driver_;

    void InitializeDisplayI2c() {
        i2c_master_bus_config_t bus_config = {};
        bus_config.i2c_port = I2C_NUM_0;
        bus_config.sda_io_num = DISPLAY_SDA_PIN;
        bus_config.scl_io_num = DISPLAY_SCL_PIN;
        bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
        bus_config.glitch_ignore_cnt = 7;
        bus_config.intr_priority = 0;
        bus_config.trans_queue_depth = 0;
        bus_config.flags.enable_internal_pullup = 1;
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &display_i2c_bus_));
    }

    void InitializeDisplay() {
        esp_lcd_panel_io_i2c_config_t io_config = {};
        io_config.dev_addr = 0x3C;
        io_config.scl_speed_hz = 400 * 1000;
        io_config.control_phase_bytes = 1;
        io_config.dc_bit_offset = 6;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;

        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(display_i2c_bus_, &io_config, &panel_io_));

        esp_lcd_panel_ssd1306_config_t ssd1306_config = {};
        ssd1306_config.height = DISPLAY_HEIGHT;

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.bits_per_pixel = 1;
        panel_config.vendor_config = &ssd1306_config;

        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, true));
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        display_ = new PocketOledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                         DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
    }

    void PlayBootGreeting() {
        // Show "Hello Dipen Sir!" immediately at 0 ms before Wi-Fi status can draw
        if (display_ != nullptr) {
            display_->SetEmotion("happy");
            display_->SetChatMessage("assistant", "Hello Dipen Sir!");
        }

        xTaskCreate([](void* arg) {
            auto* disp = static_cast<Display*>(arg);
            const int64_t start_us = esp_timer_get_time();

            // Wait until AudioService is initialized before playing the startup chime
            for (int i = 0; i < 30; ++i) {
                if (Application::GetInstance().GetDeviceState() != kDeviceStateUnknown) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(50));
            }

            static const MusicNote kBootJingle[] = {
                {523, 120, 0},
                {659, 120, 0},
                {784, 120, 0},
                {1047, 260, 0},
            };
            for (const auto& note : kBootJingle) {
                PlayTonePcm(note.freq_hz, note.duration_ms);
                vTaskDelay(pdMS_TO_TICKS(note.duration_ms + 30));
            }

            // Ensure total greeting duration is ~2 seconds, then clear cleanly
            const int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000;
            if (elapsed_ms < 2000) {
                vTaskDelay(pdMS_TO_TICKS(static_cast<uint32_t>(2000 - elapsed_ms)));
            }

            if (disp != nullptr) {
                disp->ClearChatMessages();
                if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                    disp->SetEmotion("neutral");
                }
            }
            vTaskDelete(nullptr);
        }, "boot_greeting", 3072, display_, 3, nullptr);
    }

    void InitializeMcpTools() {
        auto& mcp_server = McpServer::GetInstance();

        mcp_server.AddTool(
            "self.chassis.move",
            "Move the 2-wheel robot car using L298N motor driver.\n"
            "Supported actions:\n"
            "- forward: Move forward a short step (or specify distance_cm)\n"
            "- backward: Move backward a short step (or specify distance_cm)\n"
            "- turn_left: Turn strictly left in place (or specify angle_deg)\n"
            "- turn_right: Turn strictly right in place (or specify angle_deg)\n"
            "- stop: Stop immediately\n"
            "Optional distance_cm (1..300) for forward/backward, angle_deg (15..360) for turns, "
            "or duration_ms (0 to keep moving until stop, -1 for default short step, max 1000 ms).",
            PropertyList({
                Property("action", kPropertyTypeString),
                Property("distance_cm", kPropertyTypeInteger, -1, -1, 300),
                Property("angle_deg", kPropertyTypeInteger, -1, -1, 360),
                Property("duration_ms", kPropertyTypeInteger, -1, -1, 1000),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                const std::string& action = properties["action"].value<std::string>();
                int distance_cm = properties["distance_cm"].value<int>();
                int angle_deg = properties["angle_deg"].value<int>();
                int duration_ms = properties["duration_ms"].value<int>();
                if (duration_ms > 1000) {
                    duration_ms = 1000;
                }

                if (action == "forward") {
                    if (duration_ms < 0) {
                        duration_ms = (distance_cm > 0)
                            ? std::min(1000, distance_cm * MOTOR_MS_PER_CM)
                            : 450;
                    }
                    motor_driver_.Forward(duration_ms);
                    return std::string("Moved forward");
                } else if (action == "backward") {
                    if (duration_ms < 0) {
                        duration_ms = (distance_cm > 0)
                            ? std::min(1000, distance_cm * MOTOR_MS_PER_CM)
                            : 450;
                    }
                    motor_driver_.Backward(duration_ms);
                    return std::string("Moved backward");
                } else if (action == "turn_left") {
                    if (duration_ms < 0) {
                        duration_ms = (angle_deg > 0)
                            ? std::min(1000, angle_deg * MOTOR_MS_PER_DEGREE)
                            : 350;
                    }
                    motor_driver_.TurnLeft(duration_ms);
                    return std::string("Turned left");
                } else if (action == "turn_right") {
                    if (duration_ms < 0) {
                        duration_ms = (angle_deg > 0)
                            ? std::min(1000, angle_deg * MOTOR_MS_PER_DEGREE)
                            : 350;
                    }
                    motor_driver_.TurnRight(duration_ms);
                    return std::string("Turned right");
                } else if (action == "stop") {
                    motor_driver_.Stop();
                    return std::string("Stopped");
                }

                return false;
            });

        mcp_server.AddTool(
            "self.chassis.set_speed",
            "Set the motor speed percentage (20 to 100). Lower values make the robot move slower.",
            PropertyList({
                Property("speed_percent", kPropertyTypeInteger, 40, 20, 100),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int speed = properties["speed_percent"].value<int>();
                motor_driver_.SetSpeedPercent(speed);
                return std::string("Motor speed set to ") + std::to_string(motor_driver_.GetSpeedPercent()) + "%";
            });

        mcp_server.AddTool(
            "self.chassis.dance",
            "Perform a multi-step choreographed dance with music on the speaker and happy OLED eyes/mouth.\n"
            "Supported styles: party (default), spin, robot.",
            PropertyList({
                Property("style", kPropertyTypeString, std::string("party")),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                const std::string& style = properties["style"].value<std::string>();
                motor_driver_.StartDance(style, display_);
                return std::string("Dancing with music (") + style + ")";
            });

        mcp_server.AddTool(
            "self.chassis.patrol",
            "Patrol in a short square loop (forward and turn right) with a beep cue. Call stop to cancel.",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                motor_driver_.StartPatrol(display_);
                return std::string("Started square patrol");
            });

        mcp_server.AddTool(
            "self.chassis.play_melody",
            "Play a short musical melody on the robot speaker. Supported melodies: happy, victory, alert.",
            PropertyList({
                Property("melody", kPropertyTypeString, std::string("happy")),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                const std::string& melody = properties["melody"].value<std::string>();
                motor_driver_.PlayMelody(melody);
                return std::string("Playing melody: ") + melody;
            });

        mcp_server.AddTool(
            "self.chassis.set_talk_gesture",
            "Enable or disable subtle lively body movement while the robot is speaking.",
            PropertyList({
                Property("enabled", kPropertyTypeBoolean),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                bool enabled = properties["enabled"].value<bool>();
                motor_driver_.SetTalkGestureEnabled(enabled);
                return enabled ? std::string("Talk gesture enabled") : std::string("Talk gesture disabled");
            });

        mcp_server.AddTool(
            "self.face.set_emotion",
            "Change the robot's OLED eyes and mouth expression. Supported emotions: "
            "happy, sad, angry, neutral, sleepy, listening, thinking, speaking.",
            PropertyList({
                Property("emotion", kPropertyTypeString),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                const std::string& emotion = properties["emotion"].value<std::string>();
                if (display_ != nullptr) {
                    display_->SetEmotion(emotion.c_str());
                }
                return std::string("Emotion updated to ") + emotion;
            });

        mcp_server.AddTool(
            "self.wifi.enter_config_mode",
            "Stop motors and enter Wi-Fi Hotspot configuration mode so a new Wi-Fi network can be selected from a phone.",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                motor_driver_.Stop();
                EnterWifiConfigMode();
                return std::string("Entering Wi-Fi configuration mode");
            });
    }

protected:
    void OnNetworkEvent(NetworkEvent event, const std::string& data = "") override {
        WifiBoard::OnNetworkEvent(event, data);
        if (event == NetworkEvent::WifiConfigModeEnter) {
            // Ensure ESP32-C3 SuperMini AP is immediately visible on mobile phones
            esp_wifi_set_ps(WIFI_PS_NONE);
            esp_wifi_set_max_tx_power(52);  // 13 dBm prevents C3 SuperMini RF/LDO brownout
            esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
            esp_wifi_set_protocol(WIFI_IF_AP, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
        } else if (event == NetworkEvent::Connecting || event == NetworkEvent::Connected) {
            esp_wifi_set_ps(WIFI_PS_NONE);
            esp_wifi_set_max_tx_power(52);
        }
    }

public:
    PocketWallEC3Board() {
        InitializeDisplayI2c();
        InitializeDisplay();
        motor_driver_.Initialize();
        InitializeMcpTools();
        PlayBootGreeting();
        ESP_LOGI(TAG, "Dipen Pocket AI (ESP32-C3 + L298N, buttonless) initialized");
    }

    AudioCodec* GetAudioCodec() override {
        static_assert(AUDIO_INPUT_SAMPLE_RATE == AUDIO_OUTPUT_SAMPLE_RATE,
                      "Full-duplex shared I2S requires matching RX/TX rates");
        static PocketAudioCodec audio_codec(AUDIO_INPUT_SAMPLE_RATE,
                                            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS,
                                            AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
        return &audio_codec;
    }

    Display* GetDisplay() override { return display_; }

    std::string GetWifiHostnamePrefix() const override { return "dipen-pocket-ai"; }
};

DECLARE_BOARD(PocketWallEC3Board);
