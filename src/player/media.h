#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t playing_time;
    uint32_t duration;
    int fps; // measured decoded frames/sec (0 until the first second elapses)
} media_info_t;

typedef void (*notify_cb_t)(media_info_t *info);

typedef enum {
    PLAYER_START = 0,
    PLAYER_STOP,
    PLAYER_PAUSE,
    PLAYER_SEEK,
    PLAYER_QUIT,
    PLAYER_PANEL_SWITCH,
} player_opt_t;

typedef struct {
    player_opt_t opt;
    uint32_t params;
} player_cmd_t;

typedef struct {
    void *context;
    notify_cb_t notify;
    pthread_t pid;
    bool is_media_thread_exit;
} media_t;

media_t *media_instantiate(char *filename, notify_cb_t notify);
void media_exit(media_t *media);
void media_control(media_t *media, player_cmd_t *cmd);
int media_retimed_hz(media_t *media); // 0 = stock display timing, 60/90 = retimed for this file

// When the file holds only part of a movie - a stream restarted at an offset -
// this is where its first byte sits on the movie's timeline. Positions and
// seek targets crossing this API are then absolute, so the UI and the caller
// never have to know the file is a window onto the middle of something.
void media_set_time_base(media_t *media, uint32_t ms);

// For files whose container misreports length (e.g. a network stream still
// growing on disk): report this duration to the UI instead of the demuxer's.
void media_override_duration(media_t *media, uint32_t ms);

// Playback reached the demuxer's idea of the end of the file. For a stream
// still downloading that end is premature - see mplayer_reopen_at().
bool media_completed(media_t *media);

// How much content the demuxer believes the file holds, measured when it
// opened it. An in-place resume cannot reach past this - only reopening the
// file lets the demuxer discover that a growing file has more in it.
uint32_t media_known_duration_ms(media_t *media);

// Bytes of file per millisecond of content, as the demuxer measured it when
// it opened the file. 0 if unknown. For a file still downloading this is what
// turns a byte count into "how much of this is actually playable yet".
long media_bytes_per_ms(media_t *media);

// Where the picture sits on the output, after fitting it to the file's aspect
// ratio. The area outside it shows whatever is beneath the video plane, so
// the caller has to cover it if it wants black bars.
void media_display_rect(media_t *media, int *x, int *y, int *w, int *h);

// True when the caller is running on the media thread itself. That thread
// drives LVGL timers via its notify callback, so page code reached from a
// timer may be on it - and anything that tears the player down from there
// would join the thread it is running on, which deadlocks for good.
bool media_on_media_thread(media_t *media);

// Hold playback where it is. Used when the download has fallen behind: the
// picture stays on the last frame instead of the demuxer running into the
// half-written packet at the end of the file.
void media_pause_playback(media_t *media);

// Clear that premature end and carry on from `ms` without rebuilding the
// pipeline - no black frame, unlike mplayer_reopen_at(). Returns false if
// the platform refused, in which case the caller should fall back to a full
// reopen.
bool media_resume_at(media_t *media, uint32_t ms);

// Last real playback position in ms (survives the -2 the EOF path writes).
uint32_t media_position(media_t *media);

#ifdef __cplusplus
}
#endif
