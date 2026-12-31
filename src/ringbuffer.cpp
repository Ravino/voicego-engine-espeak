#include "ringbuffer.h"

#include <sched.h>
#include <time.h>
#include <cstring>

namespace espeak_tts {

namespace {
constexpr unsigned kSpinYields = 64;
constexpr long kSleepNs = 200000L;  // 200 us
}  // namespace

void UtteranceCtx::reset() {
    cap = ESPEAK_TTS_RINGBUFFER_BYTES;
    head.store(0, std::memory_order_relaxed);
    tail.store(0, std::memory_order_relaxed);
    eos.store(0, std::memory_order_relaxed);
    cancelled.store(0, std::memory_order_relaxed);
    dropped.store(0, std::memory_order_relaxed);
    marks_head.store(0, std::memory_order_relaxed);
    marks_tail.store(0, std::memory_order_relaxed);
    marks_dropped.store(0, std::memory_order_relaxed);
}

size_t rb_write(UtteranceCtx *ctx, const uint8_t *src, size_t n) {
    if (n == 0) return 0;
    size_t head = ctx->head.load(std::memory_order_relaxed);
    size_t tail = ctx->tail.load(std::memory_order_acquire);
    size_t used = head - tail;
    size_t free_bytes = (used > ctx->cap) ? 0 : (ctx->cap - used);
    size_t accept = (n <= free_bytes) ? n : free_bytes;
    if (accept == 0) return 0;
    size_t mask = ctx->cap - 1;
    size_t off = head & mask;
    size_t first = ctx->cap - off;
    if (first > accept) first = accept;
    std::memcpy(ctx->buf + off, src, first);
    if (accept > first) std::memcpy(ctx->buf, src + first, accept - first);
    ctx->head.store(head + accept, std::memory_order_release);
    return accept;
}

size_t rb_write_blocking(UtteranceCtx *ctx, const uint8_t *src, size_t n) {
    size_t written = 0;
    unsigned spins = 0;
    while (written < n) {
        if (ctx->cancelled.load(std::memory_order_acquire)) {
            size_t abandoned = n - written;
            if (abandoned > 0) {
                ctx->dropped.fetch_add(static_cast<uint64_t>(abandoned),
                                       std::memory_order_relaxed);
            }
            return written;
        }
        size_t w = rb_write(ctx, src + written, n - written);
        written += w;
        if (written >= n) break;
        if (w > 0) spins = 0;
        if (spins < kSpinYields) {
            spins++;
            sched_yield();
        } else {
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = kSleepNs;
            nanosleep(&ts, nullptr);
        }
    }
    return written;
}

void rb_set_cancelled(UtteranceCtx *ctx) { ctx->cancelled.store(1, std::memory_order_release); }
int rb_cancelled(UtteranceCtx *ctx) { return ctx->cancelled.load(std::memory_order_acquire); }
void rb_set_eos(UtteranceCtx *ctx) { ctx->eos.store(1, std::memory_order_release); }

size_t rb_read(UtteranceCtx *ctx, uint8_t *dst, size_t n) {
    if (n == 0) return 0;
    size_t tail = ctx->tail.load(std::memory_order_relaxed);
    size_t head = ctx->head.load(std::memory_order_acquire);
    size_t used = head - tail;
    size_t take = (n <= used) ? n : used;
    if (take == 0) return 0;
    size_t mask = ctx->cap - 1;
    size_t off = tail & mask;
    size_t first = ctx->cap - off;
    if (first > take) first = take;
    std::memcpy(dst, ctx->buf + off, first);
    if (take > first) std::memcpy(dst + first, ctx->buf, take - first);
    ctx->tail.store(tail + take, std::memory_order_release);
    return take;
}

int rb_empty(UtteranceCtx *ctx) {
    size_t tail = ctx->tail.load(std::memory_order_relaxed);
    size_t head = ctx->head.load(std::memory_order_acquire);
    return (head == tail) ? 1 : 0;
}

int rb_eos(UtteranceCtx *ctx) { return ctx->eos.load(std::memory_order_acquire); }

uint64_t rb_dropped(UtteranceCtx *ctx) { return ctx->dropped.load(std::memory_order_relaxed); }

void rb_push_mark(UtteranceCtx *ctx, const char *name, int32_t audio_position_ms) {
    size_t head = ctx->marks_head.load(std::memory_order_relaxed);
    size_t tail = ctx->marks_tail.load(std::memory_order_acquire);
    if (head - tail >= 64) {
        ctx->marks_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Mark *slot = &ctx->marks[head % 64];
    if (name == nullptr) {
        slot->name[0] = '\0';
    } else {
        size_t i = 0;
        while (i < 63 && name[i] != '\0') {
            slot->name[i] = name[i];
            i++;
        }
        slot->name[i] = '\0';
    }
    slot->audio_position_ms = audio_position_ms;
    ctx->marks_head.store(head + 1, std::memory_order_release);
}

int rb_pop_mark(UtteranceCtx *ctx, Mark *out) {
    size_t tail = ctx->marks_tail.load(std::memory_order_relaxed);
    size_t head = ctx->marks_head.load(std::memory_order_acquire);
    if (head == tail) return 0;
    *out = ctx->marks[tail % 64];
    ctx->marks_tail.store(tail + 1, std::memory_order_release);
    return 1;
}

}  // namespace espeak_tts
