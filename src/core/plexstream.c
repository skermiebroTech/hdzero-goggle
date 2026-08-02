#include "plexstream.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <log/log.h>

#include "core/jellyfinapi.h"
#include "core/settings.h"
#include "util/hwlog.h"

typedef struct {
    plex_stream_state_t io;
    pthread_t thread;
    pthread_t reporter;
    bool reporter_active;
    bool active;
    int backend;
    int offset_s;
    time_t started_at;
    char item_id[64];
    char path[768];
    char session[48];    // server-issued PlaySessionId is a 32-char GUID
    long long runtime_ms; // exact runtime from the server, 0 if unknown
    int audio_rate;       // format the decoder should expect, 0 if unknown
    int audio_channels;
} plexstream_t;

static plexstream_t g_stream;

static void *plexstream_thread(void *arg) {
    (void)arg;
    if (g_stream.backend == MEDIA_BACKEND_JELLYFIN) {
        jf_stream_download(g_stream.path, PLEXSTREAM_FILE, &g_stream.io);
    } else {
        plex_stream_download(g_stream.path, PLEXSTREAM_FILE, &g_stream.io);
    }
    // Fsync'd to SD: if playback later runs out of file, this line says
    // when and why the feed stopped (result 0 + no cancel = server closed)
    hwlog("plex: stream ended bytes=%ld result=%d%s",
          g_stream.io.bytes, g_stream.io.result, g_stream.io.cancel ? " (cancelled)" : "");
    return NULL;
}

// Keeps Jellyfin's transcoder alive: the server pauses any transcode that
// runs ~3 min ahead of the last reported playback position, and this client
// downloads far ahead of real time. Wall-clock elapsed tracks the viewer
// closely enough to keep the throttler satisfied.
static void *plexstream_reporter_thread(void *arg) {
    (void)arg;
    jf_playback_report(g_stream.item_id, g_stream.session, JF_PLAY_START,
                       (long long)g_stream.offset_s * 10000000LL);
    int ticks = 0;
    while (!g_stream.io.cancel && !g_stream.io.done) {
        sleep(1);
        if (++ticks < 10) {
            continue;
        }
        ticks = 0;
        long long pos_s = g_stream.offset_s + (long long)(time(NULL) - g_stream.started_at);
        jf_playback_report(g_stream.item_id, g_stream.session, JF_PLAY_PROGRESS,
                           pos_s * 10000000LL);
    }
    long long pos_s = g_stream.offset_s + (long long)(time(NULL) - g_stream.started_at);
    jf_playback_report(g_stream.item_id, g_stream.session, JF_PLAY_STOPPED,
                       pos_s * 10000000LL);
    return NULL;
}

bool plexstream_begin(const plex_movie_t *movie, int offset_s, int max_kbps) {
    if (g_stream.active) {
        plexstream_stop();
    }

    // Start every movie on an empty file. Keeping a preallocated one around
    // and overwriting it from the front left the previous movie's data past
    // the download frontier, and seeking into that region played it.
    mkdir("/mnt/extsd/plexcache", 0755);
    unlink(PLEXSTREAM_FILE);

    g_stream.backend = g_setting.plex.backend;
    g_stream.offset_s = offset_s;
    g_stream.started_at = time(NULL);
    snprintf(g_stream.item_id, sizeof(g_stream.item_id), "%s", movie->rating_key);
    snprintf(g_stream.session, sizeof(g_stream.session), "hdzg%08x", (unsigned)time(NULL));
    g_stream.runtime_ms = 0;
    g_stream.audio_rate = 0;
    g_stream.audio_channels = 0;

    if (g_stream.backend == MEDIA_BACKEND_JELLYFIN) {
        // Prefer the server's own session id and runtime; the locally
        // generated id above stands in if the call fails, which only costs
        // the throttle-avoidance reports and leaves playback working.
        jf_audio_info_t audio = {0};
        if (jf_playback_info(g_stream.item_id, max_kbps, g_stream.session,
                             sizeof(g_stream.session), &g_stream.runtime_ms, &audio) != PLEX_OK) {
            LOGE("plexstream: PlaybackInfo failed, using a local session id");
        }

        // Re-encoding a track that is already in the shape we ask for only
        // costs a generation of quality and server time. Copy it when the
        // source is stereo (or mono) AAC; anything else - and every surround
        // or E-AC3 track - still needs the downmix and transcode.
        bool const copy_audio = strcmp(audio.codec, "aac") == 0 &&
                                audio.channels > 0 && audio.channels <= 2;

        // The transcoder keeps the source sample rate, and we cap output at
        // stereo. Telling the decoder this beats the demuxer's guess, which
        // for a partially downloaded file is no information at all.
        g_stream.audio_rate = audio.sample_rate;
        g_stream.audio_channels = audio.channels > 2 ? 2 : audio.channels;
        if (copy_audio) {
            LOGI("plexstream: source audio is %dch aac, sending it as-is", audio.channels);
        }

        jf_stream_path(g_stream.path, sizeof(g_stream.path), movie, offset_s, max_kbps,
                       g_stream.session, copy_audio);
    } else {
        // Universal transcode to a single continuous MPEG-TS HTTP stream.
        // directStream=1 lets compatible H.264 video pass through as a cheap
        // remux; anything else (HEVC, high bitrates) is transcoded to H.264.
        snprintf(g_stream.path, sizeof(g_stream.path),
                 "/video/:/transcode/universal/start.ts"
                 "?path=%%2Flibrary%%2Fmetadata%%2F%s"
                 "&mediaIndex=0&partIndex=0"
                 "&protocol=http&container=mpegts"
                 "&videoCodec=h264&audioCodec=aac&audioBoost=100"
                 "&maxVideoBitrate=%d&videoQuality=100&videoResolution=%s"
                 "&directPlay=0&directStream=1&subtitles=none&fastSeek=1"
                 "&offset=%d&session=%s",
                 movie->rating_key, max_kbps,
                 max_kbps >= 8000 ? "1920x1080" : (max_kbps >= 4000 ? "1280x720" : "854x480"),
                 offset_s, g_stream.session);
    }

    memset(&g_stream.io, 0, sizeof(g_stream.io));
    if (pthread_create(&g_stream.thread, NULL, plexstream_thread, NULL) != 0) {
        LOGE("plexstream: thread create failed");
        return false;
    }
    g_stream.reporter_active =
        g_stream.backend == MEDIA_BACKEND_JELLYFIN &&
        pthread_create(&g_stream.reporter, NULL, plexstream_reporter_thread, NULL) == 0;
    g_stream.active = true;
    LOGI("plexstream: session %s started for %s at %ds (backend %d)",
         g_stream.session, movie->rating_key, offset_s, g_stream.backend);
    return true;
}

long plexstream_bytes(void) {
    return g_stream.io.bytes;
}

void plexstream_audio_format(int *sample_rate, int *channels) {
    if (sample_rate) {
        *sample_rate = g_stream.audio_rate;
    }
    if (channels) {
        *channels = g_stream.audio_channels;
    }
}

uint32_t plexstream_offset_ms(void) {
    return (uint32_t)g_stream.offset_s * 1000u;
}

long long plexstream_runtime_ms(void) {
    return g_stream.runtime_ms;
}

bool plexstream_failed(void) {
    return g_stream.io.done && g_stream.io.result != PLEX_OK;
}

bool plexstream_auth_failed(void) {
    return g_stream.io.done && g_stream.io.result == PLEX_ERR_AUTH;
}

bool plexstream_complete(void) {
    return g_stream.io.done && g_stream.io.result == PLEX_OK;
}

void plexstream_stop(void) {
    if (!g_stream.active) {
        return;
    }

    g_stream.io.cancel = true;
    pthread_join(g_stream.thread, NULL);
    if (g_stream.reporter_active) {
        pthread_join(g_stream.reporter, NULL);
        g_stream.reporter_active = false;
    }
    g_stream.active = false;

    if (g_stream.backend != MEDIA_BACKEND_JELLYFIN) {
        // Best effort: release the server's transcoder promptly (Jellyfin
        // reaps its transcode when the connection drops)
        char path[128];
        snprintf(path, sizeof(path), "/video/:/transcode/universal/stop?session=%s", g_stream.session);
        plex_server_request(path);
    }

    unlink(PLEXSTREAM_FILE);
    LOGI("plexstream: session %s stopped", g_stream.session);
}
