// Linux TinyASR backend: wraps the original upstream C API (include/tinyasr.h).
// The Rust static library (vendor/tinyasr, built by scripts/build-tinyasr.sh) is linked
// directly into the process. Models are loaded once and reused across recordings; sessions
// and file decoders are created per run from the loaded model context.
#include "tinyasr_shim.h"
#include "tinyasr.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define TZ_ERR_CAP 512u
#define TZ_PATH_CAP 4096u

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} SBuf;

typedef struct {
    char *text;
    size_t len;
    float start;
    float end;
    int join;
} TzWord;

struct HexTinyAsr {
    tinyasr_models *models;
    tinyasr_session *session;
    tinyasr_file *file;
    int session_active;
    atomic_bool aborted;
    uint32_t chunk_ms;
    SBuf committed;
    SBuf partial;
    SBuf last_text;
    TzWord *words;
    size_t n_words;
    size_t cap_words;
};

static void sb_reserve(SBuf *b, size_t extra) {
    size_t need = b->n + extra + 1u;
    if (need <= b->cap) return;
    size_t cap = b->cap ? b->cap * 2u : 256u;
    while (cap < need) cap *= 2u;
    char *np = (char *)realloc(b->p, cap);
    if (!np) return;
    b->p = np;
    b->cap = cap;
}

static void sb_clear(SBuf *b) {
    b->n = 0;
    if (b->p && b->cap) b->p[0] = '\0';
}

static void sb_free(SBuf *b) {
    free(b->p);
    b->p = NULL;
    b->n = 0;
    b->cap = 0;
}

static void sb_append_n(SBuf *b, const char *s, size_t n) {
    if (!s || n == 0) return;
    sb_reserve(b, n);
    if (!b->p || b->n + n + 1u > b->cap) return;
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

static void sb_append_word(SBuf *b, const char *word, size_t len, int join) {
    if (!word || len == 0) return;
    if (!join && b->n > 0) {
        char last = b->p[b->n - 1u];
        if (last != ' ' && last != '\n' && last != '\t') sb_append_n(b, " ", 1);
    }
    sb_append_n(b, word, len);
}

static void clear_words(HexTinyAsr *h) {
    for (size_t i = 0; i < h->n_words; i++) free(h->words[i].text);
    h->n_words = 0;
}

static void push_word(HexTinyAsr *h, const char *text, size_t len, float start, float end, int join) {
    if (h->n_words == h->cap_words) {
        size_t nc = h->cap_words ? h->cap_words * 2u : 64u;
        TzWord *nw = (TzWord *)realloc(h->words, nc * sizeof(TzWord));
        if (!nw) return;
        h->words = nw;
        h->cap_words = nc;
    }
    char *copy = (char *)malloc(len + 1u);
    if (!copy) return;
    memcpy(copy, text, len);
    copy[len] = '\0';
    h->words[h->n_words++] = (TzWord){ copy, len, start, end, join };
}

static void json_err(char *err, size_t cap, const char *msg) {
    if (!err || cap == 0) return;
    snprintf(err, cap, "%s", msg);
}

static void json_skip_ws(const char **pp) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    *pp = p;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void append_utf8(SBuf *b, unsigned cp) {
    char out[4];
    size_t n = 0;
    if (cp <= 0x7Fu) {
        out[0] = (char)cp;
        n = 1;
    } else if (cp <= 0x7FFu) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        n = 2;
    } else if (cp <= 0xFFFFu) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        n = 3;
    } else {
        out[0] = (char)(0xF0u | (cp >> 18));
        out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (char)(0x80u | (cp & 0x3Fu));
        n = 4;
    }
    sb_append_n(b, out, n);
}

// Parses a JSON string at *pp (which points at the opening quote), appending decoded bytes to out.
static int json_string(const char **pp, SBuf *out) {
    const char *p = *pp;
    if (*p != '"') return 0;
    p++;
    while (*p && *p != '"') {
        if (*p != '\\') {
            sb_append_n(out, p, 1);
            p++;
            continue;
        }
        p++;
        if (!*p) return 0;
        char c = *p++;
        switch (c) {
            case '"': sb_append_n(out, "\"", 1); break;
            case '\\': sb_append_n(out, "\\", 1); break;
            case '/': sb_append_n(out, "/", 1); break;
            case 'b': sb_append_n(out, "\b", 1); break;
            case 'f': sb_append_n(out, "\f", 1); break;
            case 'n': sb_append_n(out, "\n", 1); break;
            case 'r': sb_append_n(out, "\r", 1); break;
            case 't': sb_append_n(out, "\t", 1); break;
            case 'u': {
                unsigned cp = 0;
                for (int i = 0; i < 4; i++) {
                    int v = hex_val(p[i]);
                    if (v < 0) return 0;
                    cp = (cp << 4) | (unsigned)v;
                }
                p += 4;
                append_utf8(out, cp);
                break;
            }
            default: sb_append_n(out, &c, 1); break;
        }
    }
    if (*p != '"') return 0;
    *pp = p + 1;
    return 1;
}

static void json_skip_value(const char **pp) {
    const char *p = *pp;
    json_skip_ws(&p);
    if (*p == '"') {
        p++;
        while (*p) {
            if (*p == '\\' && p[1]) { p += 2; continue; }
            if (*p == '"') { p++; break; }
            p++;
        }
    } else if (*p == '{' || *p == '[') {
        char open = *p++;
        char close = open == '{' ? '}' : ']';
        int depth = 1;
        while (*p && depth > 0) {
            if (*p == '"') {
                p++;
                while (*p) {
                    if (*p == '\\' && p[1]) { p += 2; continue; }
                    if (*p == '"') { p++; break; }
                    p++;
                }
                continue;
            }
            if (*p == open) depth++;
            else if (*p == close) depth--;
            p++;
        }
    } else {
        while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) p++;
    }
    *pp = p;
}

// Parses an array of word objects. If sink != NULL, appends text to sink and pushes words to h.
// Returns 1 on parsed array, 0 if malformed/not an array.
static int parse_words(const char **pp, SBuf *sink, HexTinyAsr *h, int record_words) {
    const char *p = *pp;
    json_skip_ws(&p);
    if (*p != '[') return 0;
    p++;
    while (*p) {
        json_skip_ws(&p);
        if (*p == ']') { p++; *pp = p; return 1; }
        if (*p == ',') { p++; continue; }
        if (*p != '{') { json_skip_value(&p); continue; }
        p++;
        SBuf word = {0};
        float start = 0.0f, end = 0.0f;
        int join = 0;
        while (*p) {
            json_skip_ws(&p);
            if (*p == '}') { p++; break; }
            if (*p == ',') { p++; continue; }
            if (*p != '"') { json_skip_value(&p); continue; }
            SBuf key = {0};
            if (!json_string(&p, &key)) { sb_free(&key); sb_free(&word); return 0; }
            json_skip_ws(&p);
            if (*p == ':') p++;
            json_skip_ws(&p);
            if (key.p && strcmp(key.p, "text") == 0 && *p == '"') {
                json_string(&p, &word);
            } else if (key.p && strcmp(key.p, "start") == 0) {
                char *ep = NULL;
                start = strtof(p, &ep);
                if (ep && ep != p) p = ep; else json_skip_value(&p);
            } else if (key.p && strcmp(key.p, "end") == 0) {
                char *ep = NULL;
                end = strtof(p, &ep);
                if (ep && ep != p) p = ep; else json_skip_value(&p);
            } else if (key.p && strcmp(key.p, "join") == 0) {
                join = (*p == 't');
                json_skip_value(&p);
            } else {
                json_skip_value(&p);
            }
            sb_free(&key);
        }
        if (word.p && word.n > 0) {
            sb_append_word(sink, word.p, word.n, join);
            if (record_words && h) push_word(h, word.p, word.n, start, end, join);
        }
        sb_free(&word);
    }
    return 0;
}

static void json_get_type(const char **pp, char *out, size_t cap) {
    const char *p = *pp;
    json_skip_ws(&p);
    if (*p != '"') return;
    SBuf t = {0};
    if (json_string(&p, &t) && t.p) {
        snprintf(out, cap, "%s", t.p);
    }
    sb_free(&t);
    *pp = p;
}

// Applies TinyASR session events JSON to h's committed/partial buffers.
static int apply_events(HexTinyAsr *h, const char *json) {
    if (!json) return 0;
    const char *p = json;
    json_skip_ws(&p);
    if (*p != '[') return 0;
    p++;
    while (*p) {
        json_skip_ws(&p);
        if (*p == ']') { p++; break; }
        if (*p == ',') { p++; continue; }
        if (*p != '{') { json_skip_value(&p); continue; }
        p++;
        char type[24] = "";
        while (*p) {
            json_skip_ws(&p);
            if (*p == '}') { p++; break; }
            if (*p == ',') { p++; continue; }
            if (*p != '"') { json_skip_value(&p); continue; }
            SBuf key = {0};
            if (!json_string(&p, &key)) { sb_free(&key); return 0; }
            json_skip_ws(&p);
            if (*p == ':') p++;
            json_skip_ws(&p);
            if (key.p && strcmp(key.p, "type") == 0 && *p == '"') {
                json_get_type(&p, type, sizeof(type));
            } else if (key.p && strcmp(key.p, "words") == 0) {
                if (strcmp(type, "replace") == 0) sb_clear(&h->committed);
                parse_words(&p, &h->committed, h, 0);
            } else if (key.p && strcmp(key.p, "open") == 0) {
                sb_clear(&h->partial);
                parse_words(&p, &h->partial, h, 0);
            } else if (key.p && strcmp(key.p, "tail") == 0) {
                parse_words(&p, &h->partial, h, 0);
            } else {
                json_skip_value(&p);
            }
            sb_free(&key);
        }
        if (strcmp(type, "commit") == 0 || strcmp(type, "replace") == 0) sb_clear(&h->partial);
    }
    return 1;
}

static void compose_display(HexTinyAsr *h) {
    sb_clear(&h->last_text);
    if (h->committed.p) sb_append_n(&h->last_text, h->committed.p, h->committed.n);
    if (h->partial.p && h->partial.n > 0) {
        if (h->last_text.n > 0) {
            char last = h->last_text.p[h->last_text.n - 1u];
            if (last != ' ' && last != '\n') sb_append_n(&h->last_text, " ", 1);
        }
        sb_append_n(&h->last_text, h->partial.p, h->partial.n);
    }
}

static int ends_ci(const char *s, const char *suffix) {
    size_t n = strlen(s), m = strlen(suffix);
    if (n < m) return 0;
    for (size_t i = 0; i < m; i++) {
        unsigned char a = (unsigned char)s[n - m + i];
        unsigned char b = (unsigned char)suffix[i];
        if (tolower(a) != tolower(b)) return 0;
    }
    return 1;
}

int hex_tinyasr_path_supported(const char *path) {
    if (!path || !path[0]) return 0;
    return ends_ci(path, ".tzf.gz") || ends_ci(path, ".tzf");
}

static int file_exists(const char *path) {
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

// Finds a bundled TinyASR auxiliary resource (VAD / tinypar) next to the executable or in resources.
static int find_resource(const char *name, char *out, size_t cap) {
    const char *env = getenv("BLOOD_HEX_TINYASR_DIR");
    if (env && env[0]) {
        snprintf(out, cap, "%s/%s", env, name);
        if (file_exists(out)) return 1;
    }
    env = getenv("BLOOD_HEX_RESOURCES");
    if (env && env[0]) {
        snprintf(out, cap, "%s/tinyasr/%s", env, name);
        if (file_exists(out)) return 1;
    }
    snprintf(out, cap, "resources/tinyasr/%s", name);
    if (file_exists(out)) return 1;
    snprintf(out, cap, "../resources/tinyasr/%s", name);
    if (file_exists(out)) return 1;
    char exe[TZ_PATH_CAP];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            const char *rels[] = {
                "/../share/blood-hex/tinyasr",
                "/../resources/tinyasr",
                "/resources/tinyasr",
                "/../share/hex/tinyasr",
            };
            for (size_t i = 0; i < sizeof(rels) / sizeof(rels[0]); i++) {
                size_t e = strlen(exe), r = strlen(rels[i]), nm = strlen(name);
                if (e + r + nm + 2u > cap) continue;
                memcpy(out, exe, e);
                memcpy(out + e, rels[i], r);
                out[e + r] = '/';
                memcpy(out + e + r + 1u, name, nm + 1u);
                if (file_exists(out)) return 1;
            }
        }
    }
    out[0] = '\0';
    return 0;
}

// Decompresses a gzip model to a private temporary file, returning its path in out.
static int decompress_gz(const char *src, char *out, size_t cap, char *err, size_t err_cap) {
    char tmpl[] = "/tmp/hex-tinyasr-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) {
        snprintf(err, err_cap, "cannot create TinyASR temp file: %s", strerror(errno));
        return 0;
    }
    gzFile in = gzopen(src, "rb");
    if (!in) {
        close(fd);
        unlink(tmpl);
        snprintf(err, err_cap, "cannot open compressed TinyASR model");
        return 0;
    }
    gzbuffer(in, 1 << 18);
    unsigned char buf[65536];
    int ok = 1;
    for (;;) {
        int n = gzread(in, buf, sizeof(buf));
        if (n < 0) {
            int zerr = 0;
            const char *zs = gzerror(in, &zerr);
            snprintf(err, err_cap, "TinyASR model decompress failed: %s", zs ? zs : "corrupt gzip");
            ok = 0;
            break;
        }
        if (n == 0) break;
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t w = write(fd, buf + off, (size_t)n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                snprintf(err, err_cap, "cannot write TinyASR temp file: %s", strerror(errno));
                ok = 0;
                break;
            }
            off += (size_t)w;
        }
        if (!ok) break;
    }
    gzclose(in);
    if (ok && fsync(fd) != 0) {
        snprintf(err, err_cap, "cannot flush TinyASR temp file");
        ok = 0;
    }
    close(fd);
    if (!ok) {
        unlink(tmpl);
        return 0;
    }
    snprintf(out, cap, "%s", tmpl);
    return 1;
}

static unsigned resolve_threads(uint64_t requested) {
    const char *env = getenv("BLOOD_HEX_TINYASR_THREADS");
    if (env && env[0]) {
        int v = atoi(env);
        if (v > 0) return (unsigned)(v > 64 ? 64 : v);
    }
    if (requested > 0) return (unsigned)(requested > 64 ? 64 : requested);
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n <= 0) n = 1;
    // TinyASR's own benchmark peaks around 4 threads; leaving headroom keeps the UI responsive.
    if (n > 4) n = 4;
    return (unsigned)n;
}

HexTinyAsr *hex_tinyasr_load(const char *path, uint64_t n_threads, uint64_t *out_caps,
                             size_t caps_cap, uint8_t *out_err, size_t err_cap) {
    char err[TZ_ERR_CAP];
    err[0] = '\0';
    char temp_asr[TZ_PATH_CAP];
    temp_asr[0] = '\0';
    const char *asr_path = path;
    if (ends_ci(path, ".tzf.gz")) {
        if (!decompress_gz(path, temp_asr, sizeof(temp_asr), err, sizeof(err))) {
            json_err((char *)out_err, err_cap, err);
            return NULL;
        }
        asr_path = temp_asr;
    }
    char vad_path[TZ_PATH_CAP];
    if (!find_resource("silero_vad.onnx", vad_path, sizeof(vad_path))) {
        // Also allow a sibling VAD beside the model (useful for local installs).
        snprintf(vad_path, sizeof(vad_path), "%s", path);
        char *slash = strrchr(vad_path, '/');
        if (slash) {
            *slash = '\0';
            size_t n = strlen(vad_path);
            snprintf(vad_path + n, sizeof(vad_path) - n, "/silero_vad.onnx");
        } else {
            snprintf(vad_path, sizeof(vad_path), "silero_vad.onnx");
        }
        if (!file_exists(vad_path)) {
            snprintf(err, sizeof(err), "TinyASR VAD model missing (resources/tinyasr/silero_vad.onnx)");
            if (temp_asr[0]) unlink(temp_asr);
            json_err((char *)out_err, err_cap, err);
            return NULL;
        }
    }
    tinyasr_models *models = tinyasr_load_file(asr_path, vad_path, err, sizeof(err));
    if (temp_asr[0]) unlink(temp_asr);
    if (!models) {
        if (!err[0]) snprintf(err, sizeof(err), "TinyASR model load failed");
        json_err((char *)out_err, err_cap, err);
        return NULL;
    }
    unsigned threads = resolve_threads(n_threads);
    tinyasr_set_threads(models, threads > 1 ? threads : 0u);
    char para_path[TZ_PATH_CAP];
    if (find_resource("tinypar.tpar", para_path, sizeof(para_path))) {
        char perr[TZ_ERR_CAP] = {0};
        (void)tinyasr_set_para_file(models, para_path, perr, sizeof(perr));
    }
    HexTinyAsr *h = (HexTinyAsr *)calloc(1, sizeof(*h));
    if (!h) {
        tinyasr_free(models);
        json_err((char *)out_err, err_cap, "out of memory");
        return NULL;
    }
    h->models = models;
    h->chunk_ms = tinyasr_chunk_ms(models);
    atomic_init(&h->aborted, false);
    if (out_caps && caps_cap >= 7u) {
        out_caps[0] = 1u; // streaming supported (live session API)
        out_caps[1] = 0u; // no language detection (English pack)
        out_caps[2] = 0u; // no fixed max audio window
        out_caps[3] = (uint64_t)tinyasr_lang_count(models);
        out_caps[4] = 0u; // no vocabulary extension
        out_caps[5] = 0u;
        out_caps[6] = 0u; // CPU SIMD
    }
    return h;
}

void hex_tinyasr_free(HexTinyAsr *h) {
    if (!h) return;
    if (h->file) tinyasr_file_free(h->file);
    if (h->session) tinyasr_session_free(h->session);
    if (h->models) tinyasr_free(h->models);
    clear_words(h);
    free(h->words);
    sb_free(&h->committed);
    sb_free(&h->partial);
    sb_free(&h->last_text);
    free(h);
}

void hex_tinyasr_set_abort(HexTinyAsr *h, int aborted) {
    if (h) atomic_store_explicit(&h->aborted, aborted != 0, memory_order_release);
}

static int is_aborted(HexTinyAsr *h) {
    return atomic_load_explicit(&h->aborted, memory_order_acquire);
}

static void pick_lang(const uint8_t *lang, size_t lang_len, char *out, size_t cap) {
    size_t n = lang ? lang_len : 0u;
    if (n > cap - 1u) n = cap - 1u;
    if (n > 0) memcpy(out, lang, n);
    out[n] = '\0';
    // The catalog model is English-only for Blood Hex; TinyASR requires exactly one language.
    if (n == 0 || strcmp(out, "auto") == 0 || strcmp(out, "en-US") == 0) snprintf(out, cap, "en");
}

static int64_t fail_text(uint64_t *meta, size_t mcap, uint8_t *out, size_t ocap, const char *msg) {
    size_t n = msg ? strlen(msg) : 0u;
    if (n > ocap) n = ocap;
    if (out && n) memcpy(out, msg, n);
    if (meta && mcap >= 1u) meta[0] = n;
    return -1;
}

static int64_t return_text(HexTinyAsr *h, uint64_t *meta, size_t mcap, uint8_t *out, size_t ocap) {
    size_t len = h->last_text.n;
    if (out && ocap > 0 && len > 0) {
        size_t cp = len < ocap ? len : ocap;
        memcpy(out, h->last_text.p, cp);
    }
    if (meta && mcap >= 1u) meta[0] = len;
    return (int64_t)len;
}

int64_t hex_tinyasr_transcribe(HexTinyAsr *h, const float *pcm, size_t n_samples,
                               const uint8_t *lang, size_t lang_len, uint32_t timed,
                               uint64_t *meta, size_t mcap, uint8_t *out, size_t ocap) {
    if (!h || !h->models || !pcm || n_samples == 0) return fail_text(meta, mcap, out, ocap, "invalid TinyASR transcribe arguments");
    (void)timed;
    if (h->file) { tinyasr_file_free(h->file); h->file = NULL; }
    clear_words(h);
    sb_clear(&h->last_text);
    char lcode[16];
    pick_lang(lang, lang_len, lcode, sizeof(lcode));
    char err[TZ_ERR_CAP];
    err[0] = '\0';
    h->file = tinyasr_file_new(h->models, lcode, 0u, err, sizeof(err));
    if (!h->file) return fail_text(meta, mcap, out, ocap, err[0] ? err : "TinyASR file init failed");
    const size_t step = 16000u;
    int aborted = 0;
    for (size_t off = 0; off < n_samples && !aborted; off += step) {
        if (is_aborted(h)) { aborted = 1; break; }
        size_t take = n_samples - off < step ? n_samples - off : step;
        tinyasr_file_push(h->file, pcm + off, take);
        const char *piece;
        while ((piece = tinyasr_file_next(h->file)) != NULL) {
            parse_words(&piece, &h->last_text, h, 1);
            if (is_aborted(h)) { aborted = 1; break; }
        }
    }
    if (!aborted) {
        tinyasr_file_finish(h->file);
        const char *piece;
        while ((piece = tinyasr_file_next(h->file)) != NULL) {
            parse_words(&piece, &h->last_text, h, 1);
            if (is_aborted(h)) { aborted = 1; break; }
        }
    }
    tinyasr_file_free(h->file);
    h->file = NULL;
    if (aborted) return -2;
    return return_text(h, meta, mcap, out, ocap);
}

uint64_t hex_tinyasr_copy_text(HexTinyAsr *h, uint8_t *out, size_t out_cap) {
    if (!h || !out || out_cap == 0 || h->last_text.n == 0) return 0;
    size_t n = h->last_text.n < out_cap ? h->last_text.n : out_cap;
    memcpy(out, h->last_text.p, n);
    return (uint64_t)n;
}

void hex_tinyasr_timing_counts(HexTinyAsr *h, int32_t *out, size_t cap) {
    if (!out || cap < 3u) return;
    out[0] = h && h->n_words > 0 ? 3 : 0; // TimestampKind::Word
    out[1] = 0;
    out[2] = h ? (int32_t)h->n_words : 0;
}

int64_t hex_tinyasr_timing_row(HexTinyAsr *h, uint32_t is_word, int32_t idx,
                               int64_t *out_ms, size_t ms_cap, uint8_t *out, size_t out_cap) {
    if (!h || !is_word || !out_ms || ms_cap < 2u || idx < 0 || (size_t)idx >= h->n_words) return -1;
    const TzWord *w = &h->words[idx];
    out_ms[0] = (int64_t)(w->start * 1000.0f);
    out_ms[1] = (int64_t)(w->end * 1000.0f);
    size_t n = w->len < out_cap ? w->len : out_cap;
    if (n && out) memcpy(out, w->text, n);
    return (int64_t)w->len;
}

int64_t hex_tinyasr_stream_begin(HexTinyAsr *h, const uint8_t *lang, size_t lang_len,
                                 uint8_t *err, size_t err_cap) {
    if (!h || !h->models) {
        json_err((char *)err, err_cap, "model not ready");
        return -(int64_t)(strlen("model not ready") + 1u);
    }
    if (h->session) { tinyasr_session_free(h->session); h->session = NULL; }
    sb_clear(&h->committed);
    sb_clear(&h->partial);
    sb_clear(&h->last_text);
    char lcode[16];
    pick_lang(lang, lang_len, lcode, sizeof(lcode));
    char terr[TZ_ERR_CAP];
    terr[0] = '\0';
    h->session = tinyasr_session_new(h->models, lcode, NULL, 0u, 0, terr, sizeof(terr));
    if (!h->session) {
        json_err((char *)err, err_cap, terr[0] ? terr : "TinyASR session init failed");
        return -(int64_t)(strlen(terr[0] ? terr : "TinyASR session init failed") + 1u);
    }
    atomic_store_explicit(&h->aborted, false, memory_order_release);
    h->session_active = 1;
    return 0;
}

int64_t hex_tinyasr_stream_feed(HexTinyAsr *h, const float *pcm, size_t n_samples,
                                uint64_t *meta, size_t mcap, uint8_t *out, size_t ocap) {
    if (!h || !h->session || !h->session_active) return fail_text(meta, mcap, out, ocap, "stream inactive");
    if (is_aborted(h)) return -2;
    size_t before = h->last_text.n;
    const char *ev = tinyasr_session_push(h->session, pcm, n_samples);
    apply_events(h, ev);
    compose_display(h);
    int changed = h->last_text.n != before || (h->last_text.p && ev && strstr(ev, "\"partial\"") != NULL)
        || (ev && (strstr(ev, "\"commit\"") != NULL || strstr(ev, "\"replace\"") != NULL));
    if (meta && mcap >= 2u) {
        meta[0] = changed ? 1u : 0u;
        meta[1] = (h->last_text.n > 0 || changed) ? 1u : 0u;
    }
    return return_text(h, meta, mcap, out, ocap);
}

int64_t hex_tinyasr_stream_finish(HexTinyAsr *h, uint64_t *meta, size_t mcap,
                                  uint8_t *out, size_t ocap) {
    if (!h || !h->session) return fail_text(meta, mcap, out, ocap, "model not ready");
    const char *ev = tinyasr_session_finish(h->session);
    apply_events(h, ev);
    if (h->committed.n > 0) {
        sb_clear(&h->last_text);
        sb_append_n(&h->last_text, h->committed.p, h->committed.n);
    } else {
        compose_display(h);
    }
    h->session_active = 0;
    if (meta && mcap >= 1u) meta[0] = h->last_text.n;
    return return_text(h, meta, mcap, out, ocap);
}

void hex_tinyasr_stream_reset(HexTinyAsr *h) {
    if (!h) return;
    if (h->session) { tinyasr_session_free(h->session); h->session = NULL; }
    h->session_active = 0;
    sb_clear(&h->committed);
    sb_clear(&h->partial);
    sb_clear(&h->last_text);
    atomic_store_explicit(&h->aborted, false, memory_order_release);
}

int hex_tinyasr_stream_is_active(HexTinyAsr *h) {
    return h && h->session && h->session_active;
}
