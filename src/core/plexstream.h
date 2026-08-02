#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>

#include "core/plexapi.h"

/**
 * A movie playback session: asks the Plex server for a universal transcode
 * to H.264/AAC MPEG-TS (remux-only when the source is already compatible),
 * and downloads the stream onto the SD card while the goggle's existing
 * TS player reads the growing file.
 */

#define PLEXSTREAM_FILE "/mnt/extsd/plexcache/stream.ts"

/**
 * Start a session for a movie at the given offset. Spawns the download
 * thread and returns immediately; progress is read via plexstream_bytes().
 */
bool plexstream_begin(const plex_movie_t *movie, int offset_s, int max_kbps);

long plexstream_bytes(void);

// Audio format the stream will carry, from the server's own description of
// the item. Either value is 0 when unknown (Plex backend, or the lookup
// failed), in which case the player keeps its built-in defaults.
void plexstream_audio_format(int *sample_rate, int *channels);

// Where this stream's first byte sits on the movie's timeline. Nonzero after
// a seek beyond the buffer restarts the download further in.
uint32_t plexstream_offset_ms(void);

// Exact runtime the server reported for the streaming item, or 0 if it did
// not (Plex backend, or the PlaybackInfo call failed) - fall back to the
// library listing's whole-minute duration then.
long long plexstream_runtime_ms(void);
bool plexstream_failed(void);
bool plexstream_auth_failed(void);
bool plexstream_complete(void); // stream ended cleanly (short movie fully downloaded)

/**
 * Stop the session: cancel the download, tell the server to drop the
 * transcode, and delete the local stream file.
 */
void plexstream_stop(void);

#ifdef __cplusplus
}
#endif
