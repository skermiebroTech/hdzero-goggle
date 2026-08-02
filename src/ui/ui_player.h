#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

#include <lvgl/lvgl.h>

#include "core/dvr.h"
#include "player/media.h"

#define LV_COLOR_MAKE_32(a, r, g, b) \
    _LV_COLOR_MAKE_TYPE_HELPER {     \
        {                            \
            b, g, r, a               \
        }                            \
    }

#define MAX_STARS 10

// Matches the "DVR Playback" slider in the Audio menu - the in-player volume
// control drives the same setting, so the two must agree on the range.
#define PLAYER_VOLUME_MAX DVR_AUDIO_VOLUME_MAX

typedef struct {
    lv_obj_t *_btn;
    lv_obj_t *_slider;
    lv_obj_t *_label; // text format as "mm:ss(playing)/mm:ss(total)"
    lv_obj_t *_stars[MAX_STARS];
    bool is_playing;
    int32_t value;
    int32_t range;

    bool enable;
    bool controls_visible;
    lv_obj_t *bg;
    lv_obj_t *bar;
} player_control_t;

uint8_t mplayer_on_key(uint8_t key);
void mplayer_set_time(uint32_t now, uint32_t duration);
void mplayer_file(char *fname);

// Tear the player down (also invoked internally when the exit key is handled).
void mplayer_exit(void);

// Overlay a short message on the player (rebuffering, and the like). NULL
// clears it. The picture underneath is left alone.
void mplayer_set_status(const char *text);

// Rebuild the media pipeline against the same (still growing) file and resume
// at `ms`. See the definition for why a downloading stream needs this.
void mplayer_reopen_at(uint32_t ms);

#ifdef __cplusplus
}
#endif
