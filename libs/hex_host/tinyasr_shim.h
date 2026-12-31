// Thin C11 bridge from hex_host's ASR shim to the original Rust TinyASR C API.
// Linux only for this integration: CPU SIMD, no GPU allocation, no subprocess.
#ifndef HEX_TINYASR_SHIM_H
#define HEX_TINYASR_SHIM_H

#include <stddef.h>
#include <stdint.h>

typedef struct HexTinyAsr HexTinyAsr;

int hex_tinyasr_path_supported(const char *path);
HexTinyAsr *hex_tinyasr_load(const char *path, uint64_t n_threads, uint64_t *out_caps,
                             size_t caps_cap, uint8_t *out_err, size_t err_cap);
void hex_tinyasr_free(HexTinyAsr *h);
void hex_tinyasr_set_abort(HexTinyAsr *h, int aborted);

int64_t hex_tinyasr_transcribe(HexTinyAsr *h, const float *pcm, size_t n_samples,
                               const uint8_t *lang, size_t lang_len, uint32_t timed,
                               uint64_t *out_meta, size_t meta_cap,
                               uint8_t *out, size_t out_cap);
uint64_t hex_tinyasr_copy_text(HexTinyAsr *h, uint8_t *out, size_t out_cap);
void hex_tinyasr_timing_counts(HexTinyAsr *h, int32_t *out, size_t cap);
int64_t hex_tinyasr_timing_row(HexTinyAsr *h, uint32_t is_word, int32_t idx,
                               int64_t *out_ms, size_t ms_cap,
                               uint8_t *out, size_t out_cap);

int64_t hex_tinyasr_stream_begin(HexTinyAsr *h, const uint8_t *lang, size_t lang_len,
                                 uint8_t *out_err, size_t err_cap);
int64_t hex_tinyasr_stream_feed(HexTinyAsr *h, const float *pcm, size_t n_samples,
                                uint64_t *out_meta, size_t meta_cap,
                                uint8_t *out, size_t out_cap);
int64_t hex_tinyasr_stream_finish(HexTinyAsr *h, uint64_t *out_meta, size_t meta_cap,
                                  uint8_t *out, size_t out_cap);
void hex_tinyasr_stream_reset(HexTinyAsr *h);
int hex_tinyasr_stream_is_active(HexTinyAsr *h);

#endif
