/* What docs/nascosto.js calls: nasc.h with plain numbers for the structs. SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include "nasc.h"

#define OUT(name) __attribute__((export_name(#name)))

__attribute__((import_module("env"), import_name("progress"))) void js_progress(double done);

static nasc_received got;

OUT(alloc) void *w_alloc(int bytes) { return calloc(1, bytes > 0 ? bytes : 1); }
OUT(release) void w_release(void *p) { free(p); }
OUT(words_set) void w_words_set(const char *name, const void *data, int bytes) { nasc_words_set(name, data, bytes); }
OUT(words_ready) int w_words_ready(void) { return nasc_words_ready(); }
OUT(pack_text) int w_pack_text(const char *t, int start_ms, uint8_t *out, int cap, char *skipped, int skipped_cap) {
  return nasc_pack_text(t, start_ms, out, cap, skipped, skipped_cap);
}
OUT(unpack_text) int w_unpack_text(const uint8_t *msg, int len, char *out, int cap) { return nasc_unpack_text(msg, len, out, cap); }
OUT(send_len) int w_send_len(int n, int len, int burst_s) { return nasc_send_len(n, len, burst_s); }
OUT(send) int w_send(const double *v, int n, const uint8_t *msg, int len, int burst_s, int prep, double *out) {
  return nasc_send(v, n, msg, len, burst_s, prep, out);
}
OUT(channel) int w_channel(double *x, int n, double snr_db, double cfo, int crystal, int fading, int level_n, unsigned seed) {
  return nasc_channel(x, n, snr_db, cfo, crystal, fading, level_n, seed);
}
OUT(receive) int w_receive(const double *x, int n) { return nasc_receive(x, n, &got, js_progress); }
OUT(got_voice_end) int w_voice_end(void) { return got.voice_end; }
OUT(voice_set) int w_voice_set(const void *file, int bytes) { return nasc_voice_set(file, bytes); }
OUT(speak) int w_speak(const double *x, int n, double df, const char *text, double *out) { return nasc_speak(x, n, df, text, out, js_progress); }
OUT(got_msg) const uint8_t *w_msg(void) { return got.msg; }
OUT(got_len) int w_len(void) { return got.msg_len; }
OUT(got_locked) int w_locked(void) { return got.locked; }
OUT(got_whole) int w_whole(void) { return got.whole; }
OUT(got_packets) int w_packets(void) { return got.packets; }
OUT(got_burst) int w_burst(void) { return got.burst_units; }
OUT(got_rereads) int w_rereads(void) { return got.rereads; }
OUT(got_df) double w_df(void) { return got.df; }
OUT(got_evidence) double w_evidence(void) { return got.evidence; }
