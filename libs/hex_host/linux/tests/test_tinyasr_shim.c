// ASan/UBSan unit tests for libs/hex_host/tinyasr_shim.c using stubbed tinyasr.h symbols.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "tinyasr_shim.h"

static uint32_t g_last_threads = 999u;
static char g_last_lang[32] = "";
static const char *g_next_push = "[]";
static const char *g_next_finish = "[]";
static const char *g_next_file_pieces[4] = { NULL };
static size_t g_next_file_idx = 0;
static const char *g_session_err = NULL;

struct tinyasr_models { int dummy; };
struct tinyasr_session { int dummy; };
struct tinyasr_file { int dummy; };

static struct tinyasr_models g_m;
static struct tinyasr_session g_s;
static struct tinyasr_file g_f;

struct tinyasr_models *tinyasr_load_file(const char *a, const char *v, char *err, size_t elen) {
    (void)v; (void)err; (void)elen;
    struct stat st;
    if (!a || stat(a, &st) != 0) {
        if (err && elen) snprintf(err, elen, "missing asr file");
        return NULL;
    }
    return &g_m;
}
int tinyasr_set_para_file(struct tinyasr_models *m, const char *p, char *err, size_t elen) {
    (void)m; (void)p; (void)err; (void)elen;
    return 1;
}
void tinyasr_free(struct tinyasr_models *m) { (void)m; }
uint32_t tinyasr_chunk_ms(const struct tinyasr_models *m) { (void)m; return 320u; }
uint32_t tinyasr_lang_count(const struct tinyasr_models *m) { (void)m; return 3u; }
void tinyasr_set_threads(struct tinyasr_models *m, uint32_t t) { (void)m; g_last_threads = t; }

struct tinyasr_session *tinyasr_session_new(const struct tinyasr_models *m, const char *lang,
                                            double (*clock)(void), uint32_t beam, int low_cpu,
                                            char *err, size_t elen) {
    (void)m; (void)clock; (void)beam; (void)low_cpu;
    snprintf(g_last_lang, sizeof(g_last_lang), "%s", lang ? lang : "");
    if (g_session_err) {
        if (err && elen) snprintf(err, elen, "%s", g_session_err);
        return NULL;
    }
    return &g_s;
}
const char *tinyasr_session_push(struct tinyasr_session *s, const float *pcm, size_t n) {
    (void)s; (void)pcm; (void)n;
    return g_next_push;
}
const char *tinyasr_session_finish(struct tinyasr_session *s) {
    (void)s;
    return g_next_finish;
}
void tinyasr_session_free(struct tinyasr_session *s) { (void)s; }

struct tinyasr_file *tinyasr_file_new(const struct tinyasr_models *m, const char *lang, uint32_t beam,
                                      char *err, size_t elen) {
    (void)m; (void)beam; (void)err; (void)elen;
    snprintf(g_last_lang, sizeof(g_last_lang), "%s", lang ? lang : "");
    g_next_file_idx = 0;
    return &g_f;
}
void tinyasr_file_push(struct tinyasr_file *f, const float *pcm, size_t n) { (void)f; (void)pcm; (void)n; }
void tinyasr_file_finish(struct tinyasr_file *f) { (void)f; }
const char *tinyasr_file_next(struct tinyasr_file *f) {
    (void)f;
    if (g_next_file_idx >= 4 || !g_next_file_pieces[g_next_file_idx]) return NULL;
    return g_next_file_pieces[g_next_file_idx++];
}
void tinyasr_file_free(struct tinyasr_file *f) { (void)f; }

static void make_temp_file(char *path, size_t cap, const char *dir, const char *name,
                           const void *data, size_t len) {
    int n = snprintf(path, cap, "%s/%s", dir, name);
    assert(n > 0 && (size_t)n < cap);
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    if (len > 0) assert(fwrite(data, 1, len, fp) == len);
    fclose(fp);
}

int main(void) {
    char tmp_tmpl[] = "/tmp/bh-tz-test-XXXXXX";
    char *dir = mkdtemp(tmp_tmpl);
    assert(dir != NULL);

    char vad_path[512], raw_en_path[512], raw_custom_path[512], gz_path[512], bad_gz_path[512];
    make_temp_file(vad_path, sizeof(vad_path), dir, "silero_vad.onnx", "VAD", 3);
    make_temp_file(raw_en_path, sizeof(raw_en_path), dir, "en-ru-uk.tzf", "TZF7", 4);
    make_temp_file(raw_custom_path, sizeof(raw_custom_path), dir, "custom.tzf", "TZF7", 4);
    int gn = snprintf(gz_path, sizeof(gz_path), "%s/en-ru-uk.tzf.gz", dir);
    assert(gn > 0 && (size_t)gn < sizeof(gz_path));
    gzFile gf = gzopen(gz_path, "wb");
    assert(gf != NULL && gzwrite(gf, "TZF7payload", 11) == 11 && gzclose(gf) == Z_OK);
    // Truncated gzip must fail cleanly and leave no temp file behind.
    unsigned char bad_gz[18] = { 0x1f, 0x8b, 0x08, 0x00, 0, 0, 0, 0, 0, 0x03, 0x0b, 0x89, 0x72, 0x33, 0x07, 0x00, 0, 0 };
    make_temp_file(bad_gz_path, sizeof(bad_gz_path), dir, "bad.tzf.gz", bad_gz, sizeof(bad_gz));

    assert(setenv("BLOOD_HEX_TINYASR_DIR", dir, 1) == 0);
    assert(setenv("TMPDIR", dir, 1) == 0);
    assert(unsetenv("BLOOD_HEX_TINYASR_THREADS") == 0);

    uint64_t caps[7] = {0};
    uint8_t err[512] = {0};
    assert(hex_tinyasr_load(bad_gz_path, 0, caps, 7, err, sizeof(err)) == NULL);
    assert(err[0] != '\0');

    // Gzip load succeeds and respects default <= 4 threads when requested == 0.
    HexTinyAsr *h = hex_tinyasr_load(gz_path, 0, caps, 7, err, sizeof(err));
    assert(h != NULL);
    assert(caps[0] == 1u && caps[1] == 0u && caps[3] == 3u && caps[6] == 0u);
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    uint32_t expect_t = ncpu > 4 ? 4u : (ncpu > 1 ? (uint32_t)ncpu : 0u);
    assert(g_last_threads == expect_t);

    // Explicit thread override works.
    HexTinyAsr *hc = hex_tinyasr_load(raw_custom_path, 6, caps, 7, err, sizeof(err));
    assert(hc != NULL && g_last_threads == 6u);

    // pick_lang forces en-ru-uk.tzf* to "en", while custom .tzf keeps explicit non-English hints.
    assert(hex_tinyasr_stream_begin(h, (const uint8_t *)"ru", 2, err, sizeof(err)) == 0);
    assert(strcmp(g_last_lang, "en") == 0);
    assert(hex_tinyasr_stream_begin(hc, (const uint8_t *)"ru", 2, err, sizeof(err)) == 0);
    assert(strcmp(g_last_lang, "ru") == 0);
    assert(hex_tinyasr_stream_begin(hc, (const uint8_t *)"en-GB", 5, err, sizeof(err)) == 0);
    assert(strcmp(g_last_lang, "en") == 0);
    hex_tinyasr_free(hc);

    // stream_begin clamps error length strictly within err_cap.
    char long_err[200];
    memset(long_err, 'E', sizeof(long_err) - 1);
    long_err[sizeof(long_err) - 1] = '\0';
    g_session_err = long_err;
    uint8_t small_err[16] = {0};
    int64_t rc = hex_tinyasr_stream_begin(h, (const uint8_t *)"en", 2, small_err, sizeof(small_err));
    assert(rc == -16 && strlen((const char *)small_err) == 15u);
    g_session_err = NULL;

    // stream_feed preserves meta[0] == result_changed (0/1) and handles empty/eou/partial/commit/replace.
    assert(hex_tinyasr_stream_begin(h, (const uint8_t *)"en", 2, err, sizeof(err)) == 0);
    uint64_t meta[2] = {99, 99};
    uint8_t out[1024] = {0};
    float pcm[160] = {0};

    g_next_push = "[{\"type\":\"partial\",\"open\":[{\"text\":\"Hello\",\"start\":0.1,\"end\":0.3}],\"tail\":[{\"text\":\"wor\",\"start\":0.3,\"end\":0.4}]}]";
    rc = hex_tinyasr_stream_feed(h, pcm, 160, meta, 2, out, sizeof(out));
    assert(rc == 9 && meta[0] == 1u && meta[1] == 1u && memcmp(out, "Hello wor", 9) == 0);

    // EOU-only event after non-empty text must NOT report result_changed == 1.
    g_next_push = "[{\"type\":\"eou\",\"at\":1.0,\"p\":0.9}]";
    rc = hex_tinyasr_stream_feed(h, pcm, 160, meta, 2, out, sizeof(out));
    assert(rc == 9 && meta[0] == 0u && meta[1] == 1u);

    // Empty event array must NOT report result_changed == 1.
    g_next_push = "[]";
    rc = hex_tinyasr_stream_feed(h, pcm, 160, meta, 2, out, sizeof(out));
    assert(rc == 9 && meta[0] == 0u && meta[1] == 1u);

    // Clearing partial to empty MUST report result_changed == 1.
    g_next_push = "[{\"type\":\"partial\",\"open\":[],\"tail\":[]}]";
    rc = hex_tinyasr_stream_feed(h, pcm, 160, meta, 2, out, sizeof(out));
    assert(rc == 0 && meta[0] == 1u && meta[1] == 1u);

    // Key-order independence: tail before open, words before type=replace.
    g_next_push = "[{\"type\":\"partial\",\"tail\":[{\"text\":\"TAIL\",\"start\":0.2,\"end\":0.3}],\"open\":[{\"text\":\"OPEN\",\"start\":0.1,\"end\":0.2}]}]";
    rc = hex_tinyasr_stream_feed(h, pcm, 160, meta, 2, out, sizeof(out));
    assert(rc == 9 && meta[0] == 1u && memcmp(out, "OPEN TAIL", 9) == 0);

    g_next_push = "[{\"type\":\"commit\",\"words\":[{\"text\":\"OLD\",\"start\":0.1,\"end\":0.2}]}]";
    rc = hex_tinyasr_stream_feed(h, pcm, 160, meta, 2, out, sizeof(out));
    assert(rc == 3 && meta[0] == 1u && memcmp(out, "OLD", 3) == 0);

    // join:true across commit/partial boundary.
    g_next_push = "[{\"type\":\"partial\",\"open\":[{\"text\":\",\",\"start\":0.2,\"end\":0.25,\"join\":true}],\"tail\":[]}]";
    rc = hex_tinyasr_stream_feed(h, pcm, 160, meta, 2, out, sizeof(out));
    assert(rc == 4 && meta[0] == 1u && memcmp(out, "OLD,", 4) == 0);

    // Malformed JSON (non-string type, non-array words, unclosed array, \u0000) must terminate cleanly.
    g_next_push = "[{\"type\":123,\"words\":false},{\"type\":\"partial\",\"open\":\"bad\"},{\"type\":\"commit\",\"words\":[{\"text\":\"a\\u0000b\"}]}";
    rc = hex_tinyasr_stream_feed(h, pcm, 160, meta, 2, out, sizeof(out));
    assert(rc >= 0);

    g_next_finish = "[{\"words\":[{\"text\":\"NEW\",\"start\":0.1,\"end\":0.2},{\"text\":\"\\n\\n\",\"start\":0.2,\"end\":0.2,\"join\":true},{\"text\":\"Next\",\"start\":0.3,\"end\":0.4,\"join\":true}],\"type\":\"replace\"}]";
    rc = hex_tinyasr_stream_finish(h, meta, 2, out, sizeof(out));
    assert(rc == 9 && memcmp(out, "NEW\n\nNext", 9) == 0);

    // Abort in stream_feed writes error text and meta[0]/meta[1] instead of raw -2.
    assert(hex_tinyasr_stream_begin(h, (const uint8_t *)"en", 2, err, sizeof(err)) == 0);
    hex_tinyasr_set_abort(h, 1);
    meta[0] = 12345;
    meta[1] = 67890;
    rc = hex_tinyasr_stream_feed(h, pcm, 160, meta, 2, out, sizeof(out));
    assert(rc == -1 && meta[0] == 7u && meta[1] == 0u && memcmp(out, "aborted", 7) == 0);

    // Offline transcribe rounds word timings instead of truncating.
    hex_tinyasr_set_abort(h, 0);
    g_next_file_pieces[0] = "[{\"text\":\"Hi\",\"start\":0.1239,\"end\":0.4566}]";
    g_next_file_pieces[1] = NULL;
    rc = hex_tinyasr_transcribe(h, pcm, 160, (const uint8_t *)"en", 2, 1, meta, 2, out, sizeof(out));
    assert(rc == 2 && memcmp(out, "Hi", 2) == 0);
    int32_t counts[3] = {0};
    hex_tinyasr_timing_counts(h, counts, 3);
    assert(counts[0] == 3 && counts[2] == 1);
    int64_t ms[2] = {0};
    assert(hex_tinyasr_timing_row(h, 1, 0, ms, 2, out, sizeof(out)) == 2);
    assert(ms[0] == 124 && ms[1] == 457);

    hex_tinyasr_free(h);
    unlink(bad_gz_path);
    unlink(gz_path);
    unlink(raw_custom_path);
    unlink(raw_en_path);
    unlink(vad_path);
    rmdir(dir);
    printf("test_tinyasr_shim: ok\n");
    return 0;
}
