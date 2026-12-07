#include "wifi_board.h"
#include "display/lcd_display.h"
#include "esp_lcd_co5300.h"

#include "codecs/box_audio_codec.h"
#include "application.h"
#include "button.h"
#include "led/single_led.h"
#include "mcp_server.h"
#include "config.h"
#include "power_save_timer.h"
#include "axp2101.h"
#include "i2c_device.h"

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <driver/i2c_master.h>
#include <driver/spi_master.h>
#include "esp_io_expander_tca9554.h"
#include "settings.h"

#include <esp_lcd_touch_cst9217.h>
#include <esp_wifi.h>
#include <esp_system.h>
#include "lvgl_theme.h"
#include <esp_lvgl_port.h>
#include <lvgl.h>

#define TAG "WaveshareEsp32s3TouchAMOLED2inch16"

class Pmic : public Axp2101 {
public:
    Pmic(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : Axp2101(i2c_bus, addr) {
        WriteReg(0x22, 0b110); // PWRON > OFFLEVEL as POWEROFF Source enable
        WriteReg(0x27, 0x10);  // hold 4s to power off

        // Disable All DCs but DC1
        WriteReg(0x80, 0x01);
        // Disable All LDOs
        WriteReg(0x90, 0x00);
        WriteReg(0x91, 0x00);

        // Set DC1 to 3.3V
        WriteReg(0x82, (3300 - 1500) / 100);

        // Set ALDO1 to 3.3V
        WriteReg(0x92, (3300 - 500) / 100);

        // Enable ALDO1(MIC)
        WriteReg(0x90, 0x01);

        WriteReg(0x64, 0x02); // CV charger voltage setting to 4.1V

        WriteReg(0x61, 0x02); // set Main battery precharge current to 50mA
        WriteReg(0x62, 0x08); // set Main battery charger current to 400mA ( 0x08-200mA, 0x09-300mA, 0x0A-400mA )
        WriteReg(0x63, 0x01); // set Main battery term charge current to 25mA
    }
};

#define LCD_OPCODE_WRITE_CMD (0x02ULL)
#define LCD_OPCODE_READ_CMD (0x03ULL)
#define LCD_OPCODE_WRITE_COLOR (0x32ULL)

static const co5300_lcd_init_cmd_t vendor_specific_init[] = {
    {0x11, (uint8_t[]){0x00}, 0, 600}, // Sleep out

    {0xFE, (uint8_t[]){0x20}, 1, 0},
    {0x19, (uint8_t[]){0x10}, 1, 0},
    {0x1C, (uint8_t[]){0xA0}, 1, 0},

    {0xFE, (uint8_t[]){0x00}, 1, 0},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x53, (uint8_t[]){0x20}, 1, 0},
    {0x51, (uint8_t[]){0xFF}, 1, 0},
    {0x63, (uint8_t[]){0xFF}, 1, 0},
    {0x2A, (uint8_t[]){0x00, 0x00, 0x01, 0xDF}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xDF}, 4, 0},
    {0x36, (uint8_t[]){0xA0}, 1, 0},
    {0x29, (uint8_t[]){0x00}, 0, 600},
};

// 在waveshare_amoled_1_75类之前添加新的显示类
class CustomLcdDisplay : public SpiLcdDisplay {
public:
    static void rounder_event_cb(lv_event_t* e) {
        lv_area_t* area = (lv_area_t* )lv_event_get_param(e);
        uint16_t x1 = area->x1;
        uint16_t x2 = area->x2;

        uint16_t y1 = area->y1;
        uint16_t y2 = area->y2;

        // round the start of coordinate down to the nearest 2M number
        area->x1 = (x1 >> 1) << 1;
        area->y1 = (y1 >> 1) << 1;
        // round the end of coordinate up to the nearest 2N+1 number
        area->x2 = ((x2 >> 1) << 1) + 1;
        area->y2 = ((y2 >> 1) << 1) + 1;
    }

    CustomLcdDisplay(esp_lcd_panel_io_handle_t io_handle,
                     esp_lcd_panel_handle_t panel_handle,
                     int width,
                     int height,
                     int offset_x,
                     int offset_y,
                     bool mirror_x,
                     bool mirror_y,
                     bool swap_xy)
        : SpiLcdDisplay(io_handle, panel_handle,
                        width, height, offset_x, offset_y, mirror_x, mirror_y, swap_xy) {
        // Note: UI customization should be done in SetupUI(), not in constructor
        // to ensure lvgl objects are created before accessing them
    }

    virtual void SetupUI() override {
        // Call parent SetupUI() first to create all lvgl objects
        SpiLcdDisplay::SetupUI();

        DisplayLockGuard lock(this);
        // Tigger: keep Wi-Fi / battery icons clear of the rounded screen corners
        lv_obj_set_style_pad_left(status_bar_, LV_HOR_RES * 0.17, 0);
        lv_obj_set_style_pad_right(status_bar_, LV_HOR_RES * 0.17, 0);
        lv_obj_set_style_pad_top(status_bar_, LV_VER_RES * 0.05, 0);
        if (top_bar_ != nullptr) {
            lv_obj_set_style_pad_left(top_bar_, LV_HOR_RES * 0.18, 0);
            lv_obj_set_style_pad_right(top_bar_, LV_HOR_RES * 0.18, 0);
            lv_obj_set_style_pad_top(top_bar_, LV_VER_RES * 0.05, 0);
        }
        lv_display_add_event_cb(display_, rounder_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);
    }
};

class CustomBacklight : public Backlight {
public:
    CustomBacklight(esp_lcd_panel_io_handle_t panel_io) : Backlight(), panel_io_(panel_io) {}

protected:
    esp_lcd_panel_io_handle_t panel_io_;

    virtual void SetBrightnessImpl(uint8_t brightness) override {
        auto display = Board::GetInstance().GetDisplay();
        DisplayLockGuard lock(display);
        uint8_t data[1] = {((uint8_t)((255*  brightness) / 100))};
        int lcd_cmd = 0x51;
        lcd_cmd &= 0xff;
        lcd_cmd <<= 8;
        lcd_cmd |= LCD_OPCODE_WRITE_CMD << 24;
        esp_lcd_panel_io_tx_param(panel_io_, lcd_cmd, &data, sizeof(data));
    }
};

class WaveshareEsp32s3TouchAMOLED2inch16 : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Pmic* pmic_ = nullptr;
    Button boot_button_;
    Button key_button_;
    bool screen_off_ = false;
    int saved_volume_ = 70;
    CustomLcdDisplay* display_;
    CustomBacklight* backlight_;
    esp_io_expander_handle_t io_expander = NULL;
    PowerSaveTimer* power_save_timer_;

    // ---- Tigger: on-device settings panel (long-press screen or BOOT) ----
    lv_obj_t* settings_hotspot_ = nullptr;
    lv_obj_t* settings_panel_ = nullptr;
    lv_obj_t* wifi_btn_label_ = nullptr;
    lv_obj_t* wake_sens_label_ = nullptr;
    bool wifi_off_ = false;
    esp_lcd_touch_handle_t touch_ = nullptr;
    int touch_mode_ = 3;  // bit2=swap_xy, bit1=mirror_x, bit0=mirror_y (factory: 0,1,1)
    lv_obj_t* touch_dot_ = nullptr;
    lv_obj_t* touch_info_ = nullptr;
    lv_timer_t* touch_timer_ = nullptr;

    void ApplyTouchMode() {
        if (touch_ == nullptr) {
            return;
        }
        esp_lcd_touch_set_swap_xy(touch_, (touch_mode_ & 4) != 0);
        esp_lcd_touch_set_mirror_x(touch_, (touch_mode_ & 2) != 0);
        esp_lcd_touch_set_mirror_y(touch_, (touch_mode_ & 1) != 0);
    }

    void NextTouchMode() {
        touch_mode_ = (touch_mode_ + 1) % 8;
        ApplyTouchMode();
        Settings settings("tigger", true);
        settings.SetInt("touch_mode", touch_mode_);
        char buf[32];
        snprintf(buf, sizeof(buf), "Touch mode %d", touch_mode_);
        GetDisplay()->ShowNotification(buf);
        DisplayLockGuard lock(display_);
        if (touch_info_ != nullptr) {
            lv_label_set_text_fmt(touch_info_, "mode %d", touch_mode_);
        }
    }

    const lv_font_t* SettingsFont() {
        auto theme = static_cast<LvglTheme*>(display_->GetTheme());
        if (theme != nullptr && theme->text_font() != nullptr) {
            return theme->text_font()->font();
        }
        return LV_FONT_DEFAULT;
    }

    static lv_obj_t* MakeRow(lv_obj_t* parent) {
        lv_obj_t* row = lv_obj_create(parent);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 12, 0);
        return row;
    }

    static lv_obj_t* MakeButton(lv_obj_t* parent, const char* text, const lv_font_t* font,
                                uint32_t color, lv_event_cb_t cb, void* user,
                                lv_obj_t** label_out = nullptr,
                                lv_event_code_t trigger = LV_EVENT_CLICKED) {
        lv_obj_t* btn = lv_button_create(parent);
        lv_obj_set_height(btn, 58);
        lv_obj_set_flex_grow(btn, 1);
        lv_obj_set_style_bg_color(btn, lv_color_hex(color), 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(btn, 18, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_t* lbl = lv_label_create(btn);
        lv_label_set_text(lbl, text);
        lv_obj_set_style_text_font(lbl, font, 0);
        lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
        lv_obj_center(lbl);
        lv_obj_add_event_cb(btn, cb, trigger, user);
        if (label_out != nullptr) {
            *label_out = lbl;
        }
        return btn;
    }

    static lv_obj_t* MakeSlider(lv_obj_t* parent, const char* title, const lv_font_t* font,
                                int min, int max, int value, lv_event_cb_t cb, void* user) {
        lv_obj_t* lbl = lv_label_create(parent);
        lv_label_set_text(lbl, title);
        lv_obj_set_style_text_font(lbl, font, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xBBBBBB), 0);
        lv_obj_t* slider = lv_slider_create(parent);
        lv_obj_set_width(slider, LV_PCT(100));
        lv_obj_set_height(slider, 20);
        lv_slider_set_range(slider, min, max);
        lv_slider_set_value(slider, value, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(slider, lv_color_hex(0x333333), LV_PART_MAIN);
        lv_obj_set_style_bg_color(slider, lv_color_hex(0x5EC8F5), LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(slider, lv_color_hex(0xF5C542), LV_PART_KNOB);
        lv_obj_set_style_pad_all(slider, 8, LV_PART_KNOB);
        lv_obj_set_ext_click_area(slider, 24);
        lv_obj_add_event_cb(slider, cb, LV_EVENT_VALUE_CHANGED, user);
        lv_obj_add_event_cb(slider, cb, LV_EVENT_RELEASED, user);
        return slider;
    }

    void InitializeSettingsUi() {
        DisplayLockGuard lock(display_);
        // Invisible full-screen catcher on the top layer: long-press opens settings
        settings_hotspot_ = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(settings_hotspot_);
        lv_obj_set_size(settings_hotspot_, LV_PCT(100), LV_PCT(100));
        lv_obj_add_flag(settings_hotspot_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(settings_hotspot_, [](lv_event_t* e) {
            auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_event_get_user_data(e));
            auto& app = Application::GetInstance();
            auto state = app.GetDeviceState();
            if (state == kDeviceStateSpeaking || state == kDeviceStateNotifying) {
                // Long-press while Tigger is talking: stop talking
                app.Schedule([]() { Application::GetInstance().AbortSpeaking(kAbortReasonNone); });
                return;
            }
            self->OpenSettings();
        }, LV_EVENT_LONG_PRESSED, this);
    }

    void OpenSettings() {
        DisplayLockGuard lock(display_);
        if (settings_panel_ != nullptr) {
            return;
        }
        power_save_timer_->WakeUp();
        const lv_font_t* font = SettingsFont();

        settings_panel_ = lv_obj_create(lv_layer_top());
        lv_obj_set_size(settings_panel_, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_bg_color(settings_panel_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(settings_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(settings_panel_, 0, 0);
        lv_obj_set_style_radius(settings_panel_, 0, 0);
        lv_obj_set_style_pad_hor(settings_panel_, 60, 0);
        lv_obj_set_style_pad_top(settings_panel_, 44, 0);
        lv_obj_set_style_pad_bottom(settings_panel_, 36, 0);
        lv_obj_set_style_pad_row(settings_panel_, 12, 0);
        lv_obj_set_flex_flow(settings_panel_, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_scroll_dir(settings_panel_, LV_DIR_VER);

        MakeSlider(settings_panel_, "Brightness", font, 10, 100, backlight_->brightness(),
            [](lv_event_t* e) {
                auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_event_get_user_data(e));
                int v = lv_slider_get_value(lv_event_get_target_obj(e));
                bool done = lv_event_get_code(e) == LV_EVENT_RELEASED;
                self->backlight_->SetBrightness(v, done);
            }, this);

        MakeSlider(settings_panel_, "Volume", font, 0, 100, GetAudioCodec()->output_volume(),
            [](lv_event_t* e) {
                if (lv_event_get_code(e) != LV_EVENT_RELEASED) {
                    return;
                }
                auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_event_get_user_data(e));
                int v = lv_slider_get_value(lv_event_get_target_obj(e));
                self->GetAudioCodec()->SetOutputVolume(v);
            }, this);

        // Wake sensitivity: 0..100, higher = easier to wake. threshold = 0.5 - sens * 0.004
        // Default 69 ~= threshold 0.225 (the value in the Tigger assets)
        int wake_sens = 69;
        {
            Settings settings("tigger", false);
            wake_sens = settings.GetInt("wake_sens", 69);
        }
        wake_sens_label_ = nullptr;
        lv_obj_t* ws = MakeSlider(settings_panel_, "Wake sensitivity", font, 0, 100, wake_sens,
            [](lv_event_t* e) {
                auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_event_get_user_data(e));
                int v = lv_slider_get_value(lv_event_get_target_obj(e));
                if (self->wake_sens_label_ != nullptr) {
                    lv_label_set_text_fmt(self->wake_sens_label_, "Wake sensitivity  %d", v);
                }
                if (lv_event_get_code(e) != LV_EVENT_RELEASED) {
                    return;
                }
                {
                    Settings settings("tigger", true);
                    settings.SetInt("wake_sens", v);
                }
                float th = 0.5f - v * 0.004f;
                Application::GetInstance().Schedule([th]() {
                    Application::GetInstance().GetAudioService().SetWakeWordThreshold(th);
                });
            }, this);
        // MakeSlider creates the title label right before the slider
        wake_sens_label_ = lv_obj_get_sibling(ws, -1);
        if (wake_sens_label_ != nullptr) {
            lv_label_set_text_fmt(wake_sens_label_, "Wake sensitivity  %d", wake_sens);
        }

        lv_obj_t* row1 = MakeRow(settings_panel_);
        MakeButton(row1, wifi_off_ ? "Wi-Fi On" : "Wi-Fi Off", font, 0x2A3B4C,
            [](lv_event_t* e) {
                auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_event_get_user_data(e));
                self->ToggleWifi();
            }, this, &wifi_btn_label_, LV_EVENT_LONG_PRESSED);
        MakeButton(row1, "Wi-Fi Setup", font, 0x2A3B4C,
            [](lv_event_t* e) {
                auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_event_get_user_data(e));
                self->CloseSettings();
                Application::GetInstance().Schedule([self]() { self->EnterWifiConfigMode(); });
            }, this, nullptr, LV_EVENT_LONG_PRESSED);

        lv_obj_t* row2 = MakeRow(settings_panel_);
        MakeButton(row2, "Restart", font, 0x4C3A1E,
            [](lv_event_t* e) {
                (void)e;
                Application::GetInstance().Schedule([]() { esp_restart(); });
            }, this, nullptr, LV_EVENT_LONG_PRESSED);
        MakeButton(row2, "Power Off", font, 0x5A1E28,
            [](lv_event_t* e) {
                auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_event_get_user_data(e));
                Application::GetInstance().Schedule([self]() { self->pmic_->PowerOff(); });
            }, this, nullptr, LV_EVENT_LONG_PRESSED);

        lv_obj_t* row3 = MakeRow(settings_panel_);
        MakeButton(row3, "Close", font, 0x333333,
            [](lv_event_t* e) {
                auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_event_get_user_data(e));
                self->CloseSettings();
            }, this);

        lv_obj_t* hint = lv_label_create(settings_panel_);
        lv_label_set_text(hint, "Hold Wi-Fi / Restart / Power to activate");
        lv_obj_set_style_text_font(hint, font, 0);
        lv_obj_set_style_text_color(hint, lv_color_hex(0x888888), 0);
        lv_obj_set_width(hint, LV_PCT(100));
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);

        // Touch check: a dot follows the finger, so a wrong touch orientation is visible
        touch_info_ = lv_label_create(lv_layer_top());
        lv_label_set_text_fmt(touch_info_, "mode %d", touch_mode_);
        lv_obj_set_style_text_font(touch_info_, font, 0);
        lv_obj_set_style_text_color(touch_info_, lv_color_hex(0x666666), 0);
        lv_obj_align(touch_info_, LV_ALIGN_BOTTOM_MID, 0, -8);

        touch_dot_ = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(touch_dot_);
        lv_obj_set_size(touch_dot_, 28, 28);
        lv_obj_set_style_radius(touch_dot_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(touch_dot_, lv_color_hex(0xFF4060), 0);
        lv_obj_set_style_bg_opa(touch_dot_, LV_OPA_80, 0);
        lv_obj_remove_flag(touch_dot_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(touch_dot_, LV_OBJ_FLAG_HIDDEN);

        touch_timer_ = lv_timer_create([](lv_timer_t* t) {
            auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_timer_get_user_data(t));
            lv_indev_t* indev = lv_indev_get_next(nullptr);
            while (indev != nullptr && lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) {
                indev = lv_indev_get_next(indev);
            }
            if (indev == nullptr || self->touch_dot_ == nullptr) {
                return;
            }
            if (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
                lv_point_t p;
                lv_indev_get_point(indev, &p);
                lv_obj_set_pos(self->touch_dot_, p.x - 14, p.y - 14);
                lv_obj_remove_flag(self->touch_dot_, LV_OBJ_FLAG_HIDDEN);
            }
        }, 40, this);
    }

    void CloseSettings() {
        DisplayLockGuard lock(display_);
        if (settings_panel_ == nullptr) {
            return;
        }
        lv_obj_delete_async(settings_panel_);
        settings_panel_ = nullptr;
        wifi_btn_label_ = nullptr;
        wake_sens_label_ = nullptr;
        if (touch_timer_ != nullptr) {
            lv_timer_delete(touch_timer_);
            touch_timer_ = nullptr;
        }
        if (touch_dot_ != nullptr) {
            lv_obj_delete_async(touch_dot_);
            touch_dot_ = nullptr;
        }
        if (touch_info_ != nullptr) {
            lv_obj_delete_async(touch_info_);
            touch_info_ = nullptr;
        }
    }

    void ToggleSettings() {
        if (settings_panel_ != nullptr) {
            CloseSettings();
        } else {
            OpenSettings();
        }
    }

    // ---- Tigger: info card for search results / lists, shown via MCP ----
    lv_obj_t* info_card_ = nullptr;
    lv_timer_t* info_timer_ = nullptr;

    void CloseInfoCard() {
        DisplayLockGuard lock(display_);
        if (info_timer_ != nullptr) {
            lv_timer_delete(info_timer_);
            info_timer_ = nullptr;
        }
        if (info_card_ != nullptr) {
            lv_obj_delete_async(info_card_);
            info_card_ = nullptr;
        }
    }

    void ShowInfoCard(const std::string& title, const std::string& body, int seconds) {
        CloseInfoCard();
        DisplayLockGuard lock(display_);
        power_save_timer_->WakeUp();
        const lv_font_t* font = SettingsFont();

        info_card_ = lv_obj_create(lv_layer_top());
        lv_obj_set_size(info_card_, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_bg_color(info_card_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(info_card_, LV_OPA_90, 0);
        lv_obj_set_style_border_width(info_card_, 0, 0);
        lv_obj_set_style_radius(info_card_, 0, 0);
        lv_obj_set_style_pad_hor(info_card_, 52, 0);
        lv_obj_set_style_pad_top(info_card_, 56, 0);
        lv_obj_set_style_pad_bottom(info_card_, 48, 0);
        lv_obj_set_style_pad_row(info_card_, 14, 0);
        lv_obj_set_flex_flow(info_card_, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_scroll_dir(info_card_, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(info_card_, LV_SCROLLBAR_MODE_AUTO);
        lv_obj_add_event_cb(info_card_, [](lv_event_t* e) {
            auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_event_get_user_data(e));
            self->CloseInfoCard();
        }, LV_EVENT_SHORT_CLICKED, this);

        if (!title.empty()) {
            lv_obj_t* t = lv_label_create(info_card_);
            lv_label_set_text(t, title.c_str());
            lv_obj_set_width(t, LV_PCT(100));
            lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_font(t, font, 0);
            lv_obj_set_style_text_color(t, lv_color_hex(0xF5C542), 0);
        }
        lv_obj_t* b = lv_label_create(info_card_);
        lv_label_set_text(b, body.c_str());
        lv_obj_set_width(b, LV_PCT(100));
        lv_label_set_long_mode(b, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(b, font, 0);
        lv_obj_set_style_text_color(b, lv_color_hex(0xE8F6FF), 0);
        lv_obj_add_flag(b, LV_OBJ_FLAG_EVENT_BUBBLE);

        if (seconds > 0) {
            info_timer_ = lv_timer_create([](lv_timer_t* t) {
                auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_timer_get_user_data(t));
                self->info_timer_ = nullptr;  // one-shot: LVGL deletes it after this run
                if (self->info_card_ != nullptr) {
                    lv_obj_delete_async(self->info_card_);
                    self->info_card_ = nullptr;
                }
            }, seconds * 1000, this);
            lv_timer_set_repeat_count(info_timer_, 1);
        }
    }

    void ToggleScreen() {
        screen_off_ = !screen_off_;
        if (screen_off_) {
            CloseSettings();
            backlight_->SetBrightness(0);
        } else {
            backlight_->RestoreBrightness();
        }
    }

    void ToggleWifi() {
        if (!wifi_off_) {
            wifi_off_ = true;
            if (wifi_btn_label_ != nullptr) {
                lv_label_set_text(wifi_btn_label_, "Wi-Fi On");
            }
            Application::GetInstance().Schedule([]() {
                esp_wifi_disconnect();
                esp_wifi_stop();
            });
        } else {
            // Turning Wi-Fi back on: a clean restart reconnects reliably
            Application::GetInstance().Schedule([]() { esp_restart(); });
        }
    }

    void InitializePowerSaveTimer() {
        power_save_timer_ = new PowerSaveTimer(-1, 60, 300);
        power_save_timer_->OnEnterSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(20); });
        power_save_timer_->OnExitSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(false);
            GetBacklight()->RestoreBrightness(); });
        power_save_timer_->OnShutdownRequest([this](){ 
            pmic_->PowerOff(); });
        power_save_timer_->SetEnabled(true);
    }

    void InitializeCodecI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    void InitializeTca9554(void) {
        esp_err_t ret = esp_io_expander_new_i2c_tca9554(i2c_bus_, I2C_ADDRESS, &io_expander);
        if (ret != ESP_OK)
            ESP_LOGE(TAG, "TCA9554 create returned error");
        ret = esp_io_expander_set_dir(io_expander, IO_EXPANDER_PIN_NUM_4, IO_EXPANDER_INPUT);
        ESP_ERROR_CHECK(ret);
    }

    void InitializeAxp2101() {
        ESP_LOGI(TAG, "Init AXP2101");
        pmic_ = new Pmic(i2c_bus_, 0x34);
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.sclk_io_num = EXAMPLE_PIN_NUM_LCD_PCLK;
        buscfg.data0_io_num = EXAMPLE_PIN_NUM_LCD_DATA0;
        buscfg.data1_io_num = EXAMPLE_PIN_NUM_LCD_DATA1;
        buscfg.data2_io_num = EXAMPLE_PIN_NUM_LCD_DATA2;
        buscfg.data3_io_num = EXAMPLE_PIN_NUM_LCD_DATA3;
        buscfg.max_transfer_sz = DISPLAY_WIDTH*  DISPLAY_HEIGHT*  sizeof(uint16_t);
        buscfg.flags = SPICOMMON_BUSFLAG_QUAD;
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeButtons() {
        boot_button_.OnLongPress([this]() {
            ToggleSettings();
        });

        // KEY (GPIO18): click = settings, double click = mute, long press = screen off/on
        key_button_.OnClick([this]() {
            if (screen_off_) {
                ToggleScreen();
                return;
            }
            ToggleSettings();
        });
        key_button_.OnDoubleClick([this]() {
            if (settings_panel_ != nullptr) {
                NextTouchMode();
                return;
            }
            auto codec = GetAudioCodec();
            if (codec->output_volume() > 0) {
                saved_volume_ = codec->output_volume();
                codec->SetOutputVolume(0);
                GetDisplay()->ShowNotification("Muted");
            } else {
                codec->SetOutputVolume(saved_volume_ > 0 ? saved_volume_ : 70);
                GetDisplay()->ShowNotification("Sound on");
            }
        });
        key_button_.OnLongPress([this]() {
            ToggleScreen();
        });

        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

#if CONFIG_USE_DEVICE_AEC
        boot_button_.OnDoubleClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateIdle) {
                app.SetAecMode(app.GetAecMode() == kAecOff ? kAecOnDeviceSide : kAecOff);
            }
        });
#endif
    }

    void InitializeDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = EXAMPLE_PIN_NUM_LCD_CS;
        io_config.dc_gpio_num = GPIO_NUM_NC;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 32;
        io_config.lcd_param_bits = 8;
        io_config.flags.quad_mode = true;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片
        ESP_LOGD(TAG, "Install LCD driver");
        const co5300_vendor_config_t vendor_config = {
            .init_cmds = &vendor_specific_init[0],
            .init_cmds_size = sizeof(vendor_specific_init) / sizeof(co5300_lcd_init_cmd_t),
            .flags = {
                .use_qspi_interface = 1,
            }};

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = EXAMPLE_PIN_NUM_LCD_RST;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        panel_config.vendor_config = (void* )&vendor_config;
        ESP_ERROR_CHECK(esp_lcd_new_panel_co5300(panel_io, &panel_config, &panel));
        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, false);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_disp_on_off(panel, true);
        display_ = new CustomLcdDisplay(panel_io, panel,
                                        DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
        backlight_ = new CustomBacklight(panel_io);
        backlight_->RestoreBrightness();
    }

    void InitializeTouch() {
        esp_lcd_touch_handle_t tp;
        esp_lcd_touch_config_t tp_cfg = {
            .x_max = DISPLAY_WIDTH - 1,
            .y_max = DISPLAY_HEIGHT - 1,
            .rst_gpio_num = PIN_NUM_TOUCH_RST,
            .int_gpio_num = PIN_NUM_TOUCH_INT,
            .levels = {
                .reset = 0,
                .interrupt = 0,
            },
            .flags = {
                .swap_xy = 0,
                .mirror_x = 1,
                .mirror_y = 1,
            },
        };
        esp_lcd_panel_io_handle_t tp_io_handle = NULL;
        esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_CST9217_CONFIG();
        tp_io_config.scl_speed_hz = 400*  1000;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus_, &tp_io_config, &tp_io_handle));
        ESP_LOGI(TAG, "Initialize touch controller");
        ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_cst9217(tp_io_handle, &tp_cfg, &tp));
        touch_ = tp;
        {
            Settings settings("tigger", false);
            touch_mode_ = settings.GetInt("touch_mode", 3) & 7;
        }
        ApplyTouchMode();
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = lv_display_get_default(),
            .handle = tp,
        };
        lvgl_port_add_touch(&touch_cfg);
        ESP_LOGI(TAG, "Touch panel initialized successfully");
    }

    // 初始化工具
    void InitializeTools() {
        auto &mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.screen.show_info",
            "Show a text card on the device screen, on top of the face. Use it whenever the answer "
            "has details worth reading: search or web results, prices, lists, steps, comparisons, "
            "translations or vocabulary. Keep it short: a title and up to about 8 short lines; "
            "use '- ' bullets and line breaks. Write in the user's language. Speak a brief summary "
            "out loud as usual; the card holds the details. The user taps the card to close it.\n"
            "Args:\n  title: short heading\n  content: the text to show (newlines allowed)\n"
            "  seconds: how long to keep it on screen (0 = until tapped)",
            PropertyList({
                Property("title", kPropertyTypeString, std::string("")),
                Property("content", kPropertyTypeString),
                Property("seconds", kPropertyTypeInteger, 45, 0, 600),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                auto title = properties["title"].value<std::string>();
                auto content = properties["content"].value<std::string>();
                int seconds = properties["seconds"].value<int>();
                ShowInfoCard(title, content, seconds);
                return true;
            });
        mcp_server.AddTool("self.system.reconfigure_wifi",
            "End this conversation and enter WiFi configuration mode.\n"
            "**CAUTION** You must ask the user to confirm this action.",
            PropertyList(), [this](const PropertyList& properties) {
                EnterWifiConfigMode();
                return true;
            });
    }

public:
    WaveshareEsp32s3TouchAMOLED2inch16() : boot_button_(BOOT_BUTTON_GPIO), key_button_(KEY_BUTTON_GPIO) {
        InitializePowerSaveTimer();
        InitializeCodecI2c();
#if CONFIG_BOARD_TYPE_WAVESHARE_ESP32_S3_TOUCH_AMOLED_1_75
        InitializeTca9554();
#endif
        InitializeAxp2101();
        InitializeSpi();
        InitializeDisplay();
        InitializeTouch();
        InitializeSettingsUi();
        InitializeButtons();
        InitializeTools();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static BoxAudioCodec audio_codec(
            i2c_bus_, 
            AUDIO_INPUT_SAMPLE_RATE, 
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, 
            AUDIO_I2S_GPIO_BCLK, 
            AUDIO_I2S_GPIO_WS, 
            AUDIO_I2S_GPIO_DOUT, 
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN, 
            AUDIO_CODEC_ES8311_ADDR, 
            AUDIO_CODEC_ES7210_ADDR, 
            AUDIO_INPUT_REFERENCE);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        return backlight_;
    }

    virtual bool GetBatteryLevel(int &level, bool &charging, bool &discharging) override {
        static bool last_discharging = false;
        charging = pmic_->IsCharging();
        discharging = pmic_->IsDischarging();
        if (discharging != last_discharging)
        {
            power_save_timer_->SetEnabled(discharging);
            last_discharging = discharging;
        }

        level = pmic_->GetBatteryLevel();
        return true;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
        }
        WifiBoard::SetPowerSaveLevel(level);
    }
};

DECLARE_BOARD(WaveshareEsp32s3TouchAMOLED2inch16);
