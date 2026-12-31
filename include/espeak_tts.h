/* Classic eSpeak speech engine -- stable C ABI v1 (`espeak_tts_*`).
 *
 * Wraps classic eSpeak 1.48.15 (Debian 1.48.15+dfsg-4 source, GPL-3.0-or-later)
 * with a clean-room C++17 wrapper that owns the SSIP-wire parameter mapping,
 * SSML/prosody/markup rewriting, voice catalogue normalization and voice
 * resolution, callback/ringbuffer streaming translation, and cancellation.
 *
 * Strings passed in are UTF-8 and owned by the caller. Audio callbacks receive
 * borrowed mono signed 16-bit PCM at the reported sample rate (22050 Hz for
 * classic eSpeak); the buffer is valid only for the duration of the callback.
 * Return 0 to continue or non-zero to cancel synthesis. A stream can also be
 * cancelled from another thread with espeak_tts_stream_cancel(). All entry
 * points are panic-safe; failures return negative ESPEAK_TTS_ERR_* codes and a
 * thread-local message is available from espeak_tts_last_error().
 */
#ifndef ESPEAK_TTS_H
#define ESPEAK_TTS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define ESPEAK_TTS_API __attribute__((visibility("default")))
#else
#define ESPEAK_TTS_API
#endif

#define ESPEAK_TTS_ABI_VERSION 1u
#define ESPEAK_TTS_ABI_MAJOR 1u
#define ESPEAK_TTS_ABI_MINOR 0u

/* Native classic eSpeak output rate (validated at engine_new). */
#define ESPEAK_TTS_NATIVE_SAMPLE_RATE 22050u

/* Per-utterance ringbuffer size used between eSpeak's synth callback and the
 * PCM consumer (power of two; 8 KiB ~= 93 ms of S16LE mono at 22050 Hz). */
#define ESPEAK_TTS_RINGBUFFER_BYTES 8192u

/* espeak_tts_params.utterance_kind values. */
#define ESPEAK_TTS_KIND_TEXT 0u
#define ESPEAK_TTS_KIND_CHAR 1u
#define ESPEAK_TTS_KIND_KEY 2u
#define ESPEAK_TTS_KIND_SOUND_ICON 3u

/* Native espeakPUNCTUATION values (also accepted by config.punctuation). */
#define ESPEAK_TTS_PUNCT_NONE 0
#define ESPEAK_TTS_PUNCT_ALL 1
#define ESPEAK_TTS_PUNCT_SOME 2

/* Native rate/pitch/volume axis defaults (SSIP wire 0 lands on these). */
#define ESPEAK_TTS_RATE_MIN 80
#define ESPEAK_TTS_RATE_NORMAL 175
#define ESPEAK_TTS_RATE_MAX 450
#define ESPEAK_TTS_PITCH_MIN 0
#define ESPEAK_TTS_PITCH_NORMAL 50
#define ESPEAK_TTS_PITCH_MAX 100
#define ESPEAK_TTS_VOLUME_MIN 0
#define ESPEAK_TTS_VOLUME_NORMAL 100
#define ESPEAK_TTS_VOLUME_MAX 200
#define ESPEAK_TTS_RANGE_MIN 0
#define ESPEAK_TTS_RANGE_NORMAL 50
#define ESPEAK_TTS_RANGE_MAX 100
#define ESPEAK_TTS_DEFAULT_CAPITAL_PITCH_RISE 800

enum {
    ESPEAK_TTS_OK = 0,
    ESPEAK_TTS_ERR_INVALID = -1,
    ESPEAK_TTS_ERR_IO = -2,
    ESPEAK_TTS_ERR_SYNTH = -3,
    ESPEAK_TTS_ERR_CANCELLED = -4,
    ESPEAK_TTS_ERR_BUSY = -5,
    ESPEAK_TTS_ERR_PANIC = -6
};

typedef struct espeak_tts_engine espeak_tts_engine;
typedef struct espeak_tts_stream espeak_tts_stream;

/* PCM callback: mono int16 samples at sample_rate Hz. Return 0 to continue,
 * non-zero to cancel synthesis. */
typedef int (*espeak_tts_pcm_callback)(
    const int16_t *samples,
    size_t sample_count,
    uint32_t sample_rate,
    void *userdata);

/* Optional index-mark callback for SSML <mark name="..."/>. sample_offset is
 * the mono S16LE sample position (0-based) within the utterance, matching the
 * current voicego plugin's espeakEVENT_MARK offset rounding. Called before the
 * PCM that follows the mark. */
typedef void (*espeak_tts_mark_callback)(
    const char *name,
    uint64_t sample_offset,
    void *userdata);

/* Engine-level configuration. Initialize with espeak_tts_config_init(); NULL
 * passed to espeak_tts_engine_new() means all defaults. */
typedef struct espeak_tts_config {
    uint32_t struct_size;          /* sizeof(espeak_tts_config) */
    const char *voice_data_path;   /* PARENT directory containing espeak-data
                                    * (classic espeak_Initialize appends
                                    * "espeak-data"); NULL/"" = library default */
    const char *sound_icons_dir;   /* optional SOUND_ICON directory (<name>.wav/.ogg) */
    const char *default_voice;     /* catalog voice loaded when voice+language are
                                    * empty; whitespace normalized like the catalog */
    const char *default_language;  /* fallback wire language for voice_type */
    int32_t buflen_ms;             /* espeak_Initialize buflength; 0 = default */
    int32_t word_gap;              /* espeakWORDGAP in 10 ms units; 0 = default */
    int32_t punctuation;           /* native espeakPUNCTUATION default (0/1/2) */
    int32_t capitals;              /* native espeakCAPITALS default (>=0) */
    int32_t capital_pitch_rise;    /* SET CAP_LET_RECOGN none pitch Hz; default 800;
                                    * values 1 or 2 are coerced to 0 */
    int32_t pitch_range_baseline;  /* native espeakRANGE for wire 0; 0..100, default 50 */
    int32_t rate_min;              /* wire rate axis wpm bounds; default 80 */
    int32_t rate_normal;           /* default 175 */
    int32_t rate_max;              /* default 450 */
    uint32_t reserved;             /* must be zero */
} espeak_tts_config;

/* Per-stream / per-utterance parameters. Initialize with
 * espeak_tts_params_init(); NULL params mean defaults. */
typedef struct espeak_tts_params {
    uint32_t struct_size;          /* sizeof(espeak_tts_params) */
    const char *voice;             /* catalog voice name or BCP-47 selector */
    const char *language;          /* wire language */
    const char *voice_type;        /* symbolic SSIP VOICE_TYPE token
                                    * (male1..female3, child_male/child_female);
                                    * NULL/"" = none */
    int32_t gender;                /* explicit espeak_SetVoiceByProperties selector
                                    * when voice_type is empty: 0 unset, 1 male, 2 female */
    int32_t variant;               /* 0..2 */
    int32_t age;                   /* 0 unset, 10 child */
    int32_t wire_rate;             /* SSIP wire scalar -100..100 (0 = default) */
    int32_t wire_pitch;            /* -100..100 */
    int32_t wire_pitch_range;      /* -100..100 */
    int32_t wire_volume;           /* -100..100 */
    const char *punctuation_token; /* SSIP SET PUNCTUATION: ""/none/all/some
                                    * ("" = config default); NULL = use the
                                    * numeric `punctuation` field */
    const char *capitals_token;    /* SSIP SET CAP_LET_RECOGN: ""/none/spell/icon
                                    * ("" = config default); NULL = use the
                                    * numeric `capitals` field */
    uint32_t punctuation;          /* native effective punctuation (0/1/2) when
                                    * punctuation_token is NULL */
    uint32_t capitals;             /* native effective espeakCAPITALS when
                                    * capitals_token is NULL */
    int32_t word_gap;              /* 10 ms units; -1 = use config value */
    uint32_t ssml;                 /* non-zero = eSpeak SSML input */
    uint32_t spelling;             /* non-zero = G6 spelling transformation (TEXT, non-SSML) */
    uint32_t utterance_kind;       /* ESPEAK_TTS_KIND_* (default TEXT) */
    espeak_tts_mark_callback mark_callback; /* optional SSML <mark> callback */
    void *mark_userdata;           /* passed to mark_callback */
    uint32_t reserved[2];          /* must be zero */
} espeak_tts_params;

ESPEAK_TTS_API uint32_t espeak_tts_abi_version(void);
ESPEAK_TTS_API const char *espeak_tts_version(void);
/* Thread-local message from the last failed call (empty after success). */
ESPEAK_TTS_API const char *espeak_tts_last_error(void);

ESPEAK_TTS_API void espeak_tts_config_init(espeak_tts_config *config);
ESPEAK_TTS_API void espeak_tts_params_init(espeak_tts_params *params);

/* Open the process-global classic eSpeak engine handle. classic libespeak is
 * process-global and one-instance-at-a-time: a second live engine returns
 * ESPEAK_TTS_ERR_BUSY. */
ESPEAK_TTS_API int espeak_tts_engine_new(const espeak_tts_config *config,
                                         espeak_tts_engine **out_engine);
ESPEAK_TTS_API void espeak_tts_engine_free(espeak_tts_engine *engine);

ESPEAK_TTS_API const char *espeak_tts_engine_library_version(const espeak_tts_engine *engine);
ESPEAK_TTS_API uint32_t espeak_tts_engine_sample_rate(const espeak_tts_engine *engine);

/* Immutable voice/language catalogue accessors. Returned pointers are valid
 * until the engine is freed. */
ESPEAK_TTS_API uint32_t espeak_tts_engine_voice_count(const espeak_tts_engine *engine);
ESPEAK_TTS_API const char *espeak_tts_engine_voice_name(const espeak_tts_engine *engine,
                                                         uint32_t index);
ESPEAK_TTS_API const char *espeak_tts_engine_voice_language(const espeak_tts_engine *engine,
                                                             uint32_t index);
ESPEAK_TTS_API const char *espeak_tts_engine_voice_variant(const espeak_tts_engine *engine,
                                                            uint32_t index);
ESPEAK_TTS_API const char *espeak_tts_engine_voice_gender(const espeak_tts_engine *engine,
                                                           uint32_t index);
ESPEAK_TTS_API uint32_t espeak_tts_engine_voice_sample_rate(const espeak_tts_engine *engine,
                                                             uint32_t index);
ESPEAK_TTS_API uint32_t espeak_tts_engine_language_count(const espeak_tts_engine *engine);
ESPEAK_TTS_API const char *espeak_tts_engine_language_code(const espeak_tts_engine *engine,
                                                            uint32_t index);
/* JSON array of voice objects: {"name","language","variant","gender","sample_rate"}. */
ESPEAK_TTS_API const char *espeak_tts_engine_voices_json(const espeak_tts_engine *engine);

/* Convenience accessors over the active engine (match the static catalog shape
 * of other external engines). Borrowed pointers; valid while the engine lives. */
ESPEAK_TTS_API uint32_t espeak_tts_voice_count(void);
ESPEAK_TTS_API const char *espeak_tts_voice_name(uint32_t index);
ESPEAK_TTS_API const char *espeak_tts_voices_json(void);

ESPEAK_TTS_API int espeak_tts_stream_new(const espeak_tts_engine *engine,
                                         const espeak_tts_params *params,
                                         espeak_tts_stream **out_stream);
ESPEAK_TTS_API void espeak_tts_stream_free(espeak_tts_stream *stream);
ESPEAK_TTS_API int espeak_tts_stream_synthesize(espeak_tts_stream *stream,
                                                const char *text_utf8,
                                                espeak_tts_pcm_callback callback,
                                                void *userdata);
ESPEAK_TTS_API void espeak_tts_stream_cancel(espeak_tts_stream *stream);

/* One-shot convenience wrapper: stream_new + synthesize + stream_free. */
ESPEAK_TTS_API int espeak_tts_synthesize(const espeak_tts_engine *engine,
                                         const char *text_utf8,
                                         const espeak_tts_params *params,
                                         espeak_tts_pcm_callback callback,
                                         void *userdata);

/* Release caller-owned strings returned by future minor-ABI helpers. */
ESPEAK_TTS_API void espeak_tts_string_free(char *s);

#ifdef __cplusplus
}
#endif

#endif /* ESPEAK_TTS_H */
