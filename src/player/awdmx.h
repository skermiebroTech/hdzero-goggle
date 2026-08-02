#pragma once

#ifdef __cplusplus
extern "C" {
#endif /* End of #ifdef __cplusplus */

#include <mpi_sys.h>
#include <stdbool.h>

#define MAX_FILE_PATH_LEN (128)

// The format assumed when the container does not state one. A TS that is
// still downloading parses with no audio format at all, so for a stream this
// is what actually configures the decoder - awdmx_set_audio_defaults() lets
// the caller supply the real numbers instead of relying on these.
#define AUDIO_defChannels   2
#define AUDIO_defSampleRate 48000
#define AUDIO_defSampleBits 16
#define AUDIO_defCodecType  PT_AACLC

typedef void (*CB_onDmxEof)(void *context);

typedef struct
{
    char srcFile[MAX_FILE_PATH_LEN];
    int srcFd;
    int seekTime;
    bool bEof;
    uint32_t msDuration; // unit: ms
    long long openSize;  // file size when the demuxer measured msDuration

    DEMUX_CHN dmxChn;
    CLOCK_CHN clkChn;

    int videoNum;
    uint16_t width;
    uint16_t height;
    int fpsX1000; // video frame rate * 1000, 0 if unknown
    PAYLOAD_TYPE_E codecType;

    int audioNum;
    uint16_t channels;
    uint16_t bitsPerSample;
    uint16_t sampleRate;
    PAYLOAD_TYPE_E aCodecType;

    CB_onDmxEof cbOnEof;
    void *cbOnEofContext;
} AwdmxContext_t;

/** Override the assumed audio format for subsequent opens. 0 restores the defaults. */
void awdmx_set_audio_defaults(int sample_rate, int channels);

AwdmxContext_t *awdmx_open(char *sFile, CB_onDmxEof cbOnEof, void *context);
void awdmx_close(AwdmxContext_t *dmxCtx);
ERRORTYPE awdmx_start(AwdmxContext_t *dmxCtx);
ERRORTYPE awdmx_pause(AwdmxContext_t *dmxCtx);
ERRORTYPE awdmx_stop(AwdmxContext_t *dmxCtx);
ERRORTYPE awdmx_seekTo(AwdmxContext_t *dmxCtx, int seekTime);
bool awdmx_isEOF(AwdmxContext_t *dmxCtx);

#ifdef __cplusplus
}
#endif /* End of #ifdef __cplusplus */
