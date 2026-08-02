#include "ui_player.h"

#include <pthread.h>
#include <stdio.h>

#include <log/log.h>
#include <lvgl/lvgl.h>

#include <minIni.h>

#include "../conf/ui.h"
#include "common.hh"
#include "core/dvr.h"
#include "core/settings.h"
#include "defines.h"
#include "driver/hardware.h"
#include "player/media.h"
#include "record/record_definitions.h"
#include "ui/ui_porting.h"
#include "ui/ui_style.h"
#include "util/hwlog.h"

#if defined(HDZGOGGLE)
static bool lvgl_at_720p = false;
#endif

///////////////////////////////////////////////////////////////////////////////
// locals
//  UI
static player_control_t controller;
static lv_style_t style_bg;
static lv_style_t style_bar;
// media control
media_t *media;
static char mplayer_filename[256];
player_cmd_t cmd;

LV_IMG_DECLARE(img_Play_0);
LV_IMG_DECLARE(img_Stop_0);
LV_IMG_DECLARE(img_star);

static bool stars_positioned_on_timeline = false;
static size_t stars_count = 0;
static size_t stars_timestamps_s[MAX_STARS] = {
    0,
};
static lv_obj_t *play_error_label = NULL;

// Letterbox bars. The player background is deliberately transparent so the
// video plane shows through the UI layer - which means the area outside a
// non-16:9 picture shows the raster beneath it, a washed-out grey rather than
// black. These cover it.
#define LETTERBOX_BARS 4
static lv_obj_t *letterbox[LETTERBOX_BARS] = {NULL};

static void letterbox_place(int idx, int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) {
        if (letterbox[idx]) {
            lv_obj_add_flag(letterbox[idx], LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (!letterbox[idx]) {
        letterbox[idx] = lv_obj_create(lv_scr_act());
        lv_obj_set_style_bg_color(letterbox[idx], lv_color_black(), 0);
        lv_obj_set_style_bg_opa(letterbox[idx], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(letterbox[idx], 0, 0);
        lv_obj_set_style_radius(letterbox[idx], 0, 0);
        lv_obj_set_style_pad_all(letterbox[idx], 0, 0);
        lv_obj_clear_flag(letterbox[idx], LV_OBJ_FLAG_SCROLLABLE);
    }
    lv_obj_set_pos(letterbox[idx], x, y);
    lv_obj_set_size(letterbox[idx], w, h);
    lv_obj_clear_flag(letterbox[idx], LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_background(letterbox[idx]); // never over the control bar
}

// Cover everything outside the picture. Called after the pipeline is built,
// when the fitted rectangle is known.
static void letterbox_update(void) {
    int x = 0, y = 0, w = 0, h = 0;
    media_display_rect(media, &x, &y, &w, &h);
    if (w <= 0 || h <= 0) {
        for (int i = 0; i < LETTERBOX_BARS; i++) {
            letterbox_place(i, 0, 0, 0, 0);
        }
        return;
    }
    int const sw = UI_MPLAYER_SCR_WIDTH;
    int const sh = UI_MPLAYER_SCR_HEIGHT;
    letterbox_place(0, 0, 0, sw, y);                    // above
    letterbox_place(1, 0, y + h, sw, sh - (y + h));     // below
    letterbox_place(2, 0, y, x, h);                     // left
    letterbox_place(3, x + w, y, sw - (x + w), h);      // right
}

// Rebuffering overlay. Deliberately not the "Bad file" error label: this is a
// transient wait, and the picture behind it stays put.
static lv_obj_t *status_label = NULL;

// Display bring-up bench readout (see Display_UI_BenchNext). The label is
// only readable when the recipe under test actually displays - which is
// exactly the signal the bench is after.
static lv_obj_t *bench_label = NULL;

static void bench_show(int idx, const char *desc) {
    char text[96];

    if (idx < 0 || !bench_label)
        return;

    snprintf(text, sizeof(text),
             "Chroma probe %s\nhold Func = restore", desc);
    lv_label_set_text(bench_label, text);
    lv_obj_clear_flag(bench_label, LV_OBJ_FLAG_HIDDEN);
}

// What the dial does while a video plays. There is only one rotary control,
// so the Func button switches it between scrubbing and volume; the readout
// below says which is live.
typedef enum {
    DIAL_MODE_SEEK = 0,
    DIAL_MODE_VOLUME,
} dial_mode_t;

static dial_mode_t dial_mode = DIAL_MODE_SEEK;
static int volume_on_entry = -1; // to persist only settings that actually changed
static int boost_on_entry = -1;
static lv_obj_t *dial_mode_label = NULL;
static lv_timer_t *dial_mode_hide_timer = NULL;

#define DIAL_MODE_HIDE_MS 5000

static void dial_mode_hide_cb(lv_timer_t *timer) {
    (void)timer;
    if (dial_mode_label) {
        lv_obj_add_flag(dial_mode_label, LV_OBJ_FLAG_HIDDEN);
    }
    dial_mode_hide_timer = NULL; // one-shot: LVGL deletes it after this call
}

static void dial_mode_show(void) {
    if (!dial_mode_label)
        return;

    char buf[48];
    if (dial_mode != DIAL_MODE_VOLUME) {
        snprintf(buf, sizeof(buf), "Seek");
    } else if (g_setting.record.dvr_audio_boost > 0) {
        // Past the normal ceiling the dial buys digital gain instead
        snprintf(buf, sizeof(buf), "Volume %d/%d  +%ddB", PLAYER_VOLUME_MAX, PLAYER_VOLUME_MAX,
                 g_setting.record.dvr_audio_boost * 3);
    } else {
        snprintf(buf, sizeof(buf), "Volume %d/%d", g_setting.record.dvr_audio_volume,
                 PLAYER_VOLUME_MAX);
    }
    lv_label_set_text(dial_mode_label, buf);
    lv_obj_clear_flag(dial_mode_label, LV_OBJ_FLAG_HIDDEN);

    if (dial_mode_hide_timer) {
        lv_timer_reset(dial_mode_hide_timer);
    } else {
        dial_mode_hide_timer = lv_timer_create(dial_mode_hide_cb, DIAL_MODE_HIDE_MS, NULL);
        lv_timer_set_repeat_count(dial_mode_hide_timer, 1);
    }
}

// One continuous scale: 0..PLAYER_VOLUME_MAX is the normal range, and turning
// past the top adds boost steps rather than stopping dead.
static void player_volume_step(int delta) {
    int vol = g_setting.record.dvr_audio_volume;
    int boost = g_setting.record.dvr_audio_boost;

    if (delta > 0) {
        if (vol < PLAYER_VOLUME_MAX) {
            vol++;
        } else if (boost < DVR_AUDIO_BOOST_MAX) {
            boost++;
        }
    } else {
        if (boost > 0) {
            boost--;
        } else if (vol > 0) {
            vol--;
        }
    }

    bool const boost_changed = boost != g_setting.record.dvr_audio_boost;
    g_setting.record.dvr_audio_volume = vol;
    g_setting.record.dvr_audio_boost = boost;
    if (boost_changed) {
        dvr_set_dvr_audio_boost(boost); // re-applies the volume itself
    } else {
        dvr_set_dvr_audio_volume(vol);
    }
    dial_mode_show();
}

// Auto-hide for the control bar: gone after a few quiet seconds, back on
// any dial activity.
#define BAR_HIDE_MS 4000
static lv_timer_t *bar_hide_timer = NULL;

static void bar_hide_cb(lv_timer_t *timer) {
    (void)timer;
    if (controller.enable) {
        controller.controls_visible = false;
        lv_obj_add_flag(controller.bar, LV_OBJ_FLAG_HIDDEN);
    }
}

static void bar_show(void) {
    controller.controls_visible = true;
    lv_obj_clear_flag(controller.bar, LV_OBJ_FLAG_HIDDEN);
    if (bar_hide_timer)
        lv_timer_reset(bar_hide_timer);
}

///////////////////////////////////////////////////////////////////////////////
static void time2str(uint32_t t1, uint32_t t2, char *s) {
    int m1, s1, m2, s2;
    m1 = (int)(t1 / 60000.0);
    s1 = (int)((t1 % 60000) / 1000.0);
    m2 = (int)(t2 / 60000.0);
    s2 = (int)((t2 % 60000) / 1000.0);

    sprintf(s, "%02d:%02d/%02d:%02d", m1, s1, m2, s2); // not considering for video over a hour
}

void mplayer_set_time(uint32_t now, uint32_t duration) {
    controller.value = (int32_t)now;
    controller.range = (int32_t)duration;
}

static void update_time_label(bool mediaOK) {
    char s[200];
    int percent;

    if (mediaOK) {
        uint32_t now = controller.value;
        uint32_t duration = controller.range;

        time2str(now, duration, s);
        lv_label_set_text(controller._label, s);
        percent = duration ? (now * 100 / duration) : 0;
        lv_slider_set_value(controller._slider, percent, LV_ANIM_OFF);

        if (!stars_positioned_on_timeline) {
            for (size_t i = 0; i < stars_count; i++) {
                int star_percent = duration ? (stars_timestamps_s[i] * 1000 * 100 / duration) : 0;

                lv_obj_set_pos(controller._stars[i],
                               UI_MPLAYER_BTN_GAP + UI_MPLAYER_BTN_WIDTH + UI_MPLAYER_BTN_GAP + UI_MPLAYER_SLD_WIDTH * star_percent / 100 - (img_star.header.w / 2), 20);
            }
            if (duration) {
                stars_positioned_on_timeline = true;
            }
        }

    } else {
        lv_label_set_text(controller._label, "Bad file");
        lv_slider_set_value(controller._slider, 0, LV_ANIM_OFF);
    }
}

static void update_mplayer() {
    if (!controller.enable) {
        lv_obj_add_flag(controller.bg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(controller.bar, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_flag(controller.bg, LV_OBJ_FLAG_HIDDEN);
        if (!controller.controls_visible) {
            lv_obj_add_flag(controller.bar, LV_OBJ_FLAG_HIDDEN);
            return;
        }

        lv_obj_clear_flag(controller.bar, LV_OBJ_FLAG_HIDDEN);
        lv_img_set_src(controller._btn, controller.is_playing ? &img_Stop_0 : &img_Play_0);
        update_time_label(media != NULL);
    }
}

static void mplayer_create_btn(lv_obj_t *parent, int16_t x, int16_t y) {
    controller._btn = lv_img_create(parent);
    lv_obj_set_size(controller._btn, UI_MPLAYER_BTN_WIDTH, UI_MPLAYER_BTN_HEIGHT);
    lv_obj_set_pos(controller._btn, x, y);
}

static void mplayer_create_slider(lv_obj_t *parent, int16_t x, int16_t y) {
    char buf[25];
    controller._slider = lv_slider_create(parent);
    lv_obj_remove_style_all(controller._slider);
    lv_obj_add_style(controller._slider, &style_silder_main, LV_PART_MAIN);
    lv_obj_add_style(controller._slider, &style_silder_indicator, LV_PART_INDICATOR);
    lv_obj_add_style(controller._slider, &style_silder_pressed_color, LV_PART_INDICATOR | LV_STATE_PRESSED);
    lv_obj_add_style(controller._slider, &style_silder_knob, LV_PART_KNOB);
    lv_obj_add_style(controller._slider, &style_silder_pressed_color, LV_PART_KNOB | LV_STATE_PRESSED);

    lv_obj_set_pos(controller._slider, x, y + 20);
    lv_obj_set_size(controller._slider, UI_MPLAYER_SLD_WIDTH, UI_MPLAYER_SLD_HEIGHT);
    lv_slider_set_range(controller._slider, 0, 100); // in percentage
    lv_slider_set_value(controller._slider, 0, LV_ANIM_OFF);

    controller._label = lv_label_create(parent);
    snprintf(buf, sizeof(buf), "00:00/00:00");
    lv_label_set_text(controller._label, buf);
    lv_obj_set_style_text_font(controller._label, UI_PLAYER_TEXT_FONT, 0);
    lv_obj_set_style_text_align(controller._label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(controller._label, 12, 0);
    lv_label_set_long_mode(controller._label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_color(controller._label, lv_color_hex(0xC0C0C0), 0);
    lv_obj_set_pos(controller._label, x + UI_MPLAYER_SLD_WIDTH + UI_MPLAYER_BTN_GAP, y);
    lv_obj_set_size(controller._label, 160, UI_MPLAYER_BTN_HEIGHT);

    for (size_t i = 0; i < stars_count; i++) {
        controller._stars[i] = lv_img_create(parent);
        lv_img_set_src(controller._stars[i], &img_star);
        lv_obj_set_pos(controller._stars[i], x, y + 20);
    }
}

static void init_mplayer() {
    int16_t x, y;
    // Background
    controller.bg = lv_obj_create(lv_scr_act());
    lv_obj_clear_flag(controller.bg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(controller.bg, UI_MPLAYER_SCR_WIDTH, UI_MPLAYER_SCR_HEIGHT);
    lv_obj_set_pos(controller.bg, 0, 0);

    // Controller
    controller.bar = lv_obj_create(lv_scr_act());
    lv_obj_clear_flag(controller.bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(controller.bar, UI_MPLAYER_CB_WIDTH, UI_MPLAYER_CB_HEIGHT);
    lv_obj_set_pos(controller.bar, (UI_MPLAYER_SCR_WIDTH - UI_MPLAYER_CB_WIDTH) >> 1, UI_MPLAYER_SCR_HEIGHT - 160);

    // Buttons
    x = UI_MPLAYER_BTN_GAP;
    y = 0;
    mplayer_create_btn(controller.bar, x, y);

    // Slider
    x += (UI_MPLAYER_BTN_WIDTH + UI_MPLAYER_BTN_GAP);
    mplayer_create_slider(controller.bar, x, y);
    mplayer_set_time(1000 * 60, 1000 * 240);

    // Styles bg
    lv_style_reset(&style_bg);
    lv_style_init(&style_bg);
    lv_style_set_bg_color(&style_bg, LV_COLOR_MAKE_32(0x0, 0x0, 0x0, 0x0));
    lv_style_set_border_width(&style_bg, 0);
    lv_style_set_radius(&style_bg, 0);
    lv_obj_add_style(controller.bg, &style_bg, 0);

    // Controller bar
    lv_style_reset(&style_bar);
    lv_style_init(&style_bar);
    lv_style_set_bg_color(&style_bar, lv_color_make(0x26, 0x26, 0x26));
    lv_style_set_opa(&style_bar, 90);
    lv_style_set_radius(&style_bar, 0);
    lv_style_set_border_width(&style_bar, 0);
    lv_obj_add_style(controller.bar, &style_bar, 0);

    controller.enable = true;
    controller.controls_visible = true;
    controller.is_playing = true;
    controller.value = controller.range = 0;

    dial_mode = DIAL_MODE_SEEK;
    volume_on_entry = g_setting.record.dvr_audio_volume;
    boost_on_entry = g_setting.record.dvr_audio_boost;
    // Push the saved boost into the audio path: the volume the decoder starts
    // with is applied by adec2ao_start(), which knows nothing about it
    dvr_set_dvr_audio_boost(g_setting.record.dvr_audio_boost);
    dial_mode_label = lv_label_create(lv_scr_act());
    lv_label_set_text(dial_mode_label, "Seek");
    lv_obj_set_style_text_font(dial_mode_label, &lv_font_montserrat_26, 0);
    lv_obj_set_style_text_color(dial_mode_label, lv_color_make(255, 255, 0), 0);
    lv_obj_set_style_bg_color(dial_mode_label, lv_color_make(1, 1, 1), 0);
    lv_obj_set_style_bg_opa(dial_mode_label, LV_OPA_70, 0);
    lv_obj_set_style_pad_all(dial_mode_label, 4, 0);
    lv_obj_set_pos(dial_mode_label, 20, 20);
    lv_obj_add_flag(dial_mode_label, LV_OBJ_FLAG_HIDDEN); // shown on first Func press

    bench_label = lv_label_create(controller.bg);
    lv_label_set_text(bench_label, "");
    lv_obj_set_style_text_font(bench_label, &lv_font_montserrat_26, 0);
    lv_obj_set_style_text_color(bench_label, lv_color_make(255, 255, 255), 0);
    lv_obj_set_style_bg_color(bench_label, lv_color_make(0, 0, 0), 0);
    lv_obj_set_style_bg_opa(bench_label, LV_OPA_70, 0);
    lv_obj_set_style_pad_all(bench_label, 8, 0);
    lv_obj_set_pos(bench_label, 20, 20);
    lv_obj_add_flag(bench_label, LV_OBJ_FLAG_HIDDEN);
}

static void free_mplayer() {
    controller.enable = false;
    bench_label = NULL; // child of controller.bg, freed with it
    lv_obj_del(controller._btn);
    lv_obj_del(controller._label);
    lv_obj_del(controller._slider);
    for (size_t i = 0; i < stars_count; i++) {
        lv_obj_del(controller._stars[i]);
    }
    lv_obj_del(controller.bar);
    lv_obj_del(controller.bg);
    for (int i = 0; i < LETTERBOX_BARS; i++) {
        if (letterbox[i]) {
            lv_obj_del(letterbox[i]);
            letterbox[i] = NULL;
        }
    }
    if (status_label) {
        lv_obj_del(status_label);
        status_label = NULL;
    }
    if (dial_mode_hide_timer) {
        lv_timer_del(dial_mode_hide_timer); // must not outlive the label it hides
        dial_mode_hide_timer = NULL;
    }
    if (dial_mode_label) {
        lv_obj_del(dial_mode_label);
        dial_mode_label = NULL;
    }

    // Keep a volume set from inside the player, so it survives the session and
    // matches what the Audio menu's DVR Playback slider will show. Written
    // once here rather than on every dial click.
    if (volume_on_entry >= 0 && volume_on_entry != g_setting.record.dvr_audio_volume) {
        ini_putl("record", "dvr_audio_volume_v3", g_setting.record.dvr_audio_volume, SETTING_INI);
    }
    if (boost_on_entry >= 0 && boost_on_entry != g_setting.record.dvr_audio_boost) {
        ini_putl("record", "dvr_audio_boost", g_setting.record.dvr_audio_boost, SETTING_INI);
    }
    volume_on_entry = -1;
    boost_on_entry = -1;
}

///////////////////////////////////////////////////////////////////////////////
// key:
//   1 = dial up
//   2 = dial down
//   3 = click
//   4 = long press
// return
//   0 = still in mplayer page
//   1 = exit from mplayer page
void media_start();
void media_stop();
void media_pause();
void media_seek(uint32_t seekto);
void mplayer_exit();

uint8_t mplayer_on_key(uint8_t key) {
    if (!controller.enable)
        return 0;

    LOGI("mplayer_on_key: %d", key);
    bar_show();

    switch (key) {
    case DIAL_KEY_PRESS:
        mplayer_exit();
        return 1;

    case DIAL_KEY_CLICK:
        if (controller.is_playing)
            media_pause();
        else
            media_start();

        controller.is_playing = !controller.is_playing;
        break;

    case DIAL_KEY_UP:
        if (dial_mode == DIAL_MODE_VOLUME) {
            player_volume_step(1);
            break;
        }
        controller.value += 5000;
        if (controller.value > controller.range)
            controller.value = controller.range;

        media_seek(controller.value);
        break;

    case DIAL_KEY_DOWN:
        if (dial_mode == DIAL_MODE_VOLUME) {
            player_volume_step(-1);
            break;
        }
        controller.value -= 5000;
        if (controller.value < 0)
            controller.value = 0;

        media_seek(controller.value);
        break;

    case RIGHT_KEY_CLICK:
        dial_mode = (dial_mode == DIAL_MODE_SEEK) ? DIAL_MODE_VOLUME : DIAL_MODE_SEEK;
        dial_mode_show();
        break;

    case RIGHT_KEY_PRESS: {
        const char *desc = NULL;
        bench_show(Display_UI_BenchRestore(&desc), desc);
        break;
    }
    }

    update_mplayer();

    return 0;
}

///////////////////////////////////////////////////////////////////////////////
//
static void notify_cb(media_info_t *info) {
    // LOGI("%d/%d",info->playing_time,info->duration);

    if (!media)
        return;
    if (info->playing_time == 0xFFFFFFFF)
        return;
    if (info->playing_time == 0xFFFFFFFE)
        return;

    mplayer_set_time(info->playing_time, info->duration);

    pthread_mutex_lock(&lvgl_mutex);
    update_time_label(true);
    lv_timer_handler();
    pthread_mutex_unlock(&lvgl_mutex);
}

void load_stars(char *fname) {
    stars_positioned_on_timeline = false;
    char stars_filename[256] = "";
    snprintf(stars_filename, sizeof(stars_filename), "%s" REC_starSUFFIX, fname);

    stars_count = 0;
    FILE *stars_file = fopen(stars_filename, "r");

    if (stars_file) {
        unsigned mins = 0;
        unsigned secs = 0;
        while (fscanf(stars_file, REC_starFORMAT, &mins, &secs) == 2) {
            stars_timestamps_s[stars_count] = mins * 60 + secs;
            stars_count++;

            if (stars_count == MAX_STARS) {
                break;
            }
        }
        fclose(stars_file);
    }
}


void media_init(char *fname) {
    media = media_instantiate(fname, notify_cb);
    if (!media) {
        perror("media_instantiate failed.");
        // an honest message beats a silent black screen
        play_error_label = lv_label_create(lv_scr_act());
        lv_label_set_text(play_error_label,
                          "Cannot play this file on the goggles.\n"
                          "The recording itself is fine - copy it to a PC to watch it.\n"
                          "Record in TS format for on-goggle playback.\n\n"
                          "Long-press the Enter button to exit");
        lv_obj_set_style_text_font(play_error_label, &lv_font_montserrat_26, 0);
        lv_obj_set_style_text_align(play_error_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(play_error_label, lv_color_make(255, 64, 64), 0);
        lv_obj_center(play_error_label);
        return;
    }
}

void media_start() {
    if (!media)
        return;
    cmd.opt = PLAYER_START;
    cmd.params = 0;

    media_control(media, &cmd);
}

void media_stop() {
    if (!media)
        return;
    cmd.opt = PLAYER_STOP;
    cmd.params = 0;
    media_control(media, &cmd);
}

void media_pause() {
    if (!media)
        return;
    cmd.opt = PLAYER_PAUSE;
    cmd.params = 0;
    media_control(media, &cmd);
}

void media_seek(uint32_t seekto) {
    if (!media)
        return;

    // pause
    media_pause();

    // seek
    cmd.opt = PLAYER_SEEK;
    cmd.params = seekto;
    media_control(media, &cmd);

    // start
    if (controller.is_playing) {
        media_start();
    }

    // LOGI("media_seek %d",seekto);
}

///////////////////////////////////////////////////////////////////////////////
// interface func
void mplayer_file(char *fname) {
    LOGI("mplayer %s", fname);
    snprintf(mplayer_filename, sizeof(mplayer_filename), "%s", fname);
    // Stage breadcrumbs to the SD card: a hard freeze in here takes the
    // whole device, and hwlog's fsync'd lines are the only evidence left
    hwlog("mplayer: open %s", fname);
    load_stars(fname);
    hwlog("mplayer: stars loaded");
    init_mplayer();
    media_init(fname);
    hwlog("mplayer: media_init done");
    int const retimed = media_retimed_hz(media);
    if (retimed == 90) {
#if defined(HDZGOGGLE)
        // The G1 DE wraps a 1920-stride framebuffer at this mode's
        // 1280-wide scanout - the control bar rendered comb-torn and
        // doubled. Re-render the UI at 1280x720 exactly like the race
        // OSD does in this display mode (app_state does the same when
        // entering live 720p90). goggles2 crops the 1920 layout cleanly
        // and stays as field-verified.
        lvgl_switch_to_720p();
        lvgl_at_720p = true;
#endif
        // the 720p90 display mode scans out the top-left 1280x720 of the
        // layout; move the control bar up into the visible window
        lv_obj_set_pos(controller.bar, (1280 - UI_MPLAYER_CB_WIDTH) >> 1, 720 - 160);
    }
    letterbox_update();
    media_start();
    hwlog("mplayer: media started");
    update_mplayer();
    bar_hide_timer = lv_timer_create(bar_hide_cb, BAR_HIDE_MS, NULL);
}

void mplayer_set_status(const char *text) {
    if (!text) {
        if (status_label) {
            lv_obj_add_flag(status_label, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (!status_label) {
        status_label = lv_label_create(lv_scr_act());
        lv_obj_set_style_text_font(status_label, &lv_font_montserrat_26, 0);
        lv_obj_set_style_text_color(status_label, lv_color_make(255, 255, 255), 0);
        lv_obj_set_style_bg_color(status_label, lv_color_make(1, 1, 1), 0);
        lv_obj_set_style_bg_opa(status_label, LV_OPA_70, 0);
        lv_obj_set_style_pad_all(status_label, 8, 0);
        lv_obj_center(status_label);
    }
    lv_label_set_text(status_label, text);
    lv_obj_clear_flag(status_label, LV_OBJ_FLAG_HIDDEN);
}

// Re-open the file the player is already showing and resume at `ms`.
//
// The platform demuxer derives a file's duration from its size at open
// (measured: 8 MB of a still-downloading stream was reported as 35.5 s) and
// ends playback there. Re-opening against the now-larger file yields a much
// longer duration, so a stream that outruns playback needs only a handful of
// these over a whole movie.
//
// The UI (control bar, stars, display mode) is deliberately left standing:
// only the media pipeline is rebuilt.
void mplayer_reopen_at(uint32_t ms) {
    if (!media) {
        return;
    }

    hwlog("mplayer: reopen at %ums", ms);
    // media_exit() joins the media thread, so this must never run on it. The
    // media thread services LVGL timers from its notify callback, which is a
    // path into page code that can ask for a reopen - see
    // media_on_media_thread().
    if (media_on_media_thread(media)) {
        LOGE("mplayer: reopen asked for on the media thread, ignoring");
        return;
    }
    pthread_mutex_unlock(&lvgl_mutex);
    media_exit(media);
    media = NULL;
    pthread_mutex_lock(&lvgl_mutex);

    media_init(mplayer_filename);
    if (!media) {
        LOGE("mplayer: reopen failed");
        return;
    }
    letterbox_update();
    media_start();
    if (ms > 0) {
        media_seek(ms);
    }
    hwlog("mplayer: reopened");
}

void mplayer_exit(void) {
    if (bar_hide_timer) {
        lv_timer_del(bar_hide_timer);
        bar_hide_timer = NULL;
    }
    // never leave a bench display mode running outside the player
    const char *desc = NULL;
    Display_UI_BenchRestore(&desc);

    if (play_error_label) {
        lv_obj_del(play_error_label);
        play_error_label = NULL;
    }
    pthread_mutex_unlock(&lvgl_mutex);
    if (media) {
        media_exit(media);
        media = NULL;
    }
    pthread_mutex_lock(&lvgl_mutex);
#if defined(HDZGOGGLE)
    if (lvgl_at_720p) {
        lvgl_switch_to_1080p();
        lvgl_at_720p = false;
    }
#endif
    free_mplayer();
}
