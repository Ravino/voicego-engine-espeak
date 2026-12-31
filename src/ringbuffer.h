/* SPSC ringbuffer + bounded mark queue between classic eSpeak's synth callback
 * (producer) and the per-utterance PCM consumer (the espeak_tts_stream_synthesize
 * caller thread). Semantics ported from the voicego classic-espeak plugin:
 * blocking write with backpressure, lock-free per-utterance cancel/eos flags,
 * 64-slot mark queue.
 */
#ifndef ESPEAK_TTS_RINGBUFFER_H
#define ESPEAK_TTS_RINGBUFFER_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "espeak_tts.h"

namespace espeak_tts {

struct Mark {
    char name[64];
    int32_t audio_position_ms;
};

struct UtteranceCtx {
    uint8_t buf[ESPEAK_TTS_RINGBUFFER_BYTES];
    size_t cap = ESPEAK_TTS_RINGBUFFER_BYTES;
    std::atomic<size_t> head{0};
    std::atomic<size_t> tail{0};
    std::atomic<int> eos{0};
    std::atomic<int> cancelled{0};
    std::atomic<uint64_t> dropped{0};

    std::atomic<size_t> marks_head{0};
    std::atomic<size_t> marks_tail{0};
    std::atomic<uint64_t> marks_dropped{0};
    Mark marks[64];

    void reset();
};

/* Non-blocking producer write; returns accepted byte count. */
size_t rb_write(UtteranceCtx *ctx, const uint8_t *src, size_t n);

/* Blocking producer write (backs off with sched_yield then 200 us sleeps);
 * returns bytes written; abandoned bytes after cancel counted in `dropped`. */
size_t rb_write_blocking(UtteranceCtx *ctx, const uint8_t *src, size_t n);

void rb_set_cancelled(UtteranceCtx *ctx);
int rb_cancelled(UtteranceCtx *ctx);
void rb_set_eos(UtteranceCtx *ctx);

size_t rb_read(UtteranceCtx *ctx, uint8_t *dst, size_t n);
int rb_empty(UtteranceCtx *ctx);
int rb_eos(UtteranceCtx *ctx);
uint64_t rb_dropped(UtteranceCtx *ctx);

void rb_push_mark(UtteranceCtx *ctx, const char *name, int32_t audio_position_ms);
int rb_pop_mark(UtteranceCtx *ctx, Mark *out);

}  // namespace espeak_tts

#endif
