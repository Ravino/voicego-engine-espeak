# C ABI v1 (`espeak_tts_*`)

Public header: `include/espeak_tts.h` (sha256
`96f07f4d7640d4f08fbcfeb6995cb36ff053996869a80ca7a1bdac5a76df1bda`).

ABI version `1.0` (`ESPEAK_TTS_ABI_VERSION == 1`, major `1`, minor `0`).
All exported symbols use the `espeak_tts_` prefix; the shared library exports
nothing else.

## Error model

Functions returning `int` use:

| Code | Name | Meaning |
|---:|---|---|
| `0` | `ESPEAK_TTS_OK` | success |
| `-1` | `ESPEAK_TTS_ERR_INVALID` | null/bad argument, unknown voice, malformed struct |
| `-2` | `ESPEAK_TTS_ERR_IO` | eSpeak initialisation/data failure |
| `-3` | `ESPEAK_TTS_ERR_SYNTH` | eSpeak synthesis or parameter error |
| `-4` | `ESPEAK_TTS_ERR_CANCELLED` | cancelled by callback or `stream_cancel` |
| `-5` | `ESPEAK_TTS_ERR_BUSY` | second engine, closed engine, concurrent synth on a stream |
| `-6` | `ESPEAK_TTS_ERR_PANIC` | caught C++ exception/allocation failure |

`espeak_tts_last_error()` returns a thread-local, NUL-terminated message for
the last failed call on the calling thread. Successful calls and most API
entry points clear it. Pointers returned by accessor/catalog functions are
borrowed and valid until the owning engine is freed; strings returned by
`voices_json`/`last_error` remain valid until the next call on that thread or
until the engine is freed respectively.

## Struct rules

`espeak_tts_config` and `espeak_tts_params` begin with `uint32_t
struct_size` and end with reserved zero fields. Always initialise with
`espeak_tts_config_init()` / `espeak_tts_params_init()`; `struct_size` must
equal `sizeof(struct)`, reserved fields must be zero, and pointers must be
NUL-terminated UTF-8 strings (or `NULL`). Passing `NULL` config/params to
`engine_new`/`stream_new`/`synthesize` selects all defaults. Violations return
`INVALID` with an explanatory `last_error`.

### Engine configuration

- `voice_data_path` — parent directory containing `espeak-data` (classic
  `espeak_Initialize` appends `espeak-data`); `NULL`/empty uses eSpeak's
  compiled-in default data path (`/usr/share/espeak-data`).
- `sound_icons_dir` — optional directory holding `<name>.wav`/`.ogg` clips
  for `SOUND_ICON` utterances; non-directory values are ignored.
- `default_voice`, `default_language` — defaults used when a request has no
  voice/language.
- `buflen_ms`, `word_gap` (`0` = eSpeak default), `punctuation` (`0/1/2`),
  `capitals` (`>=0`), `capital_pitch_rise` (default `800` Hz; values `1` and
  `2` are coerced to `0` to preserve the legacy `CAP_LET_RECOGN none pitch`
  behaviour), `pitch_range_baseline` (`0..100`, default `50`).
- `rate_min`, `rate_normal`, `rate_max` — wire-rate axis in words per minute
  (`80/175/450` defaults; strictly increasing positive values).

### Utterance/stream parameters

- `voice` — catalogue voice name or BCP-47 selector; `language` — fallback
  wire language; `voice_type` — SSIP symbolic token (`male1..female3`,
  `child_male`, `child_female`) mapped via eSpeak voice properties with
  catalogue fallback; otherwise `gender` (`0` unset, `1` male, `2` female),
  `variant` (`0..2`), `age` (`0` unset, `10` child).
- `wire_rate`, `wire_pitch`, `wire_pitch_range`, `wire_volume` — SSIP
  signed scalars `-100..100`, mapped to `rate_min..rate_max`, pitch
  `0..100`, native range around `pitch_range_baseline`, and volume
  `0..200`.
- `punctuation_token` (`""` = config default, `"none"`, `"all"`,
  `"some"`; `NULL` uses numeric `punctuation`) and `capitals_token`
  (`""`, `"none"`, `"spell"`, `"icon"`; `NULL` uses numeric `capitals`).
- `word_gap` — in 10 ms units; `-1` uses config.
- `ssml` — input is passed to eSpeak as SSML (`espeakSSML`), including
  prosody wrapping for native rate/pitch/volume; `spelling` applies the G6
  letter-spelling transformation for non-SSML TEXT; `utterance_kind` is one
  of `TEXT`, `CHAR`, `KEY`, `SOUND_ICON` and selects the legacy markup
  transformation (G13 character/key escapes, sound icon clip lookup).
- `mark_callback`/`mark_userdata` — optional extension for SSML
  `<mark name="..."/>`; `sample_offset` is the mono S16LE sample position
  since utterance start (legacy `espeakEVENT_MARK` millisecond-to-sample
  rounding; odd byte offsets are rounded down to an even byte).

## Engine lifecycle and catalog

Classic libespeak is process-global and single-instance. `engine_new()` may
succeed once per process; a second live engine returns `BUSY`. `engine_free()`
marks the handle closed and drops the caller reference; existing streams keep
the engine internals alive until freed, after which `espeak_Terminate()` runs
and a new engine may be created. After `engine_free()` the engine pointer must
not be used; creating streams from a closed handle returns `BUSY`.

Catalog accessors are immutable for the engine lifetime: voice index/name/
language/variant/gender/sample rate, language count/code, and
`voices_json()` (`[{"name","language","variant","gender","sample_rate"}]`).
Top-level `espeak_tts_voice_count/name/voices_json` operate on the active
engine for static-catalog callers.

## Streams and synthesis

`stream_new(engine, params)` captures parameters and retains the engine;
`stream_synthesize(stream, text, callback, userdata)` runs one utterance
synchronously and may be reused sequentially; concurrent synthesis on the same
stream returns `BUSY`; different streams on the same engine serialize on the
engine synthesis mutex. The library is safe to call from multiple threads for
different streams, but `stream_cancel` may be called from any thread while
synthesis is active.

Synthesis uses the legacy topology: a worker thread calls classic
`espeak_Synth` (UTF-8, with `espeakSSML` when applicable) while the calling
thread consumes the 8192-byte SPSC ringbuffer and a 64-entry mark queue,
polling at 100 µs. `callback` receives mono S16LE PCM at `22050` Hz
(`ESPEAK_TTS_NATIVE_SAMPLE_RATE`); calls are made on the calling thread of
`stream_synthesize`, never from the eSpeak worker thread. Mark callbacks fire
immediately before the PCM chunk that follows the mark; marks at/after the
final PCM byte are drained at end of utterance. Returning non-zero from either
callback cancels synthesis and yields `CANCELLED`.

Cancellation (`stream_cancel`) never calls `espeak_Cancel()` (which can
deadlock classic eSpeak); it sets the ringbuffer cancellation/EOS flags, lets
the eSpeak callback return `1`, and synchronizes the worker via
`espeak_Synchronize()` when needed. Timed-out/cancelled counts are not
reported as success. On normal completion, `espeak_Synchronize()` is called
after status `EE_OK`.

`espeak_tts_synthesize()` is a one-shot wrapper around
`stream_new` + `stream_synthesize` + `stream_free`; a `NULL` callback discards
PCM and still validates/synthesizes the text. `espeak_tts_string_free()` frees
caller-owned strings from future minor-ABI helpers.

## Callback and memory rules

- Callbacks must copy/consume data synchronously; the PCM pointer is valid
  only for the duration of the callback.
- Callbacks execute while the stream is active: do not call
  `stream_synthesize`, `stream_free`, or `engine_free` from inside a callback,
  and do not block indefinitely (audio sinks must be realtime-safe).
- Strings and catalog pointers are borrowed; pass UTF-8 text only for the
  duration of `stream_synthesize`.
- Exceptions never cross the C boundary; all entry points catch and convert
  to `ESPEAK_TTS_ERR_PANIC`. Allocations use the same C++ runtime linked
  statically into the library; `espeak_tts_string_free` must only be used with
  strings allocated by `espeak_tts`.

## Parity notes

Golden vectors in `tests/vectors/` were captured from the legacy Go plugin
running all utterances sequentially on one engine. Classic eSpeak carries
state between utterances; a fresh engine produces identical PCM only for the
first utterance of a sequence. `tools/run_golden.py` therefore runs the vector
plan sequentially on one engine; the one-shot API is equivalent for an
independent process/engine per utterance.
