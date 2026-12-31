/* C ABI smoke test for libespeak_tts (static or shared).
 * Usage: abi_smoke DATA_PARENT [SOUND_ICONS_DIR]
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "espeak_tts.h"

typedef struct {
    uint64_t chunks;
    uint64_t samples;
    uint64_t hash;
    int32_t peak;
    uint32_t rate;
    int bad_chunk;
    int bad_rate;
    int stop_after;
    int first_chunk_seen;
    int mark_count;
    char marks[8][64];
    uint64_t mark_offsets[8];
    int bad_mark;
    uint64_t last_mark_offset;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int wait_cancel;
    int cancel_called;
} State;

static void state_init(State *s) {
    memset(s, 0, sizeof(*s));
    s->hash = 1469598103934665603ull;
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
}

static void state_destroy(State *s) {
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mu);
}

static int on_pcm(const int16_t *samples, size_t n, uint32_t sr, void *ud) {
    State *s = (State *)ud;
    if (!samples || n == 0 || n > 8192) {
        s->bad_chunk = 1;
        return 0;
    }
    if (s->rate == 0) {
        s->rate = sr;
    } else if (s->rate != sr) {
        s->bad_rate = 1;
    }
    s->chunks++;
    s->samples += n;
    for (size_t i = 0; i < n; i++) {
        int32_t v = samples[i];
        int32_t a = v < 0 ? -v : v;
        if (a > s->peak) s->peak = a;
        s->hash ^= (uint64_t)(uint16_t)samples[i];
        s->hash *= 1099511628211ull;
    }
    if (!s->first_chunk_seen) {
        s->first_chunk_seen = 1;
        pthread_mutex_lock(&s->mu);
        pthread_cond_broadcast(&s->cv);
        while (s->wait_cancel && !s->cancel_called) {
            pthread_cond_wait(&s->cv, &s->mu);
        }
        pthread_mutex_unlock(&s->mu);
    }
    if (s->stop_after > 0 && (int)s->chunks >= s->stop_after) return 1;
    return 0;
}

static void on_mark(const char *name, uint64_t offset, void *ud) {
    State *s = (State *)ud;
    if (s->mark_count < 8) {
        strncpy(s->marks[s->mark_count], name, 63);
        s->marks[s->mark_count][63] = '\0';
        s->mark_offsets[s->mark_count] = offset;
        if (s->mark_count > 0 && offset < s->last_mark_offset) s->bad_mark = 1;
        s->last_mark_offset = offset;
        s->mark_count++;
    }
}

static int check(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "abi_smoke: FAILED: %s (last_error=%s)\n", what,
                espeak_tts_last_error());
        return 1;
    }
    return 0;
}

typedef struct {
    espeak_tts_stream *stream;
    State *state;
} CancelArgs;

static void *cancel_thread(void *ud) {
    CancelArgs *a = (CancelArgs *)ud;
    pthread_mutex_lock(&a->state->mu);
    while (!a->state->first_chunk_seen) {
        pthread_cond_wait(&a->state->cv, &a->state->mu);
    }
    pthread_mutex_unlock(&a->state->mu);
    espeak_tts_stream_cancel(a->stream);
    pthread_mutex_lock(&a->state->mu);
    a->state->cancel_called = 1;
    pthread_cond_broadcast(&a->state->cv);
    pthread_mutex_unlock(&a->state->mu);
    return NULL;
}

int main(int argc, char **argv) {
    const char *data_parent = argc > 1 ? argv[1] : getenv("ESPEAK_TTS_DATA_PARENT");
    const char *icons_dir = argc > 2 ? argv[2] : getenv("ESPEAK_TTS_SOUND_ICONS_DIR");
    if (!data_parent || !*data_parent) {
        fprintf(stderr, "usage: abi_smoke DATA_PARENT [SOUND_ICONS_DIR]\n");
        return 2;
    }
    int failures = 0;
    failures += check(espeak_tts_abi_version() == ESPEAK_TTS_ABI_VERSION, "abi_version");
    failures += check(espeak_tts_version() && espeak_tts_version()[0], "version");
    failures += check(ESPEAK_TTS_ABI_MAJOR == 1u && ESPEAK_TTS_ABI_MINOR == 0u, "abi macros");

    espeak_tts_config cfg;
    espeak_tts_config_init(&cfg);
    failures += check(cfg.struct_size == sizeof(cfg) && cfg.voice_data_path == NULL &&
                          cfg.sound_icons_dir == NULL && cfg.default_voice == NULL &&
                          cfg.default_language == NULL && cfg.buflen_ms == 0 &&
                          cfg.word_gap == 0 && cfg.punctuation == ESPEAK_TTS_PUNCT_NONE &&
                          cfg.capitals == 0 &&
                          cfg.capital_pitch_rise == ESPEAK_TTS_DEFAULT_CAPITAL_PITCH_RISE &&
                          cfg.pitch_range_baseline == 50 && cfg.rate_min == 80 &&
                          cfg.rate_normal == 175 && cfg.rate_max == 450 && cfg.reserved == 0,
                      "config_init");
    espeak_tts_params params;
    espeak_tts_params_init(&params);
    failures += check(params.struct_size == sizeof(params) && params.voice == NULL &&
                          params.language == NULL && params.voice_type == NULL &&
                          params.gender == 0 && params.variant == 0 && params.age == 0 &&
                          params.wire_rate == 0 && params.wire_pitch == 0 &&
                          params.wire_pitch_range == 0 && params.wire_volume == 0 &&
                          params.punctuation_token != NULL &&
                          strcmp(params.punctuation_token, "") == 0 &&
                          params.capitals_token != NULL &&
                          strcmp(params.capitals_token, "") == 0 && params.word_gap == -1 &&
                          params.ssml == 0 && params.spelling == 0 &&
                          params.utterance_kind == ESPEAK_TTS_KIND_TEXT &&
                          params.mark_callback == NULL && params.mark_userdata == NULL,
                      "params_init");

    /* Invalid config/param structs fail closed. */
    espeak_tts_engine *eng = NULL;
    espeak_tts_config bad = cfg;
    bad.struct_size = 4;
    failures += check(espeak_tts_engine_new(&bad, &eng) == ESPEAK_TTS_ERR_INVALID && eng == NULL,
                      "config struct_size rejected");
    bad = cfg;
    bad.reserved = 1;
    failures += check(espeak_tts_engine_new(&bad, &eng) == ESPEAK_TTS_ERR_INVALID,
                      "config reserved rejected");
    bad = cfg;
    bad.buflen_ms = -1;
    failures += check(espeak_tts_engine_new(&bad, &eng) == ESPEAK_TTS_ERR_INVALID,
                      "config negative buflen rejected");
    bad = cfg;
    bad.punctuation = 9;
    failures += check(espeak_tts_engine_new(&bad, &eng) == ESPEAK_TTS_ERR_INVALID,
                      "config punctuation rejected");
    bad = cfg;
    bad.rate_min = 500;
    bad.rate_normal = 400;
    failures += check(espeak_tts_engine_new(&bad, &eng) == ESPEAK_TTS_ERR_INVALID,
                      "config rate order rejected");
    bad = cfg;
    bad.pitch_range_baseline = 101;
    failures += check(espeak_tts_engine_new(&bad, &eng) == ESPEAK_TTS_ERR_INVALID,
                      "config pitch baseline rejected");

    cfg.voice_data_path = data_parent;
    if (icons_dir && *icons_dir) cfg.sound_icons_dir = icons_dir;
    cfg.default_voice = "default";
    cfg.default_language = "en";
    int rc = espeak_tts_engine_new(&cfg, &eng);
    failures += check(rc == ESPEAK_TTS_OK && eng != NULL, "engine_new");
    if (rc != ESPEAK_TTS_OK) return 1;

    failures += check(espeak_tts_engine_sample_rate(eng) == ESPEAK_TTS_NATIVE_SAMPLE_RATE,
                      "sample_rate");
    failures += check(espeak_tts_engine_library_version(eng) &&
                          strstr(espeak_tts_engine_library_version(eng), "1.48") != NULL,
                      "library_version");
    uint32_t vc = espeak_tts_engine_voice_count(eng);
    uint32_t lc = espeak_tts_engine_language_count(eng);
    failures += check(vc > 50 && lc > 20, "catalog counts");
    int have_default = 0, have_russian = 0, have_variant = 0;
    for (uint32_t i = 0; i < vc; i++) {
        const char *name = espeak_tts_engine_voice_name(eng, i);
        const char *lang = espeak_tts_engine_voice_language(eng, i);
        const char *variant = espeak_tts_engine_voice_variant(eng, i);
        const char *gender = espeak_tts_engine_voice_gender(eng, i);
        failures += check(name != NULL && lang != NULL && variant != NULL && gender != NULL,
                          "voice accessors non-null");
        failures += check(espeak_tts_engine_voice_sample_rate(eng, i) == 22050,
                          "voice sample_rate");
        if (strcmp(name, "default") == 0 && strcmp(lang, "en") == 0) have_default = 1;
        if (strcmp(name, "russian") == 0 && strcmp(lang, "ru") == 0) have_russian = 1;
        if (strcmp(name, "female3") == 0 && strcmp(lang, "ru") == 0 &&
            strcmp(variant, "female3") == 0) {
            have_variant = 1;
        }
        for (const char *p = name; *p; p++) {
            failures += check(!(*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'),
                              "voice name clean");
        }
    }
    failures += check(have_default && have_russian && have_variant, "catalog voices");
    failures += check(espeak_tts_engine_voice_name(eng, vc) == NULL, "voice_name oob");
    failures += check(espeak_tts_engine_language_code(eng, lc) == NULL, "language_code oob");
    const char *vjson = espeak_tts_engine_voices_json(eng);
    failures += check(vjson && strstr(vjson, "\"name\":\"default\"") &&
                          strstr(vjson, "\"language\":\"ru\"") &&
                          strstr(vjson, "\"variant\":\"female3\""),
                      "voices_json");
    failures += check(espeak_tts_voice_count() == vc &&
                          espeak_tts_voice_name(0) != NULL &&
                          strstr(espeak_tts_voices_json(), "\"name\":\"default\""),
                      "top-level catalog accessors");

    /* Second live engine is BUSY (process-global classic libespeak). */
    espeak_tts_engine *eng2 = NULL;
    failures += check(espeak_tts_engine_new(&cfg, &eng2) == ESPEAK_TTS_ERR_BUSY && eng2 == NULL,
                      "second engine busy");

    /* One-shot synthesis. */
    State st;
    state_init(&st);
    espeak_tts_params p;
    espeak_tts_params_init(&p);
    p.voice = "default";
    rc = espeak_tts_synthesize(eng, "Hello world", &p, on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK, "synthesize en");
    failures += check(st.samples > 1000 && st.chunks > 0, "pcm samples");
    failures += check(st.rate == 22050 && !st.bad_chunk && !st.bad_rate, "pcm format");
    failures += check(st.peak > 500 && st.peak <= 32767, "pcm peak");
    uint64_t en_hash = st.hash;
    state_destroy(&st);

    /* NULL callback is allowed (synthesis discarded). */
    rc = espeak_tts_synthesize(eng, "discard me", &p, NULL, NULL);
    failures += check(rc == ESPEAK_TTS_OK, "synthesize null callback");

    /* Voice/params/ssml/markup/marks. */
    state_init(&st);
    p.voice = "russian";
    p.language = "ru";
    rc = espeak_tts_synthesize(eng, "Привет, мир!", &p, on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK && st.samples > 1000 && st.hash != en_hash,
                      "synthesize ru");
    state_destroy(&st);

    state_init(&st);
    espeak_tts_params_init(&p);
    p.language = "en-US";
    p.voice_type = "female2";
    rc = espeak_tts_synthesize(eng, "voice type test", &p, on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK && st.samples > 1000, "voice_type");
    state_destroy(&st);

    state_init(&st);
    espeak_tts_params_init(&p);
    p.language = "en-US";
    p.voice_type = "bogus";
    rc = espeak_tts_synthesize(eng, "fallback voice", &p, on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK && st.samples > 1000, "voice_type fallback");
    state_destroy(&st);

    state_init(&st);
    espeak_tts_params_init(&p);
    p.voice = "default";
    p.ssml = 1;
    p.mark_callback = on_mark;
    p.mark_userdata = &st;
    rc = espeak_tts_synthesize(eng, "hello <mark name=\"m1\"/> world <mark name=\"m2\"/> end",
                               &p, on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK, "ssml synth");
    failures += check(st.mark_count == 2 && strcmp(st.marks[0], "m1") == 0 &&
                          strcmp(st.marks[1], "m2") == 0,
                      "index marks");
    failures += check(!st.bad_mark && st.mark_offsets[1] >= st.mark_offsets[0],
                      "mark offsets monotonic");
    failures += check(st.mark_offsets[1] < st.samples, "mark offset in range");
    state_destroy(&st);

    /* Parameter axes change PCM; extremes are valid. */
    uint64_t hashes[5];
    int idx = 0;
    state_init(&st);
    espeak_tts_params_init(&p);
    p.voice = "default";
    rc = espeak_tts_synthesize(eng, "parameter test", &p, on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK, "params base");
    hashes[idx++] = st.hash;
    state_destroy(&st);
    const int axes[4][4] = {
        {-100, -100, -100, -100}, {100, 100, 100, 100},
        {50, -25, 20, 30}, {0, 0, 0, 0}};
    for (int i = 0; i < 3; i++) {
        state_init(&st);
        espeak_tts_params_init(&p);
        p.voice = "default";
        p.wire_rate = axes[i][0];
        p.wire_pitch = axes[i][1];
        p.wire_volume = axes[i][2];
        p.wire_pitch_range = axes[i][3];
        if (i == 2) {
            p.wire_rate = 50;
            p.wire_pitch = -25;
            p.wire_volume = 20;
            p.wire_pitch_range = 30;
        }
        rc = espeak_tts_synthesize(eng, "parameter test", &p, on_pcm, &st);
        failures += check(rc == ESPEAK_TTS_OK && st.samples > 0, "params vector");
        hashes[idx++] = st.hash;
        state_destroy(&st);
    }
    failures += check(hashes[0] != hashes[1] && hashes[1] != hashes[2], "params change PCM");

    /* Punctuation/capitals/spelling/kind. */
    state_init(&st);
    espeak_tts_params_init(&p);
    p.voice = "default";
    p.punctuation_token = "all";
    rc = espeak_tts_synthesize(eng, "Hello, world!", &p, on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK && st.samples > 0, "punctuation all");
    state_destroy(&st);

    state_init(&st);
    espeak_tts_params_init(&p);
    p.voice = "default";
    p.capitals_token = "icon";
    rc = espeak_tts_synthesize(eng, "NASA", &p, on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK && st.samples > 0, "capitals icon");
    state_destroy(&st);

    state_init(&st);
    espeak_tts_params_init(&p);
    p.voice = "default";
    p.spelling = 1;
    rc = espeak_tts_synthesize(eng, "abc", &p, on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK && st.samples > 0, "spelling");
    state_destroy(&st);

    const uint32_t kinds[3] = {ESPEAK_TTS_KIND_CHAR, ESPEAK_TTS_KIND_KEY,
                               ESPEAK_TTS_KIND_SOUND_ICON};
    const char *kind_text[3] = {"A", " ", "ding"};
    for (int i = 0; i < 3; i++) {
        state_init(&st);
        espeak_tts_params_init(&p);
        p.voice = "default";
        p.utterance_kind = kinds[i];
        rc = espeak_tts_synthesize(eng, kind_text[i], &p, on_pcm, &st);
        failures += check(rc == ESPEAK_TTS_OK && st.samples > 0, "utterance kind");
        if (i == 2 && icons_dir && *icons_dir) {
            /* With a fixture clip present, <audio> synthesis still succeeds. */
            failures += check(st.samples > 0, "sound icon clip");
        }
        state_destroy(&st);
    }

    /* Error paths. */
    state_init(&st);
    espeak_tts_params_init(&p);
    p.voice = "definitely-not-a-voice";
    rc = espeak_tts_synthesize(eng, "x", &p, on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_ERR_INVALID &&
                          strstr(espeak_tts_last_error(), "voice not found") != NULL,
                      "voice not found");
    state_destroy(&st);

    /* Stream lifecycle + cancel via callback. */
    espeak_tts_params_init(&p);
    p.voice = "default";
    espeak_tts_stream *stream = NULL;
    rc = espeak_tts_stream_new(eng, &p, &stream);
    failures += check(rc == ESPEAK_TTS_OK && stream != NULL, "stream_new");
    state_init(&st);
    rc = espeak_tts_stream_synthesize(stream, "stream one", on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK && st.samples > 1000, "stream synth 1");
    uint64_t first = st.hash;
    state_destroy(&st);
    state_init(&st);
    rc = espeak_tts_stream_synthesize(stream, "stream two", on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK && st.samples > 1000 && st.hash != first,
                      "stream reuse");
    state_destroy(&st);

    state_init(&st);
    st.stop_after = 1;
    rc = espeak_tts_stream_synthesize(
        stream, "the quick brown fox jumps over the lazy dog and then keeps running", on_pcm,
        &st);
    failures += check(rc == ESPEAK_TTS_ERR_CANCELLED, "callback cancel rc");
    failures += check(st.chunks == 1, "callback cancel chunk count");
    state_destroy(&st);

    /* Stream reusable after callback cancel. */
    state_init(&st);
    rc = espeak_tts_stream_synthesize(stream, "after cancel", on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK && st.samples > 1000, "stream reusable");
    state_destroy(&st);

    /* Concurrent stream_cancel from another thread. */
    state_init(&st);
    st.wait_cancel = 1;
    CancelArgs ca = {stream, &st};
    pthread_t th;
    failures += check(pthread_create(&th, NULL, cancel_thread, &ca) == 0,
                      "cancel thread create");
    rc = espeak_tts_stream_synthesize(
        stream, "the quick brown fox jumps over the lazy dog and then keeps running", on_pcm,
        &st);
    pthread_join(th, NULL);
    failures += check(rc == ESPEAK_TTS_ERR_CANCELLED, "stream_cancel rc");
    state_destroy(&st);
    state_init(&st);
    rc = espeak_tts_stream_synthesize(stream, "after thread cancel", on_pcm, &st);
    failures += check(rc == ESPEAK_TTS_OK && st.samples > 1000, "reusable after stream_cancel");
    state_destroy(&st);

    /* Per-request params validation. */
    espeak_tts_params bp;
    espeak_tts_params_init(&bp);
    bp.struct_size = 4;
    espeak_tts_stream *bad_stream = NULL;
    failures += check(espeak_tts_stream_new(eng, &bp, &bad_stream) == ESPEAK_TTS_ERR_INVALID &&
                          bad_stream == NULL,
                      "stream_new struct_size rejected");
    espeak_tts_params_init(&bp);
    bp.reserved[0] = 1;
    failures += check(espeak_tts_stream_new(eng, &bp, &bad_stream) == ESPEAK_TTS_ERR_INVALID,
                      "stream_new reserved rejected");
    espeak_tts_params_init(&bp);
    bp.utterance_kind = 99;
    failures += check(espeak_tts_stream_new(eng, &bp, &bad_stream) == ESPEAK_TTS_ERR_INVALID,
                      "stream_new kind rejected");
    espeak_tts_params_init(&bp);
    bp.word_gap = -2;
    failures += check(espeak_tts_stream_new(eng, &bp, &bad_stream) == ESPEAK_TTS_ERR_INVALID,
                      "stream_new word_gap rejected");

    espeak_tts_stream_free(stream);
    espeak_tts_stream_cancel(NULL);
    espeak_tts_stream_free(NULL);
    espeak_tts_engine_free(eng);
    failures += check(espeak_tts_engine_voice_count(NULL) == 0, "null engine accessor");
    failures += check(espeak_tts_voice_count() == 0, "top-level catalog after free");

    /* Re-init with alternate config (capital_pitch_rise 1 coerced to 0,
     * speech-dispatcher-style rate bounds). */
    espeak_tts_config_init(&cfg);
    cfg.voice_data_path = data_parent;
    cfg.capital_pitch_rise = 1;
    cfg.rate_min = 375;
    cfg.rate_normal = 500;
    cfg.rate_max = 1500;
    cfg.word_gap = 2;
    cfg.punctuation = ESPEAK_TTS_PUNCT_SOME;
    cfg.capitals = 1;
    eng = NULL;
    rc = espeak_tts_engine_new(&cfg, &eng);
    failures += check(rc == ESPEAK_TTS_OK && eng != NULL, "engine_new alternate config");
    if (rc == ESPEAK_TTS_OK) {
        state_init(&st);
        espeak_tts_params_init(&p);
        p.voice = "default";
        p.wire_rate = 10;
        rc = espeak_tts_synthesize(eng, "alternate config test", &p, on_pcm, &st);
        failures += check(rc == ESPEAK_TTS_OK && st.samples > 0, "alternate config synth");
        state_destroy(&st);
        espeak_tts_engine_free(eng);
    }

    if (failures) {
        fprintf(stderr, "abi_smoke: %d check(s) failed\n", failures);
        return 1;
    }
    printf("abi_smoke: OK\n");
    return 0;
}
