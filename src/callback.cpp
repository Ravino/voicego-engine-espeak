/* Pure C/C++ glue passed to espeak_SetSynthCallback. The only translation unit
 * besides the wrapper that includes <espeak/speak_lib.h>.
 *
 * CALLBACK CONTRACT (classic speak_lib.h): wav == NULL marks synthesis
 * completion; numsamples may legitimately be zero on a non-NULL wav (event-only
 * block) and does NOT mean end of synthesis. eos is set only when wav == NULL.
 * Abort returns (1) also set eos: classic eSpeak's synth may terminate without
 * a final wav == NULL callback. Cancel is ringbuffer-only; espeak_Cancel() is
 * deliberately never called (its internal FIFO semaphore can deadlock under
 * concurrent cancel; the callback return 1 is libespeak's documented abort
 * contract).
 */
#include <espeak/speak_lib.h>
#include <cstring>

#include "ringbuffer.h"

namespace {

void emit_marks(espeak_tts::UtteranceCtx *ctx, espeak_EVENT *events) {
    if (events == nullptr) return;
    for (espeak_EVENT *e = events; e->type != espeakEVENT_LIST_TERMINATED; e++) {
        if (e->type == espeakEVENT_MARK && e->id.name != nullptr) {
            espeak_tts::rb_push_mark(ctx, e->id.name, static_cast<int32_t>(e->audio_position));
        }
    }
}

}  // namespace

extern "C" int espeak_tts_synth_callback(short *wav, int numsamples, espeak_EVENT *events) {
    espeak_tts::UtteranceCtx *ctx = nullptr;
    if (events != nullptr) {
        ctx = static_cast<espeak_tts::UtteranceCtx *>(events[0].user_data);
    }
    if (ctx == nullptr) return 0;

    if (espeak_tts::rb_cancelled(ctx)) {
        espeak_tts::rb_set_eos(ctx);
        return 1;
    }

    if (wav == nullptr) {
        emit_marks(ctx, events);
        espeak_tts::rb_set_eos(ctx);
        return 0;
    }

    if (numsamples > 0) {
        size_t want = static_cast<size_t>(numsamples) * sizeof(short);
        (void)espeak_tts::rb_write_blocking(ctx, reinterpret_cast<const uint8_t *>(wav), want);
        if (espeak_tts::rb_cancelled(ctx)) {
            espeak_tts::rb_set_eos(ctx);
            return 1;
        }
    }
    emit_marks(ctx, events);
    if (espeak_tts::rb_cancelled(ctx)) {
        espeak_tts::rb_set_eos(ctx);
        return 1;
    }
    return 0;
}

extern "C" void espeak_tts_install_callback(void) {
    espeak_SetSynthCallback(espeak_tts_synth_callback);
}

extern "C" espeak_ERROR espeak_tts_call_synth(const char *text, size_t sz, int ssml,
                                              espeak_tts::UtteranceCtx *ctx) {
    unsigned int flags = espeakCHARS_UTF8;
    if (ssml) flags |= espeakSSML;
    return espeak_Synth(text, sz, 0, POS_CHARACTER, 0, flags, nullptr, ctx);
}

extern "C" espeak_ERROR espeak_tts_call_set_voice_by_properties(const char *lang, int gender,
                                                                int variant, int age) {
    espeak_VOICE spec;
    std::memset(&spec, 0, sizeof(spec));
    spec.languages = lang;
    spec.gender = static_cast<unsigned char>(gender);
    spec.variant = static_cast<unsigned char>(variant);
    spec.age = static_cast<unsigned char>(age);
    return espeak_SetVoiceByProperties(&spec);
}
