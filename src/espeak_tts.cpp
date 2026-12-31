/* Clean-room C ABI v1 wrapper around classic eSpeak 1.48.15.
 *
 * Ports the semantics of the voicego classic-espeak plugin: SSIP-wire
 * parameter mapping, SSML <prosody> wrapping, G6/G13 markup rewriting, voice
 * catalog normalization (language tags + sanitized names + variant expansion),
 * resolveVoice / VOICE_TYPE selection, callback/ringbuffer streaming with
 * backpressure and ringbuffer-only cancellation, and index marks.
 */
#include <espeak/speak_lib.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <time.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include "espeak_tts.h"
#include "ringbuffer.h"

extern "C" void espeak_tts_install_callback(void);
extern "C" espeak_ERROR espeak_tts_call_synth(const char *text, size_t sz, int ssml,
                                              espeak_tts::UtteranceCtx *ctx);
extern "C" espeak_ERROR espeak_tts_call_set_voice_by_properties(const char *lang, int gender,
                                                                int variant, int age);

namespace espeak_tts {

constexpr uint32_t kNativeRate = ESPEAK_TTS_NATIVE_SAMPLE_RATE;

// ---------------------------------------------------------------------------
// Thread-local error message
// ---------------------------------------------------------------------------
thread_local std::string t_last_error;

void clear_error() { t_last_error.clear(); }

int fail(int code, const std::string &msg) {
    t_last_error = msg;
    return code;
}

// ---------------------------------------------------------------------------
// UTF-8 helpers (Go rune iteration/encoding semantics)
// ---------------------------------------------------------------------------
struct Rune {
    uint32_t cp;
    size_t size;
};

constexpr uint32_t kRuneError = 0xFFFD;

Rune decode_rune(const std::string &s, size_t pos) {
    if (pos >= s.size()) return {kRuneError, 0};
    const unsigned char *p = reinterpret_cast<const unsigned char *>(s.data() + pos);
    const size_t n = s.size() - pos;
    unsigned char c = p[0];
    if (c < 0x80) return {c, 1};
    int need = 0;
    uint32_t cp = 0;
    uint32_t min = 0;
    if (c >= 0xC2 && c <= 0xDF) {
        need = 1; cp = c & 0x1F; min = 0x80;
    } else if (c >= 0xE0 && c <= 0xEF) {
        need = 2; cp = c & 0x0F; min = 0x800;
    } else if (c >= 0xF0 && c <= 0xF4) {
        need = 3; cp = c & 0x07; min = 0x10000;
    } else {
        return {kRuneError, 1};
    }
    if (n < static_cast<size_t>(need + 1)) return {kRuneError, 1};
    for (int i = 1; i <= need; i++) {
        if ((p[i] & 0xC0) != 0x80) return {kRuneError, 1};
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return {kRuneError, 1};
    }
    return {cp, static_cast<size_t>(need + 1)};
}

void append_rune(std::string &out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool is_go_space(uint32_t r) {
    if (r == ' ' || (r >= 0x09 && r <= 0x0D)) return true;
    switch (r) {
        case 0x85:
        case 0xA0:
        case 0x1680:
        case 0x2028:
        case 0x2029:
        case 0x202F:
        case 0x205F:
        case 0x3000:
            return true;
        default:
            return r >= 0x2000 && r <= 0x200A;
    }
}

bool is_go_control(uint32_t r) {
    return r <= 0x1F || (r >= 0x7F && r <= 0x9F);
}

std::string ascii_lower(const std::string &s) {
    std::string out = s;
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return out;
}

std::string trim_space(const std::string &s) {
    size_t start = 0;
    while (start < s.size()) {
        Rune r = decode_rune(s, start);
        if (!is_go_space(r.cp)) break;
        start += r.size;
    }
    size_t end = start;
    size_t pos = start;
    while (pos < s.size()) {
        Rune r = decode_rune(s, pos);
        if (r.size == 0) break;
        size_t next = pos + r.size;
        if (!is_go_space(r.cp)) end = next;
        pos = next;
    }
    return s.substr(start, end - start);
}

// ---------------------------------------------------------------------------
// BCP-47 normalization/matching (mirrors pkg/api/types/language.go)
// ---------------------------------------------------------------------------
enum class LangCase { Lower, Title, Upper };

bool is_ascii_alpha(const std::string &s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return false;
    }
    return true;
}

bool is_region_subtag(const std::string &p) {
    if (p.size() == 2) return is_ascii_alpha(p);
    if (p.size() == 3) {
        for (unsigned char c : p) {
            if (c < '0' || c > '9') return false;
        }
        return true;
    }
    return false;
}

LangCase subtag_case(int idx, const std::string &p, bool prev_script) {
    if (idx == 0) return LangCase::Lower;
    if (idx == 1 && p.size() == 4 && is_ascii_alpha(p)) return LangCase::Title;
    if ((idx == 1 || (idx == 2 && prev_script)) && is_region_subtag(p)) return LangCase::Upper;
    return LangCase::Lower;
}

char canonical_subtag_byte(char c, size_t j, LangCase kind) {
    switch (kind) {
        case LangCase::Upper:
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
            break;
        case LangCase::Title:
            if (j == 0) {
                if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
            } else if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c + ('a' - 'A'));
            }
            break;
        default:
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
            break;
    }
    return c;
}

bool subtag_info(int idx, const std::string &p, bool prev_script, LangCase *kind_out,
                 bool *canonical_out) {
    if (p.empty()) {
        *kind_out = LangCase::Lower;
        *canonical_out = false;
        return false;
    }
    bool all_alpha = true, all_digit = true, has_upper = false, has_lower = false;
    for (unsigned char c : p) {
        if (c >= 'a' && c <= 'z') {
            all_digit = false;
            has_lower = true;
        } else if (c >= 'A' && c <= 'Z') {
            all_digit = false;
            has_upper = true;
        } else if (c >= '0' && c <= '9') {
            all_alpha = false;
        } else {
            *kind_out = LangCase::Lower;
            *canonical_out = false;
            return false;
        }
    }
    if (idx == 0) {
        if (!all_alpha) {
            *kind_out = LangCase::Lower;
            *canonical_out = false;
            return false;
        }
        *kind_out = LangCase::Lower;
        *canonical_out = !has_upper;
        return true;
    }
    LangCase kind = LangCase::Lower;
    if (idx == 1 && p.size() == 4 && all_alpha) {
        kind = LangCase::Title;
    } else if ((idx == 1 || (idx == 2 && prev_script)) &&
               ((p.size() == 2 && all_alpha) || (p.size() == 3 && all_digit))) {
        kind = LangCase::Upper;
    }
    *kind_out = kind;
    switch (kind) {
        case LangCase::Upper:
            *canonical_out = !has_lower;
            return true;
        case LangCase::Title:
            if (p[0] >= 'a' && p[0] <= 'z') {
                *canonical_out = false;
                return true;
            }
            for (size_t j = 1; j < p.size(); j++) {
                if (p[j] >= 'A' && p[j] <= 'Z') {
                    *canonical_out = false;
                    return true;
                }
            }
            *canonical_out = true;
            return true;
        default:
            *canonical_out = !has_upper;
            return true;
    }
}

std::string normalize_language_tag(const std::string &tag) {
    std::string raw = trim_space(tag);
    if (raw.empty()) return "";
    const size_t n = raw.size();
    int sub_idx = 0;
    size_t start = 0;
    bool prev_script = false;
    bool needs_change = false;
    for (size_t i = 0; i <= n; i++) {
        if (i != n && raw[i] != '-' && raw[i] != '_') continue;
        std::string p = raw.substr(start, i - start);
        LangCase kind;
        bool canonical = false;
        if (!subtag_info(sub_idx, p, prev_script, &kind, &canonical)) {
            return ascii_lower(raw);
        }
        if (!canonical) needs_change = true;
        if (kind == LangCase::Title) {
            prev_script = true;
        } else if (sub_idx == 1) {
            prev_script = false;
        }
        if (i < n && raw[i] != '-') needs_change = true;
        sub_idx++;
        start = i + 1;
    }
    if (!needs_change) return raw;
    std::string out;
    out.reserve(n);
    sub_idx = 0;
    start = 0;
    prev_script = false;
    for (size_t i = 0; i <= n; i++) {
        if (i != n && raw[i] != '-' && raw[i] != '_') continue;
        std::string p = raw.substr(start, i - start);
        LangCase kind = subtag_case(sub_idx, p, prev_script);
        if (sub_idx == 1) prev_script = p.size() == 4 && is_ascii_alpha(p);
        for (size_t j = 0; j < p.size(); j++) {
            out.push_back(canonical_subtag_byte(p[j], j, kind));
        }
        if (i < n) out.push_back('-');
        sub_idx++;
        start = i + 1;
    }
    return out;
}

std::string primary_language_subtag(const std::string &norm) {
    if (norm.empty()) return "";
    size_t dash = norm.find('-');
    if (dash != std::string::npos) return norm.substr(0, dash);
    return norm;
}

bool has_region_subtag(const std::string &norm) {
    size_t first_dash = norm.find('-');
    if (first_dash == std::string::npos || first_dash == 0) return false;
    int sub_idx = 1;
    size_t start = first_dash + 1;
    bool prev_script = false;
    for (size_t i = start; i <= norm.size(); i++) {
        if (i != norm.size() && norm[i] != '-') continue;
        std::string p = norm.substr(start, i - start);
        if ((sub_idx == 1 || (sub_idx == 2 && prev_script)) && is_region_subtag(p)) {
            return true;
        }
        if (sub_idx == 1) prev_script = p.size() == 4 && is_ascii_alpha(p);
        sub_idx++;
        start = i + 1;
    }
    return false;
}

bool match_language(const std::string &a, const std::string &b) {
    std::string na = normalize_language_tag(a);
    std::string nb = normalize_language_tag(b);
    if (na.empty() || nb.empty()) return na == nb;
    if (na == nb) return true;
    if (primary_language_subtag(na) != primary_language_subtag(nb)) return false;
    return !has_region_subtag(na) || !has_region_subtag(nb);
}

std::string espeak_lang_token(const std::string &tag) {
    return ascii_lower(normalize_language_tag(tag));
}

bool bcp47_like(const std::string &s) {
    size_t pos = 0;
    size_t first = 0;
    while (first < s.size() && s[first] != '-') first++;
    if (first < 2 || first > 3) return false;
    for (size_t i = 0; i < first; i++) {
        if (s[i] < 'a' || s[i] > 'z') return false;
    }
    pos = first;
    while (pos < s.size()) {
        if (s[pos] != '-') return false;
        pos++;
        size_t seg_start = pos;
        while (pos < s.size() && s[pos] != '-') {
            char c = s[pos];
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
            pos++;
        }
        size_t len = pos - seg_start;
        if (len < 1 || len > 8) return false;
    }
    return true;
}

std::string sanitize_voice_name(const std::string &name) {
    std::string out;
    out.reserve(name.size());
    bool pending_sep = false;
    bool started = false;
    size_t pos = 0;
    while (pos < name.size()) {
        Rune r = decode_rune(name, pos);
        if (r.size == 0) break;
        if (is_go_space(r.cp) || is_go_control(r.cp)) {
            if (started) pending_sep = true;
            pos += r.size;
            continue;
        }
        if (pending_sep) {
            out.push_back('_');
            pending_sep = false;
        }
        append_rune(out, r.cp);
        started = true;
        pos += r.size;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Markup and prosody (mirrors markup.go / prosody.go)
// ---------------------------------------------------------------------------
std::string xml_escape(const std::string &s) {
    bool needs = false;
    for (char c : s) {
        if (c == '<' || c == '>' || c == '&' || c == '"' || c == '\'') {
            needs = true;
            break;
        }
    }
    if (!needs) return s;
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '&': out += "&amp;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::string itoa_str(int n) {
    if (n == 0) return "0";
    bool neg = n < 0;
    unsigned long long v = neg ? static_cast<unsigned long long>(-static_cast<long long>(n))
                               : static_cast<unsigned long long>(n);
    char buf[24];
    int i = sizeof(buf);
    while (v > 0) {
        buf[--i] = static_cast<char>('0' + v % 10);
        v /= 10;
    }
    if (neg) buf[--i] = '-';
    return std::string(buf + i, sizeof(buf) - i);
}

std::string char_markup(const std::string &text) {
    Rune r = decode_rune(text, 0);
    uint32_t cp = r.cp;
    if (r.size == 0 && text.empty()) cp = ' ';
    return "<say-as interpret-as=\"tts:char\">&#" + itoa_str(static_cast<int>(cp)) +
           ";</say-as>";
}

std::string key_token(const std::string &key) {
    if (key == " ") return "space";
    if (key == "\t") return "tab";
    if (key == "_") return "underscore";
    if (key == "\"") return "double-quote";
    return key;
}

std::string key_markup(const std::string &text) {
    return "<say-as interpret-as=\"tts:key\">" + xml_escape(key_token(text)) + "</say-as>";
}

std::string spell_markup(const std::string &text) {
    if (text.empty()) return "";
    std::string out;
    out.reserve(text.size() * 4);
    size_t pos = 0;
    while (pos < text.size()) {
        Rune r = decode_rune(text, pos);
        if (r.size == 0) break;
        if (is_go_space(r.cp)) {
            append_rune(out, r.cp);
        } else {
            out += "<say-as interpret-as=\"tts:char\">&#";
            out += itoa_str(static_cast<int>(r.cp));
            out += ";</say-as>";
        }
        pos += r.size;
    }
    return out;
}

bool safe_icon_name(const std::string &name) {
    if (name.empty() || name == "." || name == "..") return false;
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) return false;
    if (name.find('\0') != std::string::npos) return false;
    return true;
}

std::string find_sound_icon(const std::string &dir, const std::string &name) {
    if (dir.empty() || !safe_icon_name(name)) return "";
    for (const char *ext : {".wav", ".ogg"}) {
        std::string path = dir;
        if (!path.empty() && path.back() != '/') path.push_back('/');
        path += name;
        path += ext;
        struct stat st;
        if (stat(path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode)) return path;
    }
    return "";
}

struct PreparedText {
    std::string text;
    bool ssml;
};

PreparedText prepare_utterance(const std::string &text, bool ssml, bool spelling,
                               uint32_t kind, const std::string &sound_icons_dir) {
    switch (kind) {
        case ESPEAK_TTS_KIND_CHAR:
            return {char_markup(text), true};
        case ESPEAK_TTS_KIND_KEY:
            return {key_markup(text), true};
        case ESPEAK_TTS_KIND_SOUND_ICON: {
            std::string p = find_sound_icon(sound_icons_dir, text);
            if (!p.empty()) {
                return {"<audio src=\"" + xml_escape(p) + "\">" + xml_escape(text) + "</audio>",
                        true};
            }
            return {text, false};
        }
        default:
            if (spelling && !ssml) return {spell_markup(text), true};
            return {text, ssml};
    }
}

struct NativeParams {
    int rate = ESPEAK_TTS_RATE_NORMAL;
    int pitch = ESPEAK_TTS_PITCH_NORMAL;
    int volume = ESPEAK_TTS_VOLUME_NORMAL;
    int range = ESPEAK_TTS_RANGE_NORMAL;
};

std::string prosody_wrap(const std::string &body, const NativeParams &p) {
    int pct = p.rate * 100 / ESPEAK_TTS_RATE_NORMAL;
    return "<prosody rate=\"" + itoa_str(pct) + "%\" pitch=\"" + itoa_str(p.pitch) +
           "\" volume=\"" + itoa_str(p.volume) + "\">" + body + "</prosody>";
}

int round_div(int a, int b) { return (a + b / 2) / b; }

int map_signed(int wire, int min_v, int def, int max_v) {
    if (wire <= -100) return min_v;
    if (wire >= 100) return max_v;
    if (wire == 0) return def;
    if (wire < 0) {
        int span = def - min_v;
        return def - round_div(-wire * span, 100);
    }
    int span = max_v - def;
    return def + round_div(wire * span, 100);
}

int map_pitch_range(int wire, int baseline) {
    if (baseline < ESPEAK_TTS_RANGE_MIN) baseline = ESPEAK_TTS_RANGE_MIN;
    if (baseline > ESPEAK_TTS_RANGE_MAX) baseline = ESPEAK_TTS_RANGE_MAX;
    if (wire <= -100) return ESPEAK_TTS_RANGE_MIN;
    if (wire >= 100) return ESPEAK_TTS_RANGE_MAX;
    if (wire < 0) return round_div((wire + 100) * baseline, 100);
    return baseline + round_div(wire * (ESPEAK_TTS_RANGE_MAX - baseline), 100);
}

int map_punctuation_token(const std::string &token, int cfg_default) {
    if (token.empty()) return cfg_default;
    if (token == "none") return ESPEAK_TTS_PUNCT_NONE;
    if (token == "some" || token == "most") return ESPEAK_TTS_PUNCT_SOME;
    if (token == "all") return ESPEAK_TTS_PUNCT_ALL;
    return cfg_default;
}

int map_cap_token(const std::string &token, int cfg_default, int capital_pitch_rise) {
    if (token.empty()) return cfg_default;
    if (token == "none") {
        if (capital_pitch_rise == 1 || capital_pitch_rise == 2 || capital_pitch_rise < 0) return 0;
        return capital_pitch_rise;
    }
    if (token == "spell") return 2;
    if (token == "icon") return 1;
    return cfg_default;
}

bool map_voice_type(const std::string &token, int *gender, int *variant, int *age) {
    if (token == "male1") { *gender = 1; *variant = 0; *age = 0; return true; }
    if (token == "male2") { *gender = 1; *variant = 1; *age = 0; return true; }
    if (token == "male3") { *gender = 1; *variant = 2; *age = 0; return true; }
    if (token == "female1") { *gender = 2; *variant = 0; *age = 0; return true; }
    if (token == "female2") { *gender = 2; *variant = 1; *age = 0; return true; }
    if (token == "female3") { *gender = 2; *variant = 2; *age = 0; return true; }
    if (token == "child_male") { *gender = 1; *variant = 0; *age = 10; return true; }
    if (token == "child_female") { *gender = 2; *variant = 0; *age = 10; return true; }
    return false;
}

// ---------------------------------------------------------------------------
// Engine and catalog
// ---------------------------------------------------------------------------
struct VoiceEntry {
    std::string name;
    std::string language;
    std::string variant;
    std::string gender;
};

struct Engine {
    std::atomic<int> refs{1};
    std::atomic<bool> closed{false};

    std::string voice_data_path;
    std::string sound_icons_dir;
    std::string default_voice;
    std::string default_language;
    std::string library_version;
    int buflen_ms = 0;
    int word_gap = 0;
    int punctuation = ESPEAK_TTS_PUNCT_NONE;
    int capitals = 0;
    int capital_pitch_rise = ESPEAK_TTS_DEFAULT_CAPITAL_PITCH_RISE;
    int pitch_range_baseline = ESPEAK_TTS_RANGE_NORMAL;
    int rate_min = ESPEAK_TTS_RATE_MIN;
    int rate_normal = ESPEAK_TTS_RATE_NORMAL;
    int rate_max = ESPEAK_TTS_RATE_MAX;
    uint32_t sample_rate = kNativeRate;

    std::vector<VoiceEntry> voices;
    std::vector<std::string> languages;
    std::unordered_map<std::string, std::vector<size_t>> voices_by_lang;
    std::unordered_map<std::string, std::string> native_base_by_clean;
    std::string voices_json;

    std::mutex synth_mu;
    int last_punctuation = ESPEAK_TTS_PUNCT_NONE;
    int last_capitals = 0;
    int last_range = ESPEAK_TTS_RANGE_NORMAL;
    int last_word_gap = 0;
};

std::mutex g_engine_mu;
Engine *g_active = nullptr;
bool g_espeak_initialized = false;

void engine_retain(Engine *e) { e->refs.fetch_add(1, std::memory_order_relaxed); }

void engine_finalize(Engine *e) {
    std::lock_guard<std::mutex> lk(g_engine_mu);
    if (g_espeak_initialized) {
        (void)espeak_Terminate();
        g_espeak_initialized = false;
    }
    if (g_active == e) g_active = nullptr;
    delete e;
}

void engine_release(Engine *e) {
    if (e->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) engine_finalize(e);
}

struct RawVoice {
    std::string name;
    std::string language;
    std::string variant;
    std::string gender;
};

std::string primary_language_field(const char *raw) {
    if (raw == nullptr) return "";
    std::string s(raw);
    size_t i = 0;
    while (i < s.size() && static_cast<unsigned char>(s[i]) < 0x20) i++;
    return s.substr(i);
}

std::string gender_from_espeak(int g) {
    if (g == 1) return "male";
    if (g == 2) return "female";
    return "";
}

std::vector<RawVoice> read_voice_list(const espeak_VOICE **pp) {
    std::vector<RawVoice> out;
    if (pp == nullptr) return out;
    for (size_t i = 0;; i++) {
        const espeak_VOICE *entry = pp[i];
        if (entry == nullptr) break;
        RawVoice v;
        v.name = entry->name ? entry->name : "";
        v.language = primary_language_field(entry->languages);
        v.gender = gender_from_espeak(entry->gender);
        out.push_back(v);
    }
    return out;
}

std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

int build_catalog(Engine &e) {
    std::vector<RawVoice> bases = read_voice_list(espeak_ListVoices(nullptr));
    espeak_VOICE filter;
    std::memset(&filter, 0, sizeof(filter));
    filter.languages = "variant";
    std::vector<RawVoice> variants = read_voice_list(espeak_ListVoices(&filter));
    for (auto &v : variants) v.variant = v.name;

    std::vector<RawVoice> expanded = bases;
    if (!variants.empty()) {
        std::set<std::string> seen;
        for (const auto &b : bases) {
            if (b.language.empty() || b.language == "variant") continue;
            std::string key = normalize_language_tag(b.language);
            if (key.empty()) key = b.language;
            if (!seen.insert(key).second) continue;
            for (const auto &v : variants) {
                RawVoice nv;
                nv.name = v.name;
                nv.language = b.language;
                nv.variant = v.name;
                nv.gender = v.gender;
                expanded.push_back(nv);
            }
        }
    }

    std::set<std::string> lang_set;
    for (const auto &in : expanded) {
        std::string lang = normalize_language_tag(in.language);
        std::string name = sanitize_voice_name(in.name);
        VoiceEntry v;
        v.name = name;
        v.language = lang;
        v.variant = in.variant;
        v.gender = in.gender;
        size_t idx = e.voices.size();
        e.voices.push_back(v);
        if (in.variant.empty() && !name.empty() && name != in.name) {
            if (e.native_base_by_clean.find(name) == e.native_base_by_clean.end()) {
                e.native_base_by_clean[name] = in.name;
            }
        }
        if (!lang.empty()) {
            e.voices_by_lang[lang].push_back(idx);
            if (lang_set.insert(lang).second) e.languages.push_back(lang);
        }
    }
    std::sort(e.languages.begin(), e.languages.end());

    // Build voices JSON (array of objects).
    std::string json = "[";
    for (size_t i = 0; i < e.voices.size(); i++) {
        const VoiceEntry &v = e.voices[i];
        if (i) json += ",";
        json += "{\"name\":\"" + json_escape(v.name) + "\",\"language\":\"" +
                json_escape(v.language) + "\",\"variant\":\"" + json_escape(v.variant) +
                "\",\"gender\":\"" + json_escape(v.gender) + "\",\"sample_rate\":" +
                std::to_string(e.sample_rate) + "}";
    }
    json += "]";
    e.voices_json = std::move(json);
    return ESPEAK_TTS_OK;
}

const VoiceEntry *voice_at(const Engine *e, uint32_t index) {
    if (e == nullptr || index >= e->voices.size()) return nullptr;
    return &e->voices[index];
}

bool catalog_has_language(const Engine &e, const std::string &language) {
    std::string norm = normalize_language_tag(language);
    if (norm.empty()) return false;
    if (e.voices_by_lang.find(norm) != e.voices_by_lang.end()) return true;
    for (const auto &kv : e.voices_by_lang) {
        if (match_language(kv.first, norm)) return true;
    }
    return false;
}

bool catalog_has_voice(const Engine &e, const std::string &voice) {
    if (voice.empty()) return false;
    for (const auto &v : e.voices) {
        if (v.name == voice) return true;
    }
    return false;
}

const VoiceEntry *catalog_find_voice(const Engine &e, const std::string &language,
                                     const std::string &name) {
    if (name.empty()) return nullptr;
    std::string norm = normalize_language_tag(language);
    if (norm.empty()) return nullptr;
    auto exact = e.voices_by_lang.find(norm);
    if (exact != e.voices_by_lang.end()) {
        for (size_t idx : exact->second) {
            if (e.voices[idx].name == name) return &e.voices[idx];
        }
    }
    for (const std::string &key : e.languages) {
        if (key == norm || !match_language(key, norm)) continue;
        auto it = e.voices_by_lang.find(key);
        if (it == e.voices_by_lang.end()) continue;
        for (size_t idx : it->second) {
            if (e.voices[idx].name == name) return &e.voices[idx];
        }
    }
    return nullptr;
}

std::string resolve_native_base(const Engine &e, const std::string &voice) {
    if (voice.empty()) return "";
    auto it = e.native_base_by_clean.find(voice);
    if (it != e.native_base_by_clean.end()) return it->second;
    std::string clean = sanitize_voice_name(voice);
    if (clean != voice) {
        auto it2 = e.native_base_by_clean.find(clean);
        if (it2 != e.native_base_by_clean.end()) return it2->second;
    }
    return "";
}

std::string resolve_native_base_or_self(const Engine &e, const std::string &voice) {
    std::string raw = resolve_native_base(e, voice);
    if (!raw.empty()) return raw;
    return voice;
}

std::string resolve_voice(const Engine &e, const std::string &voice, const std::string &lang) {
    if (voice.empty() && lang.empty()) return resolve_native_base_or_self(e, e.default_voice);
    if (voice.empty()) return espeak_lang_token(lang);
    if (!lang.empty()) {
        const VoiceEntry *v = catalog_find_voice(e, lang, voice);
        if (v != nullptr) {
            std::string tag = espeak_lang_token(v->language);
            if (tag.empty()) tag = espeak_lang_token(lang);
            if (!v->variant.empty()) return tag + "+" + v->variant;
            return tag;
        }
    }
    if (lang.empty()) {
        std::string nt = espeak_lang_token(voice);
        if (bcp47_like(nt) && catalog_has_language(e, nt)) return nt;
    }
    return resolve_native_base_or_self(e, voice);
}

std::vector<std::string> fallback_voice_names(const Engine &e, const std::string &language) {
    std::vector<std::string> out;
    auto add = [&](const std::string &name) {
        if (name.empty()) return;
        for (const auto &n : out) {
            if (n == name) return;
        }
        out.push_back(name);
    };
    if (!language.empty()) add(resolve_voice(e, "", language));
    add(resolve_voice(e, "", ""));
    return out;
}

// ---------------------------------------------------------------------------
// Parameter/stream state
// ---------------------------------------------------------------------------
struct StreamConfig {
    std::string voice;
    std::string language;
    std::string voice_type;
    int gender = 0;
    int variant = 0;
    int age = 0;
    int wire_rate = 0;
    int wire_pitch = 0;
    int wire_pitch_range = 0;
    int wire_volume = 0;
    bool punctuation_token_present = false;
    std::string punctuation_token;
    bool capitals_token_present = false;
    std::string capitals_token;
    uint32_t punctuation = ESPEAK_TTS_PUNCT_NONE;
    uint32_t capitals = 0;
    int word_gap = -1;
    bool ssml = false;
    bool spelling = false;
    uint32_t kind = ESPEAK_TTS_KIND_TEXT;
    espeak_tts_mark_callback mark_callback = nullptr;
    void *mark_userdata = nullptr;
};

bool parse_params(const espeak_tts_params *params, StreamConfig *out, std::string *err) {
    StreamConfig c;
    if (params != nullptr) {
        if (params->struct_size != sizeof(espeak_tts_params)) {
            *err = "espeak_tts_params.struct_size mismatch";
            return false;
        }
        if (params->reserved[0] != 0 || params->reserved[1] != 0) {
            *err = "espeak_tts_params.reserved must be zero";
            return false;
        }
        c.voice = params->voice ? params->voice : "";
        c.language = params->language ? params->language : "";
        c.voice_type = params->voice_type ? params->voice_type : "";
        c.gender = params->gender;
        c.variant = params->variant;
        c.age = params->age;
        if (c.gender < 0 || c.gender > 255 || c.variant < 0 || c.variant > 255 ||
            c.age < 0 || c.age > 255) {
            *err = "espeak_tts_params voice selector out of range";
            return false;
        }
        c.wire_rate = params->wire_rate;
        c.wire_pitch = params->wire_pitch;
        c.wire_pitch_range = params->wire_pitch_range;
        c.wire_volume = params->wire_volume;
        if (params->punctuation_token != nullptr) {
            c.punctuation_token_present = true;
            c.punctuation_token = params->punctuation_token;
        } else {
            if (params->punctuation > 2) {
                *err = "espeak_tts_params.punctuation out of range";
                return false;
            }
            c.punctuation = params->punctuation;
        }
        if (params->capitals_token != nullptr) {
            c.capitals_token_present = true;
            c.capitals_token = params->capitals_token;
        } else {
            c.capitals = params->capitals;
        }
        c.word_gap = params->word_gap;
        if (c.word_gap < -1) {
            *err = "espeak_tts_params.word_gap must be >= -1";
            return false;
        }
        c.ssml = params->ssml != 0;
        c.spelling = params->spelling != 0;
        c.kind = params->utterance_kind;
        if (c.kind > ESPEAK_TTS_KIND_SOUND_ICON) {
            *err = "espeak_tts_params.utterance_kind out of range";
            return false;
        }
        c.mark_callback = params->mark_callback;
        c.mark_userdata = params->mark_userdata;
    }
    *out = std::move(c);
    return true;
}

struct Stream {
    Engine *engine = nullptr;
    StreamConfig cfg;
    std::mutex mu;
    bool in_synth = false;
    bool cancel_requested = false;
    UtteranceCtx *active_ctx = nullptr;
};

void stream_clear_and_free(Stream *s) {
    if (s == nullptr) return;
    Engine *e = nullptr;
    {
        std::lock_guard<std::mutex> lk(s->mu);
        s->active_ctx = nullptr;
        s->in_synth = false;
        s->cancel_requested = false;
        e = s->engine;
    }
    delete s;
    if (e) engine_release(e);
}

bool stream_cancelled(Stream *s) {
    if (s == nullptr) return false;
    std::lock_guard<std::mutex> lk(s->mu);
    return s->cancel_requested;
}

int apply_voice_selection(Engine &e, Stream *s) {
    const StreamConfig &c = s->cfg;
    const bool has_voice = !c.voice.empty();
    const bool has_vt = !c.voice_type.empty();
    const bool explicit_props = !has_voice && !has_vt &&
                                (c.gender != 0 || c.variant != 0 || c.age != 0);
    if (!has_voice && (has_vt || explicit_props)) {
        std::string lang_tok = espeak_lang_token(c.language);
        if (lang_tok.empty()) lang_tok = espeak_lang_token(e.default_language);
        int gender = c.gender, variant = c.variant, age = c.age;
        bool ok = true;
        if (has_vt) {
            std::string vt = ascii_lower(trim_space(c.voice_type));
            ok = map_voice_type(vt, &gender, &variant, &age);
        }
        if (!ok) {
            for (const auto &cand : fallback_voice_names(e, c.language)) {
                if (stream_cancelled(s)) return ESPEAK_TTS_ERR_CANCELLED;
                if (espeak_SetVoiceByName(cand.c_str()) == EE_OK) return ESPEAK_TTS_OK;
            }
            return ESPEAK_TTS_OK;
        }
        const char *lang = lang_tok.empty() ? nullptr : lang_tok.c_str();
        espeak_ERROR rc = espeak_tts_call_set_voice_by_properties(lang, gender, variant, age);
        if (rc == EE_OK) return ESPEAK_TTS_OK;
        if (rc == EE_INTERNAL_ERROR || rc == 2) {
            for (const auto &cand : fallback_voice_names(e, c.language)) {
                if (stream_cancelled(s)) return ESPEAK_TTS_ERR_CANCELLED;
                if (espeak_SetVoiceByName(cand.c_str()) == EE_OK) return ESPEAK_TTS_OK;
            }
            return ESPEAK_TTS_OK;
        }
        return fail(ESPEAK_TTS_ERR_SYNTH,
                    "espeak_SetVoiceByProperties failed (code=" +
                        std::to_string(static_cast<int>(rc)) + ")");
    }
    std::string voice = resolve_voice(e, c.voice, c.language);
    if (!voice.empty()) {
        espeak_ERROR rc = espeak_SetVoiceByName(voice.c_str());
        if (rc != EE_OK) {
            if (rc == EE_INTERNAL_ERROR || rc == 2) {
                return fail(ESPEAK_TTS_ERR_INVALID,
                            "voice not found: espeak_SetVoiceByName(" + voice + ")");
            }
            return fail(ESPEAK_TTS_ERR_SYNTH,
                        "espeak_SetVoiceByName(" + voice + ") failed (code=" +
                            std::to_string(static_cast<int>(rc)) + ")");
        }
    }
    return ESPEAK_TTS_OK;
}

NativeParams compute_native_params(const Engine &e, const StreamConfig &c) {
    NativeParams np;
    np.rate = map_signed(c.wire_rate, e.rate_min, e.rate_normal, e.rate_max);
    np.pitch = map_signed(c.wire_pitch, ESPEAK_TTS_PITCH_MIN, ESPEAK_TTS_PITCH_NORMAL,
                          ESPEAK_TTS_PITCH_MAX);
    np.volume = map_signed(c.wire_volume, ESPEAK_TTS_VOLUME_MIN, ESPEAK_TTS_VOLUME_NORMAL,
                           ESPEAK_TTS_VOLUME_MAX);
    np.range = map_pitch_range(c.wire_pitch_range, e.pitch_range_baseline);
    return np;
}

int apply_modes(Engine &e, const StreamConfig &c, const NativeParams &np) {
    int punc_mode = c.punctuation_token_present
                        ? map_punctuation_token(c.punctuation_token, e.punctuation)
                        : static_cast<int>(c.punctuation);
    if (punc_mode != e.last_punctuation) {
        espeak_ERROR rc = espeak_SetParameter(espeakPUNCTUATION, punc_mode, 0);
        if (rc == EE_OK) e.last_punctuation = punc_mode;
    }
    int cap_mode = c.capitals_token_present
                       ? map_cap_token(c.capitals_token, e.capitals, e.capital_pitch_rise)
                       : static_cast<int>(c.capitals);
    if (cap_mode != e.last_capitals) {
        espeak_ERROR rc = espeak_SetParameter(espeakCAPITALS, cap_mode, 1);
        if (rc == EE_OK) e.last_capitals = cap_mode;
    }
    if (np.range != e.last_range) {
        espeak_ERROR rc = espeak_SetParameter(espeakRANGE, np.range, 0);
        if (rc == EE_OK) e.last_range = np.range;
    }
    int gap = c.word_gap >= 0 ? c.word_gap : e.last_word_gap;
    if (gap != e.last_word_gap) {
        espeak_ERROR rc = espeak_SetParameter(espeakWORDGAP, gap, 0);
        if (rc == EE_OK) e.last_word_gap = gap;
    }
    return ESPEAK_TTS_OK;
}

int consume_stream(Engine &e, Stream &s, const StreamConfig &c, UtteranceCtx *ctx,
                   espeak_tts_pcm_callback callback, void *userdata, std::thread &worker,
                   const std::atomic<int> &status, bool &joined) {
    uint8_t chunk[ESPEAK_TTS_RINGBUFFER_BYTES];
    const int rate = static_cast<int>(e.sample_rate);
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(s.mu);
            if (s.cancel_requested) {
                rb_set_cancelled(ctx);
                rb_set_eos(ctx);
                return ESPEAK_TTS_ERR_CANCELLED;
            }
        }
        Mark m;
        while (rb_pop_mark(ctx, &m)) {
            if (m.name[0] == '\0' || c.mark_callback == nullptr) continue;
            int64_t offset_bytes = static_cast<int64_t>(m.audio_position_ms) * (rate * 2) / 1000;
            offset_bytes &= ~static_cast<int64_t>(1);
            uint64_t sample_offset = static_cast<uint64_t>(offset_bytes / 2);
            c.mark_callback(m.name, sample_offset, c.mark_userdata);
        }
        size_t n = rb_read(ctx, chunk, sizeof(chunk));
        if (n > 0) {
            if (callback != nullptr) {
                int rc = callback(reinterpret_cast<const int16_t *>(chunk), n / 2,
                                  static_cast<uint32_t>(rate), userdata);
                if (rc != 0) {
                    rb_set_cancelled(ctx);
                    rb_set_eos(ctx);
                    return ESPEAK_TTS_ERR_CANCELLED;
                }
            }
            continue;
        }
        if (rb_eos(ctx) && rb_empty(ctx)) {
            // Drain marks that landed at/after the final PCM byte.
            while (rb_pop_mark(ctx, &m)) {
                if (m.name[0] == '\0' || c.mark_callback == nullptr) continue;
                int64_t offset_bytes =
                    static_cast<int64_t>(m.audio_position_ms) * (rate * 2) / 1000;
                offset_bytes &= ~static_cast<int64_t>(1);
                uint64_t sample_offset = static_cast<uint64_t>(offset_bytes / 2);
                c.mark_callback(m.name, sample_offset, c.mark_userdata);
            }
            {
                std::lock_guard<std::mutex> lk(s.mu);
                if (s.cancel_requested) return ESPEAK_TTS_ERR_CANCELLED;
            }
            worker.join();
            joined = true;
            int st = status.load();
            if (st != EE_OK) {
                return fail(ESPEAK_TTS_ERR_SYNTH,
                            "espeak_Synth failed (code=" + std::to_string(st) + ")");
            }
            (void)espeak_Synchronize();
            return ESPEAK_TTS_OK;
        }
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 100000L;  // 100 us consumer poll
        nanosleep(&ts, nullptr);
    }
}

int synthesize_stream(Stream *s, const char *text_c, espeak_tts_pcm_callback callback,
                      void *userdata) {
    if (s == nullptr) return fail(ESPEAK_TTS_ERR_INVALID, "stream is null");
    if (text_c == nullptr) return fail(ESPEAK_TTS_ERR_INVALID, "text is null");
    const std::string text(text_c);
    Engine &e = *s->engine;

    {
        std::lock_guard<std::mutex> lk(s->mu);
        if (s->in_synth) return fail(ESPEAK_TTS_ERR_BUSY, "stream already synthesizing");
        s->in_synth = true;
        s->cancel_requested = false;
        s->active_ctx = nullptr;
    }
    struct RunGuard {
        Stream *s;
        ~RunGuard() {
            std::lock_guard<std::mutex> lk(s->mu);
            s->active_ctx = nullptr;
            s->in_synth = false;
            s->cancel_requested = false;
        }
    } run_guard{s};

    if (stream_cancelled(s)) return fail(ESPEAK_TTS_ERR_CANCELLED, "cancelled");
    if (e.closed.load()) return fail(ESPEAK_TTS_ERR_BUSY, "engine closed");

    std::unique_lock<std::mutex> engine_lock(e.synth_mu);
    if (stream_cancelled(s)) return fail(ESPEAK_TTS_ERR_CANCELLED, "cancelled");
    if (e.closed.load()) return fail(ESPEAK_TTS_ERR_BUSY, "engine closed");

    int rc = apply_voice_selection(e, s);
    if (rc != ESPEAK_TTS_OK) return rc;
    if (stream_cancelled(s)) return fail(ESPEAK_TTS_ERR_CANCELLED, "cancelled");

    const StreamConfig &c = s->cfg;
    NativeParams np = compute_native_params(e, c);
    apply_modes(e, c, np);
    if (stream_cancelled(s)) return fail(ESPEAK_TTS_ERR_CANCELLED, "cancelled");

    PreparedText prep =
        prepare_utterance(text, c.ssml, c.spelling, c.kind, e.sound_icons_dir);
    std::string body = prep.ssml ? prep.text : xml_escape(prep.text);
    std::string wrapped = prosody_wrap(body, np);

    auto ctx = std::make_unique<UtteranceCtx>();
    ctx->reset();
    {
        std::lock_guard<std::mutex> lk(s->mu);
        s->active_ctx = ctx.get();
        if (s->cancel_requested) {
            rb_set_cancelled(ctx.get());
            rb_set_eos(ctx.get());
        }
    }

    std::atomic<int> status{EE_OK};
    std::thread worker;
    try {
        worker = std::thread([&]() {
            espeak_ERROR synth_rc =
                espeak_tts_call_synth(wrapped.c_str(), wrapped.size() + 1, 1, ctx.get());
            status.store(static_cast<int>(synth_rc));
            if (synth_rc != EE_OK) {
                rb_set_cancelled(ctx.get());
                rb_set_eos(ctx.get());
            }
        });
    } catch (...) {
        std::lock_guard<std::mutex> lk(s->mu);
        s->active_ctx = nullptr;
        return fail(ESPEAK_TTS_ERR_PANIC, "failed to start synth worker thread");
    }

    bool joined = false;
    int consume_rc =
        consume_stream(e, *s, c, ctx.get(), callback, userdata, worker, status, joined);
    if (!joined && worker.joinable()) {
        rb_set_cancelled(ctx.get());
        rb_set_eos(ctx.get());
        worker.join();
        joined = true;
        if (status.load() == EE_OK) {
            (void)espeak_Synchronize();
        }
    }
    {
        std::lock_guard<std::mutex> lk(s->mu);
        s->active_ctx = nullptr;
    }
    return consume_rc;
}

}  // namespace espeak_tts

// ===========================================================================
// Public C ABI
// ===========================================================================
using namespace espeak_tts;

ESPEAK_TTS_API uint32_t espeak_tts_abi_version(void) { return ESPEAK_TTS_ABI_VERSION; }

ESPEAK_TTS_API const char *espeak_tts_version(void) { return "0.1.0"; }

ESPEAK_TTS_API const char *espeak_tts_last_error(void) { return t_last_error.c_str(); }

ESPEAK_TTS_API void espeak_tts_string_free(char *s) { std::free(s); }

ESPEAK_TTS_API void espeak_tts_config_init(espeak_tts_config *config) {
    if (config == nullptr) return;
    std::memset(config, 0, sizeof(*config));
    config->struct_size = sizeof(espeak_tts_config);
    config->voice_data_path = nullptr;
    config->sound_icons_dir = nullptr;
    config->default_voice = nullptr;
    config->default_language = nullptr;
    config->buflen_ms = 0;
    config->word_gap = 0;
    config->punctuation = ESPEAK_TTS_PUNCT_NONE;
    config->capitals = 0;
    config->capital_pitch_rise = ESPEAK_TTS_DEFAULT_CAPITAL_PITCH_RISE;
    config->pitch_range_baseline = ESPEAK_TTS_RANGE_NORMAL;
    config->rate_min = ESPEAK_TTS_RATE_MIN;
    config->rate_normal = ESPEAK_TTS_RATE_NORMAL;
    config->rate_max = ESPEAK_TTS_RATE_MAX;
    config->reserved = 0;
}

ESPEAK_TTS_API void espeak_tts_params_init(espeak_tts_params *params) {
    if (params == nullptr) return;
    std::memset(params, 0, sizeof(*params));
    params->struct_size = sizeof(espeak_tts_params);
    params->voice = nullptr;
    params->language = nullptr;
    params->voice_type = nullptr;
    params->gender = 0;
    params->variant = 0;
    params->age = 0;
    params->wire_rate = 0;
    params->wire_pitch = 0;
    params->wire_pitch_range = 0;
    params->wire_volume = 0;
    params->punctuation_token = "";
    params->capitals_token = "";
    params->punctuation = ESPEAK_TTS_PUNCT_NONE;
    params->capitals = 0;
    params->word_gap = -1;
    params->ssml = 0;
    params->spelling = 0;
    params->utterance_kind = ESPEAK_TTS_KIND_TEXT;
    params->mark_callback = nullptr;
    params->mark_userdata = nullptr;
    params->reserved[0] = 0;
    params->reserved[1] = 0;
}

namespace {

struct EngineConfig {
    std::string voice_data_path;
    std::string sound_icons_dir;
    std::string default_voice;
    std::string default_language;
    int buflen_ms = 0;
    int word_gap = 0;
    int punctuation = ESPEAK_TTS_PUNCT_NONE;
    int capitals = 0;
    int capital_pitch_rise = ESPEAK_TTS_DEFAULT_CAPITAL_PITCH_RISE;
    int pitch_range_baseline = ESPEAK_TTS_RANGE_NORMAL;
    int rate_min = ESPEAK_TTS_RATE_MIN;
    int rate_normal = ESPEAK_TTS_RATE_NORMAL;
    int rate_max = ESPEAK_TTS_RATE_MAX;
};

Engine *as_engine(const espeak_tts_engine *p) {
    return const_cast<Engine *>(reinterpret_cast<const Engine *>(p));
}
Stream *as_stream(const espeak_tts_stream *p) {
    return const_cast<Stream *>(reinterpret_cast<const Stream *>(p));
}
espeak_tts_engine *as_handle(Engine *e) { return reinterpret_cast<espeak_tts_engine *>(e); }
espeak_tts_stream *as_handle(Stream *s) { return reinterpret_cast<espeak_tts_stream *>(s); }

bool parse_engine_config(const espeak_tts_config *cfg, EngineConfig *out, std::string *err) {
    EngineConfig c;
    if (cfg != nullptr) {
        if (cfg->struct_size != sizeof(espeak_tts_config)) {
            *err = "espeak_tts_config.struct_size mismatch";
            return false;
        }
        if (cfg->reserved != 0) {
            *err = "espeak_tts_config.reserved must be zero";
            return false;
        }
        c.voice_data_path = cfg->voice_data_path ? cfg->voice_data_path : "";
        c.sound_icons_dir = trim_space(cfg->sound_icons_dir ? cfg->sound_icons_dir : "");
        c.default_voice = sanitize_voice_name(cfg->default_voice ? cfg->default_voice : "");
        c.default_language = cfg->default_language ? cfg->default_language : "";
        c.buflen_ms = cfg->buflen_ms;
        c.word_gap = cfg->word_gap;
        c.punctuation = cfg->punctuation;
        c.capitals = cfg->capitals;
        c.capital_pitch_rise = cfg->capital_pitch_rise;
        c.pitch_range_baseline = cfg->pitch_range_baseline;
        c.rate_min = cfg->rate_min;
        c.rate_normal = cfg->rate_normal;
        c.rate_max = cfg->rate_max;
    }
    if (c.buflen_ms < 0) {
        *err = "buflen_ms must be >= 0";
        return false;
    }
    if (c.word_gap < 0) {
        *err = "word_gap must be >= 0";
        return false;
    }
    if (c.punctuation < 0 || c.punctuation > 2) {
        *err = "punctuation must be 0 (none), 1 (all) or 2 (some)";
        return false;
    }
    if (c.capitals < 0) {
        *err = "capitals must be >= 0";
        return false;
    }
    if (c.capital_pitch_rise < 0) {
        *err = "capital_pitch_rise must be >= 0";
        return false;
    }
    if (c.capital_pitch_rise == 1 || c.capital_pitch_rise == 2) {
        c.capital_pitch_rise = 0;
    }
    if (c.pitch_range_baseline < 0 || c.pitch_range_baseline > 100) {
        *err = "pitch_range_baseline must be in 0..100";
        return false;
    }
    if (c.rate_min < 1 || c.rate_min > 3000 || c.rate_normal < 1 || c.rate_normal > 3000 ||
        c.rate_max < 1 || c.rate_max > 3000) {
        *err = "rate_min/rate_normal/rate_max must be in 1..3000 wpm";
        return false;
    }
    if (c.rate_min > c.rate_normal) {
        *err = "rate_min must be <= rate_normal";
        return false;
    }
    if (c.rate_normal > c.rate_max) {
        *err = "rate_normal must be <= rate_max";
        return false;
    }
    *out = std::move(c);
    return true;
}

void copy_engine_config(Engine &e, const EngineConfig &c) {
    e.voice_data_path = c.voice_data_path;
    e.sound_icons_dir = c.sound_icons_dir;
    e.default_voice = c.default_voice;
    e.default_language = c.default_language;
    e.buflen_ms = c.buflen_ms;
    e.word_gap = c.word_gap;
    e.punctuation = c.punctuation;
    e.capitals = c.capitals;
    e.capital_pitch_rise = c.capital_pitch_rise;
    e.pitch_range_baseline = c.pitch_range_baseline;
    e.rate_min = c.rate_min;
    e.rate_normal = c.rate_normal;
    e.rate_max = c.rate_max;
}

}  // namespace

ESPEAK_TTS_API int espeak_tts_engine_new(const espeak_tts_config *config,
                                         espeak_tts_engine **out_engine) {
    clear_error();
    if (out_engine == nullptr) return fail(ESPEAK_TTS_ERR_INVALID, "out_engine is null");
    *out_engine = nullptr;
    try {
        EngineConfig ec;
        std::string err;
        if (!parse_engine_config(config, &ec, &err)) return fail(ESPEAK_TTS_ERR_INVALID, err);

        std::lock_guard<std::mutex> lk(g_engine_mu);
        if (g_espeak_initialized) {
            return fail(ESPEAK_TTS_ERR_BUSY,
                        "classic eSpeak engine already initialized in this process");
        }
        const char *path = ec.voice_data_path.empty() ? nullptr : ec.voice_data_path.c_str();
        int rate = espeak_Initialize(AUDIO_OUTPUT_RETRIEVAL, ec.buflen_ms, path, 0);
        if (rate < 0) {
            return fail(ESPEAK_TTS_ERR_IO,
                        "espeak_Initialize failed (returned " + std::to_string(rate) + ")");
        }
        g_espeak_initialized = true;
        struct InitGuard {
            bool active = true;
            ~InitGuard() {
                if (active && g_espeak_initialized) {
                    (void)espeak_Terminate();
                    g_espeak_initialized = false;
                }
            }
        } guard;
        if (rate != static_cast<int>(kNativeRate)) {
            return fail(ESPEAK_TTS_ERR_SYNTH,
                        "espeak_Initialize returned rate " + std::to_string(rate) +
                            ", want " + std::to_string(kNativeRate));
        }
        espeak_tts_install_callback();
        if (espeak_SetParameter(espeakWORDGAP, ec.word_gap, 0) != EE_OK) {
            return fail(ESPEAK_TTS_ERR_SYNTH,
                        "espeak_SetParameter(WORDGAP, " + std::to_string(ec.word_gap) +
                            ") failed");
        }
        if (espeak_SetParameter(espeakPUNCTUATION, ec.punctuation, 0) != EE_OK) {
            return fail(ESPEAK_TTS_ERR_SYNTH,
                        "espeak_SetParameter(PUNCTUATION, " +
                            std::to_string(ec.punctuation) + ") failed");
        }
        if (espeak_SetParameter(espeakCAPITALS, ec.capitals, 1) != EE_OK) {
            return fail(ESPEAK_TTS_ERR_SYNTH,
                        "espeak_SetParameter(CAPITALS, " + std::to_string(ec.capitals) +
                            ") failed");
        }
        // SOUND_ICON directory is optional: a non-directory disables clip lookup.
        if (!ec.sound_icons_dir.empty()) {
            struct stat st;
            if (!(stat(ec.sound_icons_dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode))) {
                ec.sound_icons_dir.clear();
            }
        }
        auto holder = std::make_unique<Engine>();
        copy_engine_config(*holder, ec);
        holder->last_punctuation = ec.punctuation;
        holder->last_capitals = ec.capitals;
        holder->last_range = ESPEAK_TTS_RANGE_NORMAL;
        holder->last_word_gap = ec.word_gap;
        holder->sample_rate = static_cast<uint32_t>(rate);
        const char *lv = espeak_Info(nullptr);
        if (lv != nullptr) holder->library_version = lv;
        int brc = build_catalog(*holder);
        if (brc != ESPEAK_TTS_OK) return brc;
        Engine *e = holder.release();
        g_active = e;
        guard.active = false;
        *out_engine = as_handle(e);
        return ESPEAK_TTS_OK;
    } catch (const std::exception &ex) {
        return fail(ESPEAK_TTS_ERR_PANIC, std::string("engine_new panic: ") + ex.what());
    } catch (...) {
        return fail(ESPEAK_TTS_ERR_PANIC, "engine_new panic");
    }
}

ESPEAK_TTS_API void espeak_tts_engine_free(espeak_tts_engine *engine) {
    clear_error();
    if (engine == nullptr) return;
    try {
        Engine *e = as_engine(engine);
        e->closed.store(true);
        {
            std::lock_guard<std::mutex> lk(g_engine_mu);
            if (g_active == e) g_active = nullptr;
        }
        engine_release(e);
    } catch (...) {
        t_last_error = "engine_free panic";
    }
}

ESPEAK_TTS_API const char *espeak_tts_engine_library_version(
    const espeak_tts_engine *engine) {
    clear_error();
    try {
        const Engine *e = as_engine(engine);
        return e ? e->library_version.c_str() : "";
    } catch (...) {
        t_last_error = "library_version panic";
        return "";
    }
}

ESPEAK_TTS_API uint32_t espeak_tts_engine_sample_rate(const espeak_tts_engine *engine) {
    clear_error();
    try {
        const Engine *e = as_engine(engine);
        return e ? e->sample_rate : 0;
    } catch (...) {
        return 0;
    }
}

ESPEAK_TTS_API uint32_t espeak_tts_engine_voice_count(const espeak_tts_engine *engine) {
    clear_error();
    try {
        const Engine *e = as_engine(engine);
        return e ? static_cast<uint32_t>(e->voices.size()) : 0;
    } catch (...) {
        return 0;
    }
}

ESPEAK_TTS_API const char *espeak_tts_engine_voice_name(const espeak_tts_engine *engine,
                                                         uint32_t index) {
    clear_error();
    try {
        const VoiceEntry *v = voice_at(as_engine(engine), index);
        return v ? v->name.c_str() : nullptr;
    } catch (...) {
        return nullptr;
    }
}

ESPEAK_TTS_API const char *espeak_tts_engine_voice_language(const espeak_tts_engine *engine,
                                                             uint32_t index) {
    clear_error();
    try {
        const VoiceEntry *v = voice_at(as_engine(engine), index);
        return v ? v->language.c_str() : nullptr;
    } catch (...) {
        return nullptr;
    }
}

ESPEAK_TTS_API const char *espeak_tts_engine_voice_variant(const espeak_tts_engine *engine,
                                                            uint32_t index) {
    clear_error();
    try {
        const VoiceEntry *v = voice_at(as_engine(engine), index);
        return v ? v->variant.c_str() : nullptr;
    } catch (...) {
        return nullptr;
    }
}

ESPEAK_TTS_API const char *espeak_tts_engine_voice_gender(const espeak_tts_engine *engine,
                                                           uint32_t index) {
    clear_error();
    try {
        const VoiceEntry *v = voice_at(as_engine(engine), index);
        return v ? v->gender.c_str() : nullptr;
    } catch (...) {
        return nullptr;
    }
}

ESPEAK_TTS_API uint32_t espeak_tts_engine_voice_sample_rate(const espeak_tts_engine *engine,
                                                             uint32_t index) {
    clear_error();
    try {
        const Engine *e = as_engine(engine);
        if (e == nullptr || index >= e->voices.size()) return 0;
        return e->sample_rate;
    } catch (...) {
        return 0;
    }
}

ESPEAK_TTS_API uint32_t espeak_tts_engine_language_count(const espeak_tts_engine *engine) {
    clear_error();
    try {
        const Engine *e = as_engine(engine);
        return e ? static_cast<uint32_t>(e->languages.size()) : 0;
    } catch (...) {
        return 0;
    }
}

ESPEAK_TTS_API const char *espeak_tts_engine_language_code(const espeak_tts_engine *engine,
                                                            uint32_t index) {
    clear_error();
    try {
        const Engine *e = as_engine(engine);
        if (e == nullptr || index >= e->languages.size()) return nullptr;
        return e->languages[index].c_str();
    } catch (...) {
        return nullptr;
    }
}

ESPEAK_TTS_API const char *espeak_tts_engine_voices_json(const espeak_tts_engine *engine) {
    clear_error();
    try {
        const Engine *e = as_engine(engine);
        return e ? e->voices_json.c_str() : "[]";
    } catch (...) {
        return "[]";
    }
}

ESPEAK_TTS_API uint32_t espeak_tts_voice_count(void) {
    clear_error();
    try {
        std::lock_guard<std::mutex> lk(g_engine_mu);
        return g_active ? static_cast<uint32_t>(g_active->voices.size()) : 0;
    } catch (...) {
        return 0;
    }
}

ESPEAK_TTS_API const char *espeak_tts_voice_name(uint32_t index) {
    clear_error();
    try {
        std::lock_guard<std::mutex> lk(g_engine_mu);
        if (g_active == nullptr || index >= g_active->voices.size()) return nullptr;
        return g_active->voices[index].name.c_str();
    } catch (...) {
        return nullptr;
    }
}

ESPEAK_TTS_API const char *espeak_tts_voices_json(void) {
    clear_error();
    try {
        std::lock_guard<std::mutex> lk(g_engine_mu);
        return g_active ? g_active->voices_json.c_str() : "[]";
    } catch (...) {
        return "[]";
    }
}

ESPEAK_TTS_API int espeak_tts_stream_new(const espeak_tts_engine *engine,
                                         const espeak_tts_params *params,
                                         espeak_tts_stream **out_stream) {
    clear_error();
    if (out_stream == nullptr) return fail(ESPEAK_TTS_ERR_INVALID, "out_stream is null");
    *out_stream = nullptr;
    try {
        Engine *e = as_engine(engine);
        if (e == nullptr) return fail(ESPEAK_TTS_ERR_INVALID, "engine is null");
        if (e->closed.load()) return fail(ESPEAK_TTS_ERR_BUSY, "engine closed");
        StreamConfig cfg;
        std::string err;
        if (!parse_params(params, &cfg, &err)) return fail(ESPEAK_TTS_ERR_INVALID, err);
        auto holder = std::make_unique<Stream>();
        holder->engine = e;
        engine_retain(e);
        holder->cfg = std::move(cfg);
        *out_stream = as_handle(holder.release());
        return ESPEAK_TTS_OK;
    } catch (const std::exception &ex) {
        return fail(ESPEAK_TTS_ERR_PANIC, std::string("stream_new panic: ") + ex.what());
    } catch (...) {
        return fail(ESPEAK_TTS_ERR_PANIC, "stream_new panic");
    }
}

ESPEAK_TTS_API void espeak_tts_stream_free(espeak_tts_stream *stream) {
    clear_error();
    if (stream == nullptr) return;
    try {
        Stream *s = as_stream(stream);
        stream_clear_and_free(s);
    } catch (...) {
        t_last_error = "stream_free panic";
    }
}

ESPEAK_TTS_API int espeak_tts_stream_synthesize(espeak_tts_stream *stream,
                                                const char *text_utf8,
                                                espeak_tts_pcm_callback callback,
                                                void *userdata) {
    clear_error();
    if (stream == nullptr) return fail(ESPEAK_TTS_ERR_INVALID, "stream is null");
    if (text_utf8 == nullptr) return fail(ESPEAK_TTS_ERR_INVALID, "text is null");
    try {
        return synthesize_stream(as_stream(stream), text_utf8, callback, userdata);
    } catch (const std::exception &ex) {
        return fail(ESPEAK_TTS_ERR_PANIC, std::string("synthesize panic: ") + ex.what());
    } catch (...) {
        return fail(ESPEAK_TTS_ERR_PANIC, "synthesize panic");
    }
}

ESPEAK_TTS_API void espeak_tts_stream_cancel(espeak_tts_stream *stream) {
    clear_error();
    if (stream == nullptr) return;
    try {
        Stream *s = as_stream(stream);
        std::lock_guard<std::mutex> lk(s->mu);
        if (!s->in_synth) return;
        s->cancel_requested = true;
        if (s->active_ctx != nullptr) {
            rb_set_cancelled(s->active_ctx);
            rb_set_eos(s->active_ctx);
        }
    } catch (...) {
        t_last_error = "stream_cancel panic";
    }
}

ESPEAK_TTS_API int espeak_tts_synthesize(const espeak_tts_engine *engine,
                                         const char *text_utf8,
                                         const espeak_tts_params *params,
                                         espeak_tts_pcm_callback callback,
                                         void *userdata) {
    clear_error();
    if (engine == nullptr) return fail(ESPEAK_TTS_ERR_INVALID, "engine is null");
    if (text_utf8 == nullptr) return fail(ESPEAK_TTS_ERR_INVALID, "text is null");
    try {
        Engine *e = as_engine(engine);
        if (e->closed.load()) return fail(ESPEAK_TTS_ERR_BUSY, "engine closed");
        StreamConfig cfg;
        std::string err;
        if (!parse_params(params, &cfg, &err)) return fail(ESPEAK_TTS_ERR_INVALID, err);
        auto holder = std::make_unique<Stream>();
        holder->engine = e;
        engine_retain(e);
        holder->cfg = std::move(cfg);
        int rc = synthesize_stream(holder.get(), text_utf8, callback, userdata);
        Stream *s = holder.release();
        stream_clear_and_free(s);
        return rc;
    } catch (const std::exception &ex) {
        return fail(ESPEAK_TTS_ERR_PANIC, std::string("synthesize panic: ") + ex.what());
    } catch (...) {
        return fail(ESPEAK_TTS_ERR_PANIC, "synthesize panic");
    }
}
