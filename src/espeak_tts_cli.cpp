// espeak-tts: small CLI over the espeak_tts C ABI for tests and manual use.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "espeak_tts.h"

namespace {

struct Args {
    bool show_version = false;
    bool show_abi = false;
    bool list_voices = false;
    bool list_languages = false;
    bool quiet = false;
    std::string wav_path;
    std::string raw_path;
    std::string marks_path;
    std::string text;
    espeak_tts_config cfg;
    espeak_tts_params params;
};

bool parse_int(const char *s, int *out) {
    if (s == nullptr || *s == '\0') return false;
    char *end = nullptr;
    errno = 0;
    long v = std::strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') return false;
    *out = static_cast<int>(v);
    return true;
}

void usage() {
    std::fputs(
        "usage: espeak-tts [options] TEXT\n"
        "  --version | --abi-version | --list-voices | --list-languages\n"
        "  --data-parent DIR       parent directory containing espeak-data\n"
        "  --sound-icons-dir DIR\n"
        "  --default-voice NAME --default-language TAG\n"
        "  --buflen-ms N --word-gap N\n"
        "  --cfg-punctuation none|all|some --cfg-capitals N --capital-pitch-rise N\n"
        "  --pitch-range-baseline N --rate-min N --rate-normal N --rate-max N\n"
        "  --voice NAME --language TAG --voice-type TOKEN\n"
        "  --gender N --variant N --age N\n"
        "  --rate N --pitch N --pitch-range N --volume N   (SSIP wire -100..100)\n"
        "  --punctuation none|some|all --capitals none|icon|spell\n"
        "  --param-word-gap N --ssml --spelling --kind text|char|key|sound_icon\n"
        "  --wav FILE | --raw FILE | --marks FILE\n"
        "  --quiet\n",
        stderr);
}

bool parse_punct_cfg(const std::string &v, int *out) {
    if (v == "none") { *out = ESPEAK_TTS_PUNCT_NONE; return true; }
    if (v == "all") { *out = ESPEAK_TTS_PUNCT_ALL; return true; }
    if (v == "some") { *out = ESPEAK_TTS_PUNCT_SOME; return true; }
    return false;
}

struct OutputState {
    std::vector<int16_t> samples;
    uint32_t rate = 0;
    std::string marks;
    bool quiet = false;
};

int on_pcm(const int16_t *samples, size_t count, uint32_t rate, void *ud) {
    OutputState *st = static_cast<OutputState *>(ud);
    st->rate = rate;
    st->samples.insert(st->samples.end(), samples, samples + count);
    return 0;
}

void on_mark(const char *name, uint64_t sample_offset, void *ud) {
    OutputState *st = static_cast<OutputState *>(ud);
    st->marks += "MARK " + std::string(name) + " " + std::to_string(sample_offset) + "\n";
    if (!st->quiet) {
        std::fprintf(stderr, "MARK %s %llu\n", name, static_cast<unsigned long long>(sample_offset));
    }
}

bool write_all(const std::string &path, const void *data, size_t len) {
    std::FILE *f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) return false;
    bool ok = std::fwrite(data, 1, len, f) == len;
    ok = (std::fclose(f) == 0) && ok;
    return ok;
}

void put_le16(std::vector<uint8_t> &b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}
void put_le32(std::vector<uint8_t> &b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

}  // namespace

int main(int argc, char **argv) {
    Args args;
    espeak_tts_config_init(&args.cfg);
    espeak_tts_params_init(&args.params);
    args.params.mark_callback = on_mark;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&](const char *name) -> const char * {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "espeak-tts: missing value for %s\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") { usage(); return 0; }
        else if (a == "--version") args.show_version = true;
        else if (a == "--abi-version") args.show_abi = true;
        else if (a == "--list-voices" || a == "--voices-json") args.list_voices = true;
        else if (a == "--list-languages") args.list_languages = true;
        else if (a == "--quiet") args.quiet = true;
        else if (a == "--data-parent") args.cfg.voice_data_path = next("--data-parent");
        else if (a == "--sound-icons-dir") args.cfg.sound_icons_dir = next("--sound-icons-dir");
        else if (a == "--default-voice") args.cfg.default_voice = next("--default-voice");
        else if (a == "--default-language") args.cfg.default_language = next("--default-language");
        else if (a == "--buflen-ms") { int v; if (!parse_int(next("--buflen-ms"), &v)) return 2; args.cfg.buflen_ms = v; }
        else if (a == "--word-gap") { int v; if (!parse_int(next("--word-gap"), &v)) return 2; args.cfg.word_gap = v; }
        else if (a == "--cfg-punctuation") {
            std::string v = next("--cfg-punctuation");
            int p = 0;
            if (!parse_punct_cfg(v, &p)) { std::fprintf(stderr, "bad punctuation: %s\n", v.c_str()); return 2; }
            args.cfg.punctuation = p;
        }
        else if (a == "--cfg-capitals") { int v; if (!parse_int(next("--cfg-capitals"), &v)) return 2; args.cfg.capitals = v; }
        else if (a == "--capital-pitch-rise") { int v; if (!parse_int(next("--capital-pitch-rise"), &v)) return 2; args.cfg.capital_pitch_rise = v; }
        else if (a == "--pitch-range-baseline") { int v; if (!parse_int(next("--pitch-range-baseline"), &v)) return 2; args.cfg.pitch_range_baseline = v; }
        else if (a == "--rate-min") { int v; if (!parse_int(next("--rate-min"), &v)) return 2; args.cfg.rate_min = v; }
        else if (a == "--rate-normal") { int v; if (!parse_int(next("--rate-normal"), &v)) return 2; args.cfg.rate_normal = v; }
        else if (a == "--rate-max") { int v; if (!parse_int(next("--rate-max"), &v)) return 2; args.cfg.rate_max = v; }
        else if (a == "--voice") args.params.voice = next("--voice");
        else if (a == "--language") args.params.language = next("--language");
        else if (a == "--voice-type") args.params.voice_type = next("--voice-type");
        else if (a == "--gender") { int v; if (!parse_int(next("--gender"), &v)) return 2; args.params.gender = v; }
        else if (a == "--variant") { int v; if (!parse_int(next("--variant"), &v)) return 2; args.params.variant = v; }
        else if (a == "--age") { int v; if (!parse_int(next("--age"), &v)) return 2; args.params.age = v; }
        else if (a == "--rate") { int v; if (!parse_int(next("--rate"), &v)) return 2; args.params.wire_rate = v; }
        else if (a == "--pitch") { int v; if (!parse_int(next("--pitch"), &v)) return 2; args.params.wire_pitch = v; }
        else if (a == "--pitch-range") { int v; if (!parse_int(next("--pitch-range"), &v)) return 2; args.params.wire_pitch_range = v; }
        else if (a == "--volume") { int v; if (!parse_int(next("--volume"), &v)) return 2; args.params.wire_volume = v; }
        else if (a == "--punctuation") args.params.punctuation_token = next("--punctuation");
        else if (a == "--capitals") args.params.capitals_token = next("--capitals");
        else if (a == "--param-word-gap") { int v; if (!parse_int(next("--param-word-gap"), &v)) return 2; args.params.word_gap = v; }
        else if (a == "--ssml") args.params.ssml = 1;
        else if (a == "--spelling") args.params.spelling = 1;
        else if (a == "--kind") {
            std::string k = next("--kind");
            if (k == "text") args.params.utterance_kind = ESPEAK_TTS_KIND_TEXT;
            else if (k == "char") args.params.utterance_kind = ESPEAK_TTS_KIND_CHAR;
            else if (k == "key") args.params.utterance_kind = ESPEAK_TTS_KIND_KEY;
            else if (k == "sound_icon") args.params.utterance_kind = ESPEAK_TTS_KIND_SOUND_ICON;
            else { std::fprintf(stderr, "bad kind: %s\n", k.c_str()); return 2; }
        }
        else if (a == "--wav") args.wav_path = next("--wav");
        else if (a == "--raw") args.raw_path = next("--raw");
        else if (a == "--marks") args.marks_path = next("--marks");
        else if (a == "--") {
            for (int j = i + 1; j < argc; j++) {
                if (!args.text.empty()) args.text.push_back(' ');
                args.text += argv[j];
            }
            break;
        }
        else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "espeak-tts: unknown option %s\n", a.c_str());
            return 2;
        } else {
            if (!args.text.empty()) args.text.push_back(' ');
            args.text += a;
        }
    }

    if (args.show_version) {
        std::printf("espeak-tts %s\n", espeak_tts_version());
        return 0;
    }
    if (args.show_abi) {
        std::printf("%u\n", espeak_tts_abi_version());
        return 0;
    }

    // List commands still need an initialised engine (catalog comes from data).
    if (args.list_voices || args.list_languages || !args.text.empty() ||
        !args.wav_path.empty() || !args.raw_path.empty()) {
        espeak_tts_engine *engine = nullptr;
        int rc = espeak_tts_engine_new(&args.cfg, &engine);
        if (rc != ESPEAK_TTS_OK) {
            std::fprintf(stderr, "espeak-tts: engine_new: %s (%d)\n", espeak_tts_last_error(), rc);
            return 1;
        }
        if (args.list_voices) {
            std::printf("%s\n", espeak_tts_engine_voices_json(engine));
            espeak_tts_engine_free(engine);
            return 0;
        }
        if (args.list_languages) {
            uint32_t n = espeak_tts_engine_language_count(engine);
            for (uint32_t i = 0; i < n; i++) {
                const char *code = espeak_tts_engine_language_code(engine, i);
                std::printf("%s\n", code ? code : "");
            }
            espeak_tts_engine_free(engine);
            return 0;
        }
        OutputState st;
        st.quiet = args.quiet;
        args.params.mark_callback = on_mark;
        args.params.mark_userdata = &st;
        rc = espeak_tts_synthesize(engine, args.text.c_str(), &args.params, on_pcm, &st);
        espeak_tts_engine_free(engine);
        if (rc != ESPEAK_TTS_OK) {
            std::fprintf(stderr, "espeak-tts: synthesize: %s (%d)\n", espeak_tts_last_error(), rc);
            return 1;
        }
        std::vector<uint8_t> bytes;
        const uint8_t *raw = reinterpret_cast<const uint8_t *>(st.samples.data());
        size_t raw_len = st.samples.size() * sizeof(int16_t);
        if (!args.wav_path.empty()) {
            uint32_t data_len = static_cast<uint32_t>(raw_len);
            uint32_t riff_len = 36 + data_len;
            bytes.reserve(44 + raw_len);
            bytes.insert(bytes.end(), {'R', 'I', 'F', 'F'});
            put_le32(bytes, riff_len);
            bytes.insert(bytes.end(), {'W', 'A', 'V', 'E'});
            bytes.insert(bytes.end(), {'f', 'm', 't', ' '});
            put_le32(bytes, 16);
            put_le16(bytes, 1);  // PCM
            put_le16(bytes, 1);  // mono
            put_le32(bytes, st.rate);
            put_le32(bytes, st.rate * 2);
            put_le16(bytes, 2);
            put_le16(bytes, 16);
            bytes.insert(bytes.end(), {'d', 'a', 't', 'a'});
            put_le32(bytes, data_len);
            bytes.insert(bytes.end(), raw, raw + raw_len);
            if (!write_all(args.wav_path, bytes.data(), bytes.size())) {
                std::fprintf(stderr, "espeak-tts: cannot write %s\n", args.wav_path.c_str());
                return 1;
            }
        }
        if (!args.raw_path.empty()) {
            if (!write_all(args.raw_path, raw, raw_len)) {
                std::fprintf(stderr, "espeak-tts: cannot write %s\n", args.raw_path.c_str());
                return 1;
            }
        }
        if (args.wav_path.empty() && args.raw_path.empty()) {
            if (raw_len > 0 && std::fwrite(raw, 1, raw_len, stdout) != raw_len) return 1;
        }
        if (!args.marks_path.empty()) {
            if (!write_all(args.marks_path, st.marks.data(), st.marks.size())) return 1;
        }
        if (!args.quiet) {
            std::fprintf(stderr, "samples=%zu bytes=%zu rate=%u\n", st.samples.size(), raw_len,
                         st.rate);
        }
        return 0;
    }
    usage();
    return 2;
}
