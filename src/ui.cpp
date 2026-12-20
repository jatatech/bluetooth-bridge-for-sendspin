#include "ui.h"
#include "bluetooth.h"
#include "board.h"
#include "cover_colour.h"
#include "player.h"
#include "update.h"

#include <algorithm>
#include <atomic>
#include <utility>
#include <cstdio>
#include <cstring>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"

namespace ui {
namespace {

constexpr char tag[] = "ui";
constexpr uint32_t lv_buf_lines = 40;
constexpr uint32_t hide_controls_ms = 8000;
constexpr uint32_t active_poll_ms = 6;
constexpr uint32_t idle_poll_ms = 40;

Callbacks cb{};
esp_lcd_panel_handle_t panel = nullptr;
esp_lcd_touch_handle_t tp = nullptr;
lv_display_t *disp = nullptr;
lv_obj_t *tabs = nullptr;
bool touch_irq = false;
bool refresh_requested = true;

// Now Playing widgets
lv_obj_t *lbl_status = nullptr;
lv_obj_t *img_art = nullptr;
lv_obj_t *player_view = nullptr;
lv_obj_t *cover = nullptr;
lv_obj_t *record = nullptr;
lv_obj_t *header = nullptr;
lv_obj_t *controls = nullptr;
lv_obj_t *btn_prev = nullptr;
lv_obj_t *btn_toggle = nullptr;
lv_obj_t *btn_next = nullptr;
lv_obj_t *btn_group = nullptr;
lv_obj_t *update_dot = nullptr;
lv_obj_t *btn_back = nullptr;
enum class PlayerLayout { Normal, Listening, Ready, ReadyControls };
PlayerLayout player_layout = PlayerLayout::Normal;
bool reveal_requested = false;
bool showing_pause = false;
lv_obj_t *lbl_title = nullptr;
lv_obj_t *lbl_artist = nullptr;
lv_obj_t *lbl_album = nullptr;
lv_obj_t *bar_progress = nullptr;
lv_obj_t *lbl_elapsed = nullptr;
lv_obj_t *lbl_duration = nullptr;
lv_obj_t *lbl_vol_icon = nullptr;
lv_obj_t *slider_vol = nullptr;
lv_obj_t *lbl_volume = nullptr;
lv_obj_t *lbl_brightness = nullptr;
lv_obj_t *slider_light = nullptr;
lv_obj_t *lbl_output = nullptr;
lv_obj_t *sw_spk = nullptr;
lv_obj_t *sw_bt = nullptr;
lv_image_dsc_t art_dsc{};
uint8_t *art_local_buf = nullptr;
uint32_t last_art_ver = 0;
bool vol_dragging = false;

// Bluetooth tab widgets
lv_obj_t *lbl_bt_state = nullptr;
lv_obj_t *lbl_bt_target = nullptr;
lv_obj_t *btn_bt_forget = nullptr;
lv_obj_t *btn_scan = nullptr;
lv_obj_t *bt_list = nullptr;
lv_obj_t *slider_bt_delay = nullptr;
lv_obj_t *lbl_bt_delay = nullptr;

// Setup tab widgets
lv_obj_t *lbl_pair_state = nullptr;
lv_obj_t *lbl_pair_code = nullptr;
lv_obj_t *form = nullptr;
lv_obj_t *ta_ssid = nullptr;
lv_obj_t *ta_pass = nullptr;
lv_obj_t *ta_host = nullptr;
lv_obj_t *ta_port = nullptr;
lv_obj_t *lbl_setup_msg = nullptr;
lv_obj_t *btn_save = nullptr;
enum class Save { Idle, Pending, Failed, Saved };
std::atomic<Save> save_state{Save::Idle};
Settings save_request; // UI owns it while idle. Main task owns it while pending.
lv_obj_t *kb = nullptr;

// Firmware tab widgets
lv_obj_t *lbl_version = nullptr;
lv_obj_t *lbl_update = nullptr;
lv_obj_t *bar_update = nullptr;
lv_obj_t *btn_update = nullptr;
lv_obj_t *btn_confirm = nullptr;
char offered_version[sizeof(updates::Snapshot::latest)]{};
bool confirming_update = false;

// Palette
const lv_color_t col_bg = lv_color_hex(0x111318);
const lv_color_t col_card = lv_color_hex(0x1C2028);
const lv_color_t col_text = lv_color_hex(0xF0F2F5);
const lv_color_t col_muted = lv_color_hex(0xAFBDCA);
const lv_color_t col_secondary = lv_color_hex(0xD5DCE6);
const lv_color_t col_accent = lv_color_hex(0x83E4D6);
const lv_color_t col_danger = lv_color_hex(0xA73745);

constexpr uint32_t backlight_duty(int percent) {
    return (std::clamp(percent, player::min_brightness, 100) * 1023 + 50) / 100;
}

static_assert(backlight_duty(0) > 0 && backlight_duty(85) == 870 && backlight_duty(100) == 1023);

bool apply_backlight(int percent) {
    // Only this UI task adjusts the channel. The combined duty/fade API
    // requires the fade ISR even for an immediate update in ESP-IDF 6.1.
    auto err = ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, backlight_duty(percent));
    if (err == ESP_OK) err = ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    ESP_ERROR_CHECK_WITHOUT_ABORT(err);
    return err == ESP_OK;
}

void init_backlight() {
    ledc_timer_config_t tcfg{};
    tcfg.speed_mode = LEDC_LOW_SPEED_MODE;
    tcfg.timer_num = LEDC_TIMER_0;
    tcfg.duty_resolution = LEDC_TIMER_10_BIT;
    tcfg.freq_hz = 5000;
    tcfg.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK_WITHOUT_ABORT(ledc_timer_config(&tcfg));

    ledc_channel_config_t ccfg{};
    ccfg.gpio_num = board::lcd_bl_pwm;
    ccfg.speed_mode = LEDC_LOW_SPEED_MODE;
    ccfg.channel = LEDC_CHANNEL_0;
    ccfg.timer_sel = LEDC_TIMER_0;
    ccfg.duty = backlight_duty(player::brightness());
    ccfg.flags.output_invert = true; // Waveshare BL_PWM is active low.
    ESP_ERROR_CHECK_WITHOUT_ABORT(ledc_channel_config(&ccfg));
}

void lvgl_flush(lv_display_t *d, const lv_area_t *area, uint8_t *px_map) {
    esp_lcd_panel_draw_bitmap(panel, area->x1, area->y1, area->x2 + 1, area->y2 + 1, px_map);
    lv_display_flush_ready(d);
}

void touch_interrupt(esp_lcd_touch_handle_t touch) {
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(static_cast<SemaphoreHandle_t>(touch->config.user_data), &wake);
    if (wake) portYIELD_FROM_ISR();
}

void lvgl_touch_read(lv_indev_t *indev, lv_indev_data_t *data) {
    const auto previous = lv_indev_get_state(indev);
    uint8_t count = 0;
    esp_lcd_touch_point_data_t point{};
    if (esp_lcd_touch_read_data(tp) != ESP_OK || esp_lcd_touch_get_data(tp, &point, &count, 1) != ESP_OK) {
        // A failed bus transaction is not a finger release.
        data->state = previous;
        return;
    }
    const bool pressed = count > 0;
    if (pressed) {
        data->point.x = point.x;
        data->point.y = point.y;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
    if (data->state != previous) {
        // Do not wait for another display interval for tap feedback.
        lv_timer_ready(lv_display_get_refr_timer(disp));
        if (touch_irq) {
            lv_timer_set_period(lv_indev_get_read_timer(indev), pressed ? active_poll_ms : idle_poll_ms);
        }
    }
}

void set_label(lv_obj_t *label, const char *value) {
    if (std::strcmp(lv_label_get_text(label), value)) lv_label_set_text(label, value);
}

void format_ms(char *out, size_t len, uint32_t ms) {
    const uint32_t s = ms / 1000;
    std::snprintf(out, len, "%u:%02u", static_cast<unsigned>(s / 60), static_cast<unsigned>(s % 60));
}

lv_obj_t *make_card(lv_obj_t *parent, int w, int h) {
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_bg_color(c, col_card, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_radius(c, 14, 0);
    lv_obj_set_style_pad_all(c, 14, 0);
    lv_obj_set_scrollable(c, false);
    return c;
}

lv_obj_t *make_btn(lv_obj_t *parent, const char *text, lv_color_t bg, lv_event_cb_t evt,
                   void *user_data = nullptr, int w = LV_SIZE_CONTENT, int h = 44) {
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, bg, 0);
    lv_obj_set_style_bg_color(b, lv_color_lighten(bg, LV_OPA_30), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(b, 3);
    lv_obj_set_style_radius(b, 12, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_hor(b, 16, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l, lv_color_eq(bg, col_accent) ? col_bg : col_text, 0);
    lv_obj_center(l);
    if (evt) lv_obj_add_event_cb(b, evt, LV_EVENT_CLICKED, user_data);
    return b;
}

void close_keyboard() {
    lv_obj_set_hidden(kb, true);
    lv_keyboard_set_textarea(kb, nullptr);
    lv_obj_set_hidden(ta_pass, false);
    lv_obj_set_y(form, 0);
    lv_obj_set_y(lbl_pair_code, -20);
}

void kb_ta_focus(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *ta = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (code == LV_EVENT_FOCUSED || code == LV_EVENT_CLICKED) {
        // Keep the active pair of fields above the keyboard, even on a
        // second tap after dismissing the keyboard with Done.
        const bool lower = ta == ta_host || ta == ta_port;
        lv_obj_set_hidden(ta_pass, lower);
        lv_obj_set_y(form, lower ? -140 : 0);
        lv_obj_set_y(lbl_pair_code, -60);
        lv_keyboard_set_mode(kb, ta == ta_port ? LV_KEYBOARD_MODE_NUMBER : LV_KEYBOARD_MODE_TEXT_LOWER);
        lv_keyboard_set_textarea(kb, ta);
        lv_obj_set_hidden(kb, false);
    } else if (code == LV_EVENT_DEFOCUSED || code == LV_EVENT_READY || code == LV_EVENT_CANCEL) {
        close_keyboard();
    }
}

void on_save_clicked(lv_event_t *) {
    if (save_state != Save::Idle || !cb.settings || !cb.save_settings || !cb.request_restart) return;
    Settings next = *cb.settings;
    JsonDocument doc;
    doc["ssid"] = lv_textarea_get_text(ta_ssid);
    doc["password"] = lv_textarea_get_text(ta_pass);
    doc["host"] = lv_textarea_get_text(ta_host);
    doc["port"] = static_cast<int>(strtol(lv_textarea_get_text(ta_port), nullptr, 10));
    if (!next.update(doc.as<JsonObjectConst>())) {
        lv_label_set_text(lbl_setup_msg, "Check Wi-Fi name, password (8+), host and port.");
        return;
    }
    lv_obj_set_disabled(btn_save, true);
    lv_label_set_text(lbl_setup_msg, "Saving settings...");
    save_request = std::move(next);
    save_state = Save::Pending;
}

void on_bt_connect_clicked(lv_event_t *e) {
    const auto *addr = static_cast<const char *>(lv_event_get_user_data(e));
    if (addr && *addr) bt::connect(addr);
    refresh_requested = true;
}

void show_volume(int volume, bool muted = false) {
    char percent[8];
    std::snprintf(percent, sizeof(percent), "%d%%", volume);
    set_label(lbl_volume, percent);
    set_label(lbl_vol_icon, muted || volume == 0 ? LV_SYMBOL_MUTE :
                            volume < 50 ? LV_SYMBOL_VOLUME_MID : LV_SYMBOL_VOLUME_MAX);
}

void volume_event(lv_event_t *e) {
    static uint32_t last_sent_ms;
    const auto event = lv_event_get_code(e);
    if (event == LV_EVENT_PRESSED) {
        vol_dragging = true;
        last_sent_ms = lv_tick_get() - 50;
    } else if (event == LV_EVENT_PRESS_LOST) {
        vol_dragging = false;
        refresh_requested = true;
    } else if (event == LV_EVENT_VALUE_CHANGED || event == LV_EVENT_RELEASED) {
        const int value = lv_slider_get_value(slider_vol);
        show_volume(value);
        // Keep the thumb and readout local. Send at most 20 updates/s during
        // a drag and always commit the final value when the finger lifts.
        auto *input = lv_indev_active();
        const bool dragging = vol_dragging && input && lv_indev_get_state(input) == LV_INDEV_STATE_PRESSED;
        if (!player::held() && (event == LV_EVENT_RELEASED || (dragging && lv_tick_elaps(last_sent_ms) >= 50))) {
            player::set_volume(value);
            last_sent_ms = lv_tick_get();
        }
        if (event == LV_EVENT_RELEASED) vol_dragging = false;
    }
}

lv_obj_t *label(lv_obj_t *parent, const char *text, const lv_font_t *font, lv_color_t colour) {
    auto *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, colour, 0);
    return l;
}

lv_obj_t *layer(lv_obj_t *parent, int w, int h) {
    auto *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_clickable(obj, false);
    return obj;
}

void style_slider(lv_obj_t *slider, int w, lv_color_t colour) {
    lv_obj_set_size(slider, w, 8);
    lv_obj_set_ext_click_area(slider, 20);
    lv_obj_set_style_bg_color(slider, col_text, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(slider, LV_OPA_20, LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider, colour, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, col_text, LV_PART_KNOB);
    lv_obj_set_style_pad_all(slider, 7, LV_PART_KNOB);
}

lv_obj_t *transport_button(const char *symbol, int x, lv_event_cb_t action, bool primary = false) {
    const int size = primary ? 76 : 64;
    auto *button = make_btn(controls, symbol, col_text, action, nullptr, size, size);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_all(button, 0, 0);
    lv_obj_set_style_bg_opa(button, primary ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(button, primary ? LV_OPA_70 : LV_OPA_20, LV_STATE_PRESSED);
    lv_obj_set_style_opa(button, LV_OPA_30, LV_STATE_DISABLED);
    auto *icon = lv_obj_get_child(button, 0);
    lv_obj_set_style_text_color(icon, primary ? col_bg : col_text, 0);
    lv_obj_set_style_text_font(icon, primary ? &lv_font_montserrat_28 : &lv_font_montserrat_24, 0);
    lv_obj_set_pos(button, x - size / 2, 337 - size / 2);
    return button;
}

void show_settings(bool open) {
    close_keyboard();
    lv_obj_set_hidden(player_view, open);
    lv_obj_set_hidden(tabs, !open);
    lv_obj_set_hidden(btn_back, !open);
    if (open) lv_tabview_set_active(tabs, 0, LV_ANIM_OFF);
    refresh_requested = true;
}

// Move the same cover and labels. No extra framebuffer, opacity animation or
// rescaling of the normal 352 px artwork during playback.
void layout_player(PlayerLayout layout) {
    player_layout = layout;
    const bool quiet = layout == PlayerLayout::Listening;
    const bool ready = layout == PlayerLayout::Ready || layout == PlayerLayout::ReadyControls;
    lv_obj_set_hidden(header, quiet);
    lv_obj_set_hidden(controls, quiet || layout == PlayerLayout::Ready);
    lv_obj_set_x(controls, ready ? -196 : 0);
    lv_obj_set_hidden(cover, ready);
    lv_obj_set_hidden(lbl_album, quiet || ready);
    if (ready) {
        const int y = layout == PlayerLayout::Ready ? 210 : 146;
        lv_obj_set_size(lbl_title, 744, 40);
        lv_obj_align(lbl_title, LV_ALIGN_TOP_MID, 0, y);
        lv_obj_set_size(lbl_artist, 744, 30);
        lv_obj_set_pos(lbl_artist, 28, y + 52);
        return;
    }
    lv_obj_set_pos(cover, quiet ? (board::lcd_width - player::art_size) / 2 : 32, quiet ? 20 : 80);
    lv_obj_set_size(lbl_title, quiet ? 744 : 344, quiet ? 40 : LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(lbl_title, quiet ? 40 : 80, 0);
    lv_obj_align(lbl_title, LV_ALIGN_BOTTOM_MID, quiet ? 0 : 196, quiet ? -54 : -327);
    lv_obj_set_size(lbl_artist, quiet ? 744 : 344, 30);
    lv_obj_set_pos(lbl_artist, quiet ? 28 : 424, quiet ? 431 : 161);
    lv_obj_set_size(bar_progress, quiet ? 800 : 344, quiet ? 4 : 6);
    lv_obj_set_pos(bar_progress, quiet ? 0 : 424, quiet ? 476 : 242);
    lv_bar_set_range(bar_progress, 0, quiet ? 800 : 344);
}

void rgb_image(lv_image_dsc_t &image, const uint8_t *pixels, int width, int height) {
    image.header.magic = LV_IMAGE_HEADER_MAGIC;
    image.header.cf = LV_COLOR_FORMAT_RGB565;
    image.header.w = width;
    image.header.h = height;
    image.header.stride = width * 2;
    image.data_size = width * height * 2;
    image.data = pixels;
}

void colour_player(uint32_t colour) {
    // An ordinary dark RGB565 gradient has visible bands. Dither a narrow
    // strip once per cover, then let LVGL tile it across the panel.
    constexpr int w = 32, h = board::lcd_height;
    static auto *strip = static_cast<uint16_t *>(lv_malloc(w * h * sizeof(uint16_t)));
    static lv_image_dsc_t tile{};
    if (!strip) {
        lv_obj_set_style_bg_color(player_view, lv_color_hex(colour), 0);
        lv_obj_set_style_bg_opa(player_view, LV_OPA_COVER, 0);
        return;
    }
    const auto top = lv_color_hex(colour);
    uint32_t noise = 1;
    for (int y = 0; y < h; ++y) {
        const int r = (top.red * (h - y) + 11 * y) / h;
        const int g = (top.green * (h - y) + 13 * y) / h;
        const int b = (top.blue * (h - y) + 19 * y) / h;
        for (int x = 0; x < w; ++x) {
            noise = noise * 1664525U + 1013904223U;
            const int d = noise >> 29;
            strip[y * w + x] = ((r + d) >> 3) << 11 | ((g + d / 2) >> 2) << 5 | ((b + d) >> 3);
        }
    }
    if (!tile.data) {
        rgb_image(tile, reinterpret_cast<uint8_t *>(strip), w, h);
        lv_obj_set_style_bg_image_tiled(player_view, true, 0);
        lv_obj_set_style_bg_image_src(player_view, &tile, 0);
    } else {
        lv_image_cache_drop(&tile);
        lv_obj_invalidate(player_view);
    }
}

void build_player(lv_obj_t *scr) {
    player_view = layer(scr, board::lcd_width, board::lcd_height);
    colour_player(cover_colour(nullptr, 0, 0));
    lv_obj_set_clickable(player_view, true);
    lv_obj_add_event_cb(player_view, [](lv_event_t *) {
        // Controls stay hidden until release, so the wake gesture can never
        // become a skip, volume adjustment or pause.
        if (player_layout == PlayerLayout::Ready) reveal_requested = true;
        refresh_requested = true;
    }, LV_EVENT_RELEASED, nullptr);

    cover = layer(player_view, player::art_size, player::art_size);
    record = layer(cover, player::art_size, player::art_size);
    lv_obj_set_style_bg_color(record, lv_color_hex(0x152335), 0);
    lv_obj_set_style_bg_opa(record, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(record, 12, 0);
    // A vinyl sleeve for radio and other sources with no cover.
    for (int diameter : {296, 274, 250, 238, 208, 180, 166, 112}) {
        auto *ring = layer(record, diameter, diameter);
        lv_obj_center(ring);
        lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_color(ring, lv_color_hex(0x374353), 0);
        lv_obj_set_style_border_width(ring, 1, 0);
        lv_obj_set_style_bg_color(ring, diameter == 112 ? col_accent : col_bg, 0);
        lv_obj_set_style_bg_opa(ring, LV_OPA_COVER, 0);
    }
    lv_obj_center(label(record, LV_SYMBOL_AUDIO, &lv_font_montserrat_32, col_bg));
    img_art = lv_image_create(cover);
    lv_obj_set_size(img_art, player::art_size, player::art_size);
    lv_image_set_inner_align(img_art, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_set_hidden(img_art, true);

    lbl_title = label(player_view, "", &lv_font_montserrat_32, col_text);
    lbl_artist = label(player_view, "", &lv_font_montserrat_20, col_secondary);
    lbl_album = label(player_view, "", &lv_font_montserrat_16, col_secondary);
    for (auto *l : {lbl_title, lbl_artist, lbl_album}) {
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    lv_obj_set_size(lbl_album, 344, 22);
    lv_obj_set_pos(lbl_album, 424, 198);

    bar_progress = lv_bar_create(player_view);
    lv_obj_set_style_bg_color(bar_progress, col_text, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar_progress, LV_OPA_20, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar_progress, col_text, LV_PART_INDICATOR);

    header = layer(player_view, board::lcd_width, 76);
    lbl_status = label(header, "", &lv_font_montserrat_14, col_text);
    lv_obj_set_style_text_letter_space(lbl_status, 2, 0);
    lv_obj_set_pos(lbl_status, 32, 28);
    lv_obj_set_size(lbl_status, 380, 22);
    lv_label_set_long_mode(lbl_status, LV_LABEL_LONG_DOT);
    auto header_button = [](const char *text, int x, int width, lv_event_cb_t action) {
        auto *b = make_btn(header, text, col_text, action, nullptr, width, 48);
        lv_obj_set_style_bg_opa(b, LV_OPA_10, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_30, LV_STATE_PRESSED);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_pos(b, x, 14);
        return b;
    };
    btn_group = header_button("Switch group", 448, 160, [](lv_event_t *) { player::switch_group(); });
    lv_obj_set_hidden(btn_group, true);
    header_button(LV_SYMBOL_SETTINGS "  Settings", 624, 144, [](lv_event_t *) { show_settings(true); });
    // Keep the badge outside the button's content and let taps pass through to Settings.
    update_dot = layer(header, 14, 14);
    lv_obj_set_style_radius(update_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(update_dot, col_accent, 0);
    lv_obj_set_style_bg_opa(update_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(update_dot, col_bg, 0);
    lv_obj_set_style_border_width(update_dot, 2, 0);
    lv_obj_set_pos(update_dot, 750, 12);
    lv_obj_set_hidden(update_dot, true);

    controls = layer(player_view, board::lcd_width, board::lcd_height);
    lbl_elapsed = label(controls, "", &lv_font_montserrat_14, col_secondary);
    lv_obj_set_pos(lbl_elapsed, 424, 256);
    lbl_duration = label(controls, "", &lv_font_montserrat_14, col_secondary);
    lv_obj_align(lbl_duration, LV_ALIGN_TOP_RIGHT, -32, 256);
    btn_prev = transport_button(LV_SYMBOL_PREV, 488, [](lv_event_t *) {
        if (!player::held()) player::prev();
    });
    btn_toggle = transport_button(LV_SYMBOL_PLAY, 596, [](lv_event_t *) {
        if (player::held()) return;
        if (showing_pause) player::pause();
        else player::play();
    }, true);
    btn_next = transport_button(LV_SYMBOL_NEXT, 704, [](lv_event_t *) {
        if (!player::held()) player::next();
    });

    lbl_vol_icon = label(controls, LV_SYMBOL_VOLUME_MAX, &lv_font_montserrat_20, col_text);
    lv_obj_set_pos(lbl_vol_icon, 424, 407);
    lbl_volume = label(controls, "", &lv_font_montserrat_16, col_text);
    lv_obj_align(lbl_volume, LV_ALIGN_TOP_RIGHT, -32, 410);
    slider_vol = lv_slider_create(controls);
    style_slider(slider_vol, 238, col_text);
    lv_obj_set_pos(slider_vol, 468, 416);
    lv_slider_set_range(slider_vol, 0, 100);
    lv_slider_set_value(slider_vol, player::volume(), LV_ANIM_OFF);
    lv_obj_add_event_cb(slider_vol, volume_event, LV_EVENT_ALL, nullptr);
    layout_player(PlayerLayout::Normal);
}

void build_preferences(lv_obj_t *tab) {
    lv_obj_set_style_pad_all(tab, 14, 0);
    lv_obj_set_scrollable(tab, false);
    auto *outputs = make_card(tab, 772, 190);
    lv_obj_set_style_pad_all(outputs, 24, 0);
    auto *heading = label(outputs, "Audio output", &lv_font_montserrat_20, col_text);
    lv_obj_set_pos(heading, 0, 0);
    auto add_output = [&](const char *name, int y, bool checked, lv_event_cb_t on_change) {
        auto *l = label(outputs, name, &lv_font_montserrat_20, col_text);
        lv_obj_set_pos(l, 0, y + 6);
        auto *sw = lv_switch_create(outputs);
        lv_obj_set_size(sw, 64, 36);
        lv_obj_set_ext_click_area(sw, 8);
        lv_obj_set_style_bg_color(sw, lv_color_hex(0x465363), 0);
        lv_obj_set_style_bg_color(sw, col_accent,
                                  static_cast<lv_style_selector_t>(LV_PART_INDICATOR) | LV_STATE_CHECKED);
        lv_obj_set_style_anim_duration(sw, 60, 0);
        lv_obj_set_checked(sw, checked);
        lv_obj_align(sw, LV_ALIGN_TOP_RIGHT, 0, y);
        lv_obj_add_event_cb(sw, on_change, LV_EVENT_VALUE_CHANGED, nullptr);
        return sw;
    };
    sw_spk = add_output(LV_SYMBOL_AUDIO "   Built-in speaker", 46, player::speaker_output(),
        [](lv_event_t *) { player::set_speaker_output(lv_obj_has_state(sw_spk, LV_STATE_CHECKED)); });
    sw_bt = add_output(LV_SYMBOL_BLUETOOTH "   Bluetooth speaker", 104, player::bt_output(),
        [](lv_event_t *) { player::set_bt_output(lv_obj_has_state(sw_bt, LV_STATE_CHECKED)); });
    lbl_output = label(outputs, "", &lv_font_montserrat_16, col_muted);
    lv_obj_align(lbl_output, LV_ALIGN_TOP_RIGHT, -92, 112);

    auto *display = make_card(tab, 772, 170);
    lv_obj_set_style_pad_all(display, 24, 0);
    lv_obj_align(display, LV_ALIGN_BOTTOM_MID, 0, 0);
    label(display, "Backlight brightness", &lv_font_montserrat_20, col_text);
    lbl_brightness = label(display, "", &lv_font_montserrat_20, col_text);
    lv_label_set_text_fmt(lbl_brightness, "%d%%", player::brightness());
    lv_obj_align(lbl_brightness, LV_ALIGN_TOP_RIGHT, 0, 0);
    slider_light = lv_slider_create(display);
    style_slider(slider_light, 696, col_accent);
    lv_obj_align(slider_light, LV_ALIGN_TOP_MID, 0, 66);
    lv_slider_set_range(slider_light, player::min_brightness, 100);
    lv_slider_set_value(slider_light, player::brightness(), LV_ANIM_OFF);
    lv_obj_add_event_cb(slider_light, [](lv_event_t *e) {
        const auto event = lv_event_get_code(e);
        if (event == LV_EVENT_RELEASED) {
            player::set_brightness(lv_slider_get_value(slider_light));
        } else if (event == LV_EVENT_VALUE_CHANGED || event == LV_EVENT_PRESS_LOST) {
            if (event == LV_EVENT_PRESS_LOST)
                lv_slider_set_value(slider_light, player::brightness(), LV_ANIM_OFF);
            const int level = lv_slider_get_value(slider_light);
            if (apply_backlight(level)) {
                lv_label_set_text_fmt(lbl_brightness, "%d%%", level);
            } else {
                lv_slider_set_value(slider_light, player::brightness(), LV_ANIM_OFF);
                set_label(lbl_brightness, "Unavailable");
            }
        }
    }, LV_EVENT_ALL, nullptr);
    lv_obj_align(label(display, "Dim", &lv_font_montserrat_16, col_muted), LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_align(label(display, "Bright", &lv_font_montserrat_16, col_muted), LV_ALIGN_BOTTOM_RIGHT, 0, 0);
}

void build_bt_tab(lv_obj_t *tab) {
    lv_obj_set_style_bg_color(tab, col_bg, 0);
    lv_obj_set_style_pad_all(tab, 14, 0);
    lv_obj_set_scrollable(tab, false);

    lv_obj_t *top = make_card(tab, 772, 92);
    lv_obj_align(top, LV_ALIGN_TOP_MID, 0, 0);

    lbl_bt_state = lv_label_create(top);
    lv_label_set_text(lbl_bt_state, "Bluetooth: Starting");
    lv_obj_set_style_text_font(lbl_bt_state, &lv_font_montserrat_20, 0);
    lv_obj_set_size(lbl_bt_state, 468, 26);
    lv_label_set_long_mode(lbl_bt_state, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(lbl_bt_state, col_text, 0);
    lv_obj_align(lbl_bt_state, LV_ALIGN_TOP_LEFT, 0, 4);

    lbl_bt_target = lv_label_create(top);
    lv_obj_set_size(lbl_bt_target, 468, 22);
    lv_label_set_long_mode(lbl_bt_target, LV_LABEL_LONG_DOT);
    lv_label_set_text(lbl_bt_target, "No device paired");
    lv_obj_set_style_text_color(lbl_bt_target, col_muted, 0);
    lv_obj_align(lbl_bt_target, LV_ALIGN_BOTTOM_LEFT, 0, -4);

    btn_bt_forget = make_btn(top, "Forget", col_danger, [](lv_event_t *) {
        bt::forget();
        refresh_requested = true;
    }, nullptr, 110, 44);
    lv_obj_align(btn_bt_forget, LV_ALIGN_RIGHT_MID, -150, 0);
    lv_obj_set_hidden(btn_bt_forget, true);

    btn_scan = make_btn(top, "Scan Devices", col_accent, [](lv_event_t *) {
        set_label(lbl_bt_state, bt::scan() ? "Bluetooth: Scanning..." : "Scan unavailable");
        lv_obj_set_disabled(btn_scan, true);
    }, nullptr, 140, 44);
    lv_obj_align(btn_scan, LV_ALIGN_RIGHT_MID, 0, 0);

    lv_obj_t *delay_card = make_card(tab, 772, 58);
    lv_obj_align(delay_card, LV_ALIGN_TOP_MID, 0, 102);

    lv_obj_t *lbl_dtitle = lv_label_create(delay_card);
    lv_label_set_text(lbl_dtitle, "Speaker delay (BT sync)");
    lv_obj_set_style_text_font(lbl_dtitle, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(lbl_dtitle, col_text, 0);
    lv_obj_align(lbl_dtitle, LV_ALIGN_LEFT_MID, 0, 0);

    slider_bt_delay = lv_slider_create(delay_card);
    style_slider(slider_bt_delay, 380, col_accent);
    lv_slider_set_range(slider_bt_delay, 0, 1000);
    lv_slider_set_value(slider_bt_delay, player::bt_delay_ms(), LV_ANIM_OFF);
    lv_obj_align(slider_bt_delay, LV_ALIGN_CENTER, 70, 0);

    lbl_bt_delay = lv_label_create(delay_card);
    char dbuf[24];
    std::snprintf(dbuf, sizeof(dbuf), "%d ms", player::bt_delay_ms());
    lv_label_set_text(lbl_bt_delay, dbuf);
    lv_obj_set_style_text_font(lbl_bt_delay, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(lbl_bt_delay, col_muted, 0);
    lv_obj_align(lbl_bt_delay, LV_ALIGN_RIGHT_MID, 0, 0);

    lv_obj_add_event_cb(slider_bt_delay, [](lv_event_t *) {
        const int v = (lv_slider_get_value(slider_bt_delay) + 5) / 10 * 10;
        char b[24];
        std::snprintf(b, sizeof(b), "%d ms", v);
        set_label(lbl_bt_delay, b);
    }, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_event_cb(slider_bt_delay, [](lv_event_t *) {
        const int v = (lv_slider_get_value(slider_bt_delay) + 5) / 10 * 10;
        player::set_bt_delay_ms(v);
    }, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(slider_bt_delay, [](lv_event_t *) {
        const int v = player::bt_delay_ms();
        lv_slider_set_value(slider_bt_delay, v, LV_ANIM_OFF);
        lv_label_set_text_fmt(lbl_bt_delay, "%d ms", v);
    }, LV_EVENT_PRESS_LOST, nullptr);

    bt_list = lv_obj_create(tab);
    lv_obj_set_size(bt_list, 772, 218);
    lv_obj_align(bt_list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(bt_list, col_card, 0);
    lv_obj_set_style_border_width(bt_list, 0, 0);
    lv_obj_set_style_radius(bt_list, 14, 0);
    lv_obj_set_flex_flow(bt_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(bt_list, 8, 0);
}

void build_setup_tab(lv_obj_t *tab) {
    lv_obj_set_style_bg_color(tab, col_bg, 0);
    lv_obj_set_style_pad_all(tab, 14, 0);
    lv_obj_set_scrollable(tab, false);

    // Sendspin pairing card (left)
    lv_obj_t *pair_card = make_card(tab, 280, 388);
    lv_obj_align(pair_card, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t *h = lv_label_create(pair_card);
    lv_label_set_text(h, "Sendspin Pairing");
    lv_obj_set_style_text_font(h, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(h, col_text, 0);
    lv_obj_align(h, LV_ALIGN_TOP_LEFT, 0, 0);

    lbl_pair_state = lv_label_create(pair_card);
    lv_obj_set_width(lbl_pair_state, 250);
    lv_label_set_text(lbl_pair_state, "Waiting...");
    lv_obj_set_style_text_color(lbl_pair_state, col_muted, 0);
    lv_obj_align(lbl_pair_state, LV_ALIGN_TOP_LEFT, 0, 36);

    lbl_pair_code = lv_label_create(pair_card);
    lv_label_set_text(lbl_pair_code, "");
    lv_obj_set_style_text_font(lbl_pair_code, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(lbl_pair_code, col_accent, 0);
    lv_obj_align(lbl_pair_code, LV_ALIGN_CENTER, 0, -20);

    lv_obj_t *btn_pair = make_btn(pair_card, "Allow Pairing (5 min)", col_accent,
                                  [](lv_event_t *) { player::pair(); }, nullptr, 248, 48);
    lv_obj_align(btn_pair, LV_ALIGN_BOTTOM_MID, 0, -42);

    lv_obj_t *lbl_web_addr = lv_label_create(pair_card);
    lv_obj_set_style_text_font(lbl_web_addr, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lbl_web_addr, col_muted, 0);
    if (cb.hostname) lv_label_set_text_fmt(lbl_web_addr, "http://%s.local/", cb.hostname());
    lv_obj_align(lbl_web_addr, LV_ALIGN_BOTTOM_MID, 0, -6);

    // Wi-Fi & Server form card (right)
    form = make_card(tab, 476, 388);
    lv_obj_align(form, LV_ALIGN_TOP_RIGHT, 0, 0);

    auto add_field = [&](const char *label, int y, const char *val, bool pwd, const char *ph) {
        lv_obj_t *l = lv_label_create(form);
        lv_label_set_text(l, label);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(l, col_muted, 0);
        lv_obj_align(l, LV_ALIGN_TOP_LEFT, 0, y);

        lv_obj_t *ta = lv_textarea_create(form);
        lv_textarea_set_one_line(ta, true);
        lv_obj_set_style_bg_color(ta, col_bg, 0);
        lv_obj_set_style_border_color(ta, lv_color_hex(0x47515F), 0);
        lv_obj_set_style_border_color(ta, col_accent, LV_STATE_FOCUSED);
        lv_obj_set_style_outline_width(ta, 0, LV_STATE_FOCUSED);
        lv_obj_set_style_text_color(ta, col_text, 0);
        lv_obj_set_style_text_color(ta, col_muted, LV_PART_TEXTAREA_PLACEHOLDER);
        lv_obj_set_style_border_color(ta, col_accent, LV_PART_CURSOR);
        lv_obj_set_scrollbar_mode(ta, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_size(ta, 444, 42);
        lv_obj_align(ta, LV_ALIGN_TOP_LEFT, 0, y + 20);
        lv_textarea_set_password_mode(ta, pwd);
        if (ph) lv_textarea_set_placeholder_text(ta, ph);
        if (val) lv_textarea_set_text(ta, val);
        lv_obj_add_event_cb(ta, kb_ta_focus, LV_EVENT_ALL, nullptr);
        return ta;
    };

    const Settings &s = *cb.settings;
    char port_buf[8];
    std::snprintf(port_buf, sizeof(port_buf), "%u", static_cast<unsigned>(s.port));
    ta_ssid = add_field("Wi-Fi Network", 0, s.ssid.c_str(), false, "SSID");
    ta_pass = add_field("Wi-Fi Password", 70, "", true,
                        s.ssid.empty() ? "8-63 characters" : "Leave blank to keep");
    ta_host = add_field("Sendspin Server (IP or hostname)", 140, s.host.c_str(), false, "192.168.1.100");
    ta_port = add_field("Port", 210, port_buf, false, "8927");
    lv_textarea_set_accepted_chars(ta_port, "0123456789");
    lv_textarea_set_max_length(ta_port, 5);

    lbl_setup_msg = lv_label_create(form);
    lv_label_set_text(lbl_setup_msg, "");
    lv_obj_set_style_text_font(lbl_setup_msg, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lbl_setup_msg, col_muted, 0);
    lv_obj_align(lbl_setup_msg, LV_ALIGN_BOTTOM_LEFT, 0, -56);

    btn_save = make_btn(form, "Save & Restart", col_accent, on_save_clicked, nullptr, 444, 46);
    lv_obj_align(btn_save, LV_ALIGN_BOTTOM_MID, 0, 0);
}

void build_firmware_tab(lv_obj_t *tab) {
    lv_obj_set_style_pad_all(tab, 14, 0);
    lv_obj_set_scrollable(tab, false);
    auto *card = make_card(tab, 772, 388);
    lv_obj_set_style_pad_all(card, 36, 0);
    lbl_version = label(card, "", &lv_font_montserrat_20, col_muted);
    lbl_update = label(card, "", &lv_font_montserrat_24, col_text);
    lv_obj_set_width(lbl_update, 700);
    lv_obj_set_y(lbl_update, 70);
    bar_update = lv_bar_create(card);
    lv_obj_set_size(bar_update, 700, 12);
    lv_obj_set_style_bg_color(bar_update, col_accent, LV_PART_INDICATOR);
    lv_obj_align(bar_update, LV_ALIGN_BOTTOM_LEFT, 0, -20);
    btn_update = make_btn(card, "Check for updates", col_accent, [](lv_event_t *) {
        if (offered_version[0]) confirming_update = !confirming_update;
        else updates::check();
        refresh_requested = true;
    }, nullptr, 220, 56);
    lv_obj_set_style_bg_color(btn_update, col_secondary, LV_STATE_CHECKED);
    lv_obj_align(btn_update, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    btn_confirm = make_btn(card, "Install and restart", col_accent, [](lv_event_t *) {
        if (confirming_update) updates::install(offered_version);
        confirming_update = false;
        refresh_requested = true;
    }, nullptr, 220, 56);
    lv_obj_align(btn_confirm, LV_ALIGN_BOTTOM_LEFT, 244, 0);
    lv_obj_set_hidden(btn_confirm, true);
    lv_obj_set_hidden(bar_update, true);
}

void refresh_playback(const char *pstat, bool held, bool online) {
    // LVGL shortens long labels in place for ellipses. Compare against the
    // full text so a truncated title never forces repeated layout and redraw.
    static char title[128]{}, artist[128]{}, album[128]{}, status[128]{};
    auto track_label = [](lv_obj_t *label, char (&previous)[128], const char *value) {
        if (std::strcmp(previous, value)) {
            strlcpy(previous, value, sizeof(previous));
            lv_label_set_text(label, previous);
        }
    };

    const auto np = held ? player::NowPlaying{} : player::now_playing();
    const bool playing = online && np.playing;
    // A stopped group with no title can still accept Play or volume commands.
    const bool ready = np.panel && online && !held && !playing && !np.title[0] && !std::strcmp(pstat, "Ready");
    // Never move the group volume slider under a finger when the source changes.
    if (vol_dragging && np.panel && online && np.can_volume && ready != (player_layout == PlayerLayout::ReadyControls))
        return;

    static bool was_playing = false;
    if (playing && !was_playing) lv_display_trigger_activity(disp);
    was_playing = playing;
    const bool waking = player_layout == PlayerLayout::Listening && lv_obj_has_state(player_view, LV_STATE_PRESSED);
    const bool inactive = !vol_dragging && lv_display_get_inactive_time(disp) >= hide_controls_ms;
    const bool quiet = playing && (waking || inactive);
    const bool can_control = np.can_play || np.can_prev || np.can_next || np.can_volume;
    auto layout = quiet ? PlayerLayout::Listening : PlayerLayout::Normal;
    if (ready) {
        const bool revealed = reveal_requested || (player_layout == PlayerLayout::ReadyControls && !inactive);
        layout = can_control && revealed ? PlayerLayout::ReadyControls : PlayerLayout::Ready;
    }
    reveal_requested = false;
    if (layout != player_layout) layout_player(layout);

    lv_obj_set_hidden(btn_group, !online || !np.panel || !np.can_switch);
    track_label(lbl_status, status, !online ? "WI-FI OFFLINE" :
                np.panel ? (np.group[0] ? np.group : "CONTROL PANEL") :
                playing ? LV_SYMBOL_AUDIO "  NOW PLAYING" : "TOUCH BRIDGE");
    auto describe = [&](const char *main, const char *second, const char *detail) {
        track_label(lbl_title, title, main);
        track_label(lbl_artist, artist, second);
        track_label(lbl_album, album, detail);
    };
    if (np.title[0] || playing) {
        describe(np.title[0] ? np.title : "Playing", np.artist, np.album);
    } else if (held) {
        describe("Pairing", "Settings  /  Setup", "");
    } else if (ready) {
        const char *hint = np.can_switch ? "Switch group to follow playback" : "Choose a group in Music Assistant";
        describe("Ready to control", can_control && layout == PlayerLayout::Ready ? "Tap to show controls" : hint, "");
    } else if (online && !std::strcmp(pstat, "Ready")) {
        describe("Ready to play", player::display_name, "Select this player in Music Assistant");
    } else {
        describe("Touch Bridge", "Settings  /  Setup", pstat);
    }
    lv_obj_set_hidden(bar_progress, ready || !np.duration_ms);
    if (!ready && np.duration_ms) {
        const auto elapsed = std::min(np.progress_ms, np.duration_ms);
        const auto pixels = static_cast<uint64_t>(elapsed) * (quiet ? 800 : 344) / np.duration_ms;
        lv_bar_set_value(bar_progress, static_cast<int32_t>(pixels), LV_ANIM_OFF);
        if (!quiet) {
            char time[16];
            format_ms(time, sizeof(time), elapsed);
            set_label(lbl_elapsed, time);
            format_ms(time, sizeof(time), np.duration_ms);
            set_label(lbl_duration, time);
        }
    } else {
        set_label(lbl_elapsed, "");
        set_label(lbl_duration, "");
    }
    if (showing_pause != playing) {
        showing_pause = playing;
        set_label(lv_obj_get_child(btn_toggle, 0), playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    }
    lv_obj_set_disabled(btn_prev, !online || !np.can_prev);
    lv_obj_set_disabled(btn_toggle, !online || !(playing ? np.can_pause : np.can_play));
    lv_obj_set_disabled(btn_next, !online || !np.can_next);
    const bool volume_disabled = held || (np.panel && (!online || !np.can_volume));
    lv_obj_set_disabled(slider_vol, volume_disabled);
    if (volume_disabled) vol_dragging = false;
    if (!vol_dragging) {
        const int volume = np.panel ? np.group_volume : player::volume();
        lv_slider_set_value(slider_vol, volume, LV_ANIM_OFF);
        show_volume(volume, np.panel && np.group_muted);
    }

    // The copy finishes before LVGL touches the image or its cache.
    const auto art = player::copy_artwork(art_local_buf, player::art_bytes, last_art_ver);
    if (art.version == last_art_ver) return;
    last_art_ver = art.version;
    lv_image_cache_drop(&art_dsc);
    if (art.rgb565) {
        rgb_image(art_dsc, art.rgb565, art.width, art.height);
        lv_image_set_src(img_art, &art_dsc);
        lv_obj_invalidate(img_art);
    } else {
        lv_image_set_src(img_art, nullptr);
    }
    lv_obj_set_hidden(img_art, !art.rgb565);
    lv_obj_set_hidden(record, art.rgb565 != nullptr);
    colour_player(cover_colour(art.rgb565, art.width, art.height));
}

void refresh_bluetooth(const char *btstat) {
    char bts[64];
    std::snprintf(bts, sizeof(bts), "Bluetooth: %s",
                  std::strcmp(btstat, "Streaming") == 0 ? "Audio link active" : btstat);
    set_label(lbl_bt_state, bts);
    const bt::Device target = bt::target();
    lv_obj_set_hidden(btn_bt_forget, !target.address[0]);
    lv_obj_set_disabled(btn_scan, target.address[0] || std::strcmp(btstat, "Scanning") == 0);
    if (target.address[0]) {
        char tbuf[96];
        std::snprintf(tbuf, sizeof(tbuf), "%s (%s)",
                      target.name[0] ? target.name : "Paired device", target.address);
        set_label(lbl_bt_target, tbuf);
    } else {
        set_label(lbl_bt_target, "No device selected");
    }

    // Inquiry appends devices and can fill in names later. Preserve existing
    // hit targets and scroll position when a new device appears mid-gesture.
    static bt::Device devs[16];
    static lv_obj_t *names[16];
    const int n = bt::devices(devs, 16);
    int rows = static_cast<int>(lv_obj_get_child_count(bt_list));
    if (n < rows) {
        lv_obj_clean(bt_list);
        rows = 0;
    }
    for (int i = 0; i < n; ++i) {
        if (i >= rows) {
            lv_obj_t *row = lv_obj_create(bt_list);
            lv_obj_set_size(row, 730, 56);
            lv_obj_set_style_bg_color(row, lv_color_hex(0x252B36), 0);
            lv_obj_set_style_border_width(row, 0, 0);
            lv_obj_set_style_radius(row, 10, 0);
            lv_obj_set_scrollable(row, false);
            names[i] = lv_label_create(row);
            lv_obj_set_size(names[i], 550, 22);
            lv_label_set_long_mode(names[i], LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_color(names[i], col_text, 0);
            lv_obj_align(names[i], LV_ALIGN_LEFT_MID, 0, 0);

            lv_obj_t *conn = make_btn(row, "Connect", col_accent, on_bt_connect_clicked, devs[i].address, 110, 38);
            lv_obj_align(conn, LV_ALIGN_RIGHT_MID, 0, 0);
        }
        set_label(names[i], devs[i].name[0] ? devs[i].name : devs[i].address);
    }
}

void refresh_setup(const char *pstat) {
    set_label(lbl_pair_state, pstat);
    const char *pcode = player::pairing_code();
    if (pcode && std::strlen(pcode) == 6) {
        char formatted[8];
        std::snprintf(formatted, sizeof(formatted), "%.3s-%.3s", pcode, pcode + 3);
        set_label(lbl_pair_code, formatted);
    } else {
        set_label(lbl_pair_code, "");
    }
}

void refresh_firmware(bool visible) {
    const auto u = updates::snapshot();
    const bool available = u.online && !std::strcmp(u.state, "available");
    const bool installing = !std::strcmp(u.state, "installing");
    const bool busy = installing || !std::strcmp(u.state, "restarting");
    static bool notified = false;
    if (available != notified) {
        notified = available;
        lv_obj_set_hidden(update_dot, !available);
        lv_tabview_set_tab_text(tabs, 3, available ? LV_SYMBOL_DOWNLOAD "  Firmware" : "Firmware");
    }
    lv_obj_set_disabled(btn_save, busy || save_state != Save::Idle);
    if (!visible) {
        confirming_update = false;
        return;
    }

    const char *offer = available ? u.latest : "";
    if (std::strcmp(offered_version, offer)) {
        confirming_update = false;
        std::snprintf(offered_version, sizeof(offered_version), "%s", offer);
    }
    char text[160];
    std::snprintf(text, sizeof(text), "Installed version   %s", u.current);
    set_label(lbl_version, text);
    if (confirming_update) {
        std::snprintf(text, sizeof(text),
                      "Install version %s?\n\nPlayback will stop and the bridge will restart.\nKeep it powered on.", offer);
    } else if (available) {
        std::snprintf(text, sizeof(text), "Version %s is available.", offer);
    } else {
        std::snprintf(text, sizeof(text), "%s", !u.online && !busy ?
                      "Connect the bridge to Wi-Fi to check for updates." : u.message);
    }
    set_label(lbl_update, text);
    lv_obj_set_hidden(bar_update, !installing || u.progress < 0);
    if (installing && u.progress >= 0) lv_bar_set_value(bar_update, u.progress, LV_ANIM_OFF);
    lv_obj_set_hidden(btn_update, busy);
    lv_obj_set_checked(btn_update, confirming_update);
    lv_obj_set_disabled(btn_update, !u.online || !std::strcmp(u.state, "checking") || save_state != Save::Idle);
    set_label(lv_obj_get_child(btn_update, 0), confirming_update ? "Cancel" :
              available ? "Install update" : "Check for updates");
    lv_obj_set_hidden(btn_confirm, !confirming_update);
}

void refresh_ui(bool held) {
    if (save_state == Save::Failed) {
        set_label(lbl_setup_msg, "Could not save. Please try again.");
        save_state = Save::Idle;
    } else if (save_state == Save::Saved) {
        set_label(lbl_setup_msg, "Saved! Restarting...");
    }
    const bool online = cb.online && cb.online();
    const char *pstat = player::status();
    const char *btstat = bt::status();
    const bool settings_open = lv_obj_is_hidden(player_view);
    const auto tab = lv_tabview_get_tab_active(tabs);
    refresh_firmware(settings_open && tab == 3);
    if (!settings_open || held) refresh_playback(pstat, held, online);
    if (!settings_open) return;

    if (tab == 0) {
        lv_obj_set_checked(sw_bt, player::bt_output());
        lv_obj_set_checked(sw_spk, player::speaker_output());
        set_label(lbl_output, !player::bt_output() ? "Off" :
                  !std::strcmp(btstat, "Streaming") ? "Audio link active" : btstat);
    }
    if (tab == 1) refresh_bluetooth(btstat);
    if (tab == 2) refresh_setup(pstat);
}

void build_ui() {
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, col_bg, 0);
    lv_obj_set_scrollable(scr, false);
    build_player(scr);
    tabs = lv_tabview_create(scr);
    lv_obj_set_size(tabs, board::lcd_width, board::lcd_height);
    lv_tabview_set_tab_bar_size(tabs, 64);
    lv_obj_set_style_bg_color(tabs, col_bg, 0);
    auto *bar = lv_tabview_get_tab_bar(tabs);
    lv_obj_set_style_bg_color(bar, col_bg, 0);
    lv_obj_set_style_pad_left(bar, 154, 0);
    auto *t_sound = lv_tabview_add_tab(tabs, "Sound & display");
    auto *t_bt = lv_tabview_add_tab(tabs, "Bluetooth");
    auto *t_setup = lv_tabview_add_tab(tabs, "Setup");
    auto *t_firmware = lv_tabview_add_tab(tabs, "Firmware");
    for (int i = 0; i < 4; ++i) {
        auto *b = lv_obj_get_child(bar, i);
        lv_obj_set_style_text_color(b, col_muted, 0);
        lv_obj_set_style_text_color(b, col_accent, LV_STATE_CHECKED);
        lv_obj_set_style_border_color(b, col_accent, LV_STATE_CHECKED);
        lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, LV_STATE_CHECKED);
    }
    btn_back = make_btn(scr, LV_SYMBOL_LEFT "  Player", col_card,
        [](lv_event_t *) { show_settings(false); }, nullptr, 130, 46);
    lv_obj_set_pos(btn_back, 14, 10);
    lv_obj_set_hidden(btn_back, true);
    lv_obj_set_hidden(tabs, true);
    build_preferences(t_sound);
    build_bt_tab(t_bt);
    build_setup_tab(t_setup);
    build_firmware_tab(t_firmware);
    // On-screen keyboard overlay (hidden until a field is tapped)
    kb = lv_keyboard_create(scr);
    lv_obj_set_size(kb, 800, 220);
    lv_obj_set_style_bg_color(kb, col_bg, 0);
    lv_obj_set_style_bg_color(kb, col_card, LV_PART_ITEMS);
    const auto special_key = static_cast<lv_style_selector_t>(LV_PART_ITEMS) | LV_STATE_CHECKED;
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x354253), special_key);
    lv_obj_set_style_text_color(kb, col_text, special_key);
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x385769), static_cast<lv_style_selector_t>(LV_PART_ITEMS) | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(kb, col_text, LV_PART_ITEMS);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_hidden(kb, true);
    lv_obj_add_event_cb(tabs, [](lv_event_t *) {
        refresh_requested = true;
        close_keyboard();
    }, LV_EVENT_VALUE_CHANGED, nullptr);
}

void ui_task(void *arg) {
    auto *indev = static_cast<lv_indev_t *>(arg);
    auto *read_timer = indev ? lv_indev_get_read_timer(indev) : nullptr;
    // LVGL's FreeRTOS backend uses the task's default notification slot.
    // Keep touch edges independent of its render completion notifications.
    static StaticSemaphore_t touch_storage;
    const auto touch_ready = xSemaphoreCreateBinaryStatic(&touch_storage);
    if (read_timer) {
        touch_irq = esp_lcd_touch_register_interrupt_callback_with_data(
            tp, touch_interrupt, touch_ready) == ESP_OK;
        if (!touch_irq) ESP_LOGW(tag, "Touch interrupt unavailable, polling");
        lv_timer_set_period(read_timer, touch_irq ? idle_poll_ms : active_poll_ms);
        lv_timer_ready(read_timer);
    }
    int64_t next_refresh = 0;
    bool held = false;
    while (true) {
        const int64_t now = esp_timer_get_time();
        const bool hold = player::held();
        if (refresh_requested || hold != held || now >= next_refresh) {
            refresh_requested = false;
            held = hold;
            refresh_ui(held);
            next_refresh = now + 250000;
        }
        const uint32_t delay_ms = lv_timer_handler();
        if (refresh_requested) continue;
        const auto wait = pdMS_TO_TICKS(std::clamp<uint32_t>(delay_ms, 1, idle_poll_ms));
        // Coalesce interrupt edges. I2C and all LVGL calls stay on this task.
        if (xSemaphoreTake(touch_ready, wait) == pdTRUE && read_timer) lv_timer_ready(read_timer);
    }
}

}  // namespace

void service_save() {
    if (save_state != Save::Pending) return;
    const bool ok = cb.save_settings(save_request);
    save_request = {};
    save_state = ok ? Save::Saved : Save::Failed;
    if (ok) cb.request_restart();
}

bool begin(i2c_master_bus_handle_t i2c_bus, const Callbacks &callbacks) {
    cb = callbacks;

    esp_lcd_rgb_panel_config_t panel_cfg{};
    panel_cfg.clk_src = LCD_CLK_SRC_DEFAULT;
    panel_cfg.timings.pclk_hz = board::lcd_pclk_hz;
    panel_cfg.timings.flags.pclk_active_neg = true; // Drive RGB on the falling edge.
    panel_cfg.timings.h_res = board::lcd_width;
    panel_cfg.timings.v_res = board::lcd_height;
    panel_cfg.timings.hsync_pulse_width = 4;
    panel_cfg.timings.hsync_back_porch = 8;
    panel_cfg.timings.hsync_front_porch = 8;
    panel_cfg.timings.vsync_pulse_width = 4;
    panel_cfg.timings.vsync_back_porch = 8;
    panel_cfg.timings.vsync_front_porch = 8;
    panel_cfg.data_width = 16;
    panel_cfg.num_fbs = 1;
    // Read the PSRAM framebuffer directly by DMA. OTA flash writes can
    // delay the interrupts that would refill line buffers mid-frame.
    panel_cfg.flags.fb_in_psram = 1;
    panel_cfg.hsync_gpio_num = board::lcd_hsync;
    panel_cfg.vsync_gpio_num = board::lcd_vsync;
    panel_cfg.de_gpio_num = board::lcd_de;
    panel_cfg.pclk_gpio_num = board::lcd_pclk;
    panel_cfg.disp_gpio_num = GPIO_NUM_NC;
    panel_cfg.data_gpio_nums[0] = board::lcd_b3;
    panel_cfg.data_gpio_nums[1] = board::lcd_b4;
    panel_cfg.data_gpio_nums[2] = board::lcd_b5;
    panel_cfg.data_gpio_nums[3] = board::lcd_b6;
    panel_cfg.data_gpio_nums[4] = board::lcd_b7;
    panel_cfg.data_gpio_nums[5] = board::lcd_g2;
    panel_cfg.data_gpio_nums[6] = board::lcd_g3;
    panel_cfg.data_gpio_nums[7] = board::lcd_g4;
    panel_cfg.data_gpio_nums[8] = board::lcd_g5;
    panel_cfg.data_gpio_nums[9] = board::lcd_g6;
    panel_cfg.data_gpio_nums[10] = board::lcd_g7;
    panel_cfg.data_gpio_nums[11] = board::lcd_r3;
    panel_cfg.data_gpio_nums[12] = board::lcd_r4;
    panel_cfg.data_gpio_nums[13] = board::lcd_r5;
    panel_cfg.data_gpio_nums[14] = board::lcd_r6;
    panel_cfg.data_gpio_nums[15] = board::lcd_r7;

    if (esp_lcd_new_rgb_panel(&panel_cfg, &panel) != ESP_OK || esp_lcd_panel_init(panel) != ESP_OK) {
        ESP_LOGE(tag, "ST7262 RGB panel init failed");
        return false;
    }

    // GT911 touch on shared I2C bus
    if (i2c_bus) {
        esp_lcd_panel_io_handle_t tp_io = nullptr;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
        esp_lcd_panel_io_i2c_config_t tp_io_cfg = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
#pragma GCC diagnostic pop
        tp_io_cfg.scl_speed_hz = board::i2c_freq_hz;
        if (esp_lcd_new_panel_io_i2c(i2c_bus, &tp_io_cfg, &tp_io) == ESP_OK) {
            esp_lcd_touch_config_t tp_cfg{};
            tp_cfg.x_max = board::lcd_width;
            tp_cfg.y_max = board::lcd_height;
            tp_cfg.rst_gpio_num = board::touch_rst;
            tp_cfg.int_gpio_num = board::touch_int;
            if (esp_lcd_touch_new_i2c_gt911(tp_io, &tp_cfg, &tp) != ESP_OK) {
                ESP_LOGW(tag, "GT911 touch init failed; display running without touch");
                tp = nullptr;
            }
        }
    }

    init_backlight();
    lv_init();

    lv_tick_set_cb([]() -> uint32_t { return static_cast<uint32_t>(esp_timer_get_time() / 1000); });
    // RGB draw_bitmap copies a partial region into the panel framebuffer
    // synchronously. A single scratch buffer can be reused at flush_ready.
    const size_t buf_bytes = lv_draw_buf_width_to_stride(board::lcd_width, LV_COLOR_FORMAT_RGB565) * lv_buf_lines;
    void *draw_buf = heap_caps_malloc(buf_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    art_local_buf = static_cast<uint8_t *>(heap_caps_malloc(player::art_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!draw_buf || !art_local_buf) {
        heap_caps_free(draw_buf);
        heap_caps_free(art_local_buf);
        ESP_LOGE(tag, "Out of memory for LVGL buffers");
        return false;
    }

    disp = lv_display_create(board::lcd_width, board::lcd_height);
    if (!disp) {
        heap_caps_free(draw_buf);
        heap_caps_free(art_local_buf);
        ESP_LOGE(tag, "LVGL display init failed");
        return false;
    }
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(disp, lvgl_flush);
    lv_display_set_buffers(disp, draw_buf, nullptr, buf_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);

    lv_indev_t *indev = tp ? lv_indev_create() : nullptr;
    if (indev) {
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_scroll_limit(indev, 5);
        lv_indev_set_read_cb(indev, lvgl_touch_read);
    } else {
        ESP_LOGW(tag, "LVGL running without touch input");
    }

    build_ui();
    if (xTaskCreatePinnedToCore(ui_task, "lvgl_ui", 8192, indev, 3, nullptr, 1) != pdPASS) {
        ESP_LOGE(tag, "LVGL task creation failed");
        return false;
    }
    ESP_LOGI(tag, "LVGL 9 touch UI started (800x480)");
    return true;
}

}  // namespace ui
