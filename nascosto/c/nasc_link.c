/* Both ends, whole: a voice and a message to what goes on the air, and back to the message. Port of
 * pipeline/link.py for the hiss alone. SPDX-License-Identifier: MIT */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "nasc.h"

#define SLOT NASC_SLOT

int nasc_send_len(int n, int len, int burst_s) {
  int packets = len ? (len + nasc_block_size(len) - 1) / nasc_block_size(len) : 0;
  return n + (burst_s ? SLOT + nasc_burst_len(burst_s * NASC_UNIT * packets) : 0);
}

int nasc_send(const double *voice, int n, const uint8_t *msg, int len, int burst_s, int prep, double *out) {
  int size = nasc_block_size(len), packets = len ? (len + size - 1) / size : 0, ok = -1;
  if (packets > NASC_MAX_PACKETS || burst_s < 0 || burst_s > 2) return -1;
  nasc_tables();
  /* with a burst, slot 0 starts up to a second before the voice, so that the burst can start on a whole unit after it */
  int voice_slots = burst_s ? (n + SLOT - 1) / SLOT : n / SLOT;
  int early = burst_s ? (NASC_UNIT - voice_slots % NASC_UNIT) % NASC_UNIT : 0;
  int body = burst_s ? (early + voice_slots) * SLOT : n, tail = burst_s ? burst_s * NASC_UNIT * packets : 0;
  int slots = body / SLOT + tail;
  double *x = calloc(body + 1, sizeof *x), *y = malloc(sizeof *y * (body + nasc_burst_len(tail))), *w = calloc(slots + 1, sizeof *w), peak;
  uint8_t *bits = calloc(slots + 1, NASC_COLS);
  nasc_group g[NASC_MAX_PACKETS];
  int total = body, count = 0, sent = 0;
  if (!x || !y || !w || !bits) goto out;
  nasc_lift(voice, n, x + early * SLOT);
  if (prep && nasc_prepare(x + early * SLOT, n) < 0) goto out;
  if (packets) {
    if (burst_s) count = nasc_plan_burst(slots, packets, burst_s * NASC_UNIT, g);
    else if (nasc_slot_weights(x, body, w) < 0 || (count = nasc_plan(w, slots, packets, g)) < 0) goto out;
    sent = nasc_fec_encode(msg, len, g, count, burst_s ? 2048 : 4096, slots, bits);
    if (sent < 0) goto out;
  }
  int used = 0;
  for (int i = 0; i < count; i++) if (g[i].start + g[i].span > used) used = g[i].start + g[i].span;
  memcpy(y, x, sizeof *y * body);
  if (used && nasc_add_hiss(x, y, body, bits, used < body / SLOT ? used : body / SLOT, NASC_COLS) < 0) goto out;
  if (tail) {
    if (nasc_envelope_peak(y, body, &peak) < 0) goto out;
    int m = nasc_burst(bits + (size_t)(slots - tail) * NASC_COLS, tail, NASC_COLS, slots - tail, y + body);
    if (m < 0) goto out;
    for (int i = 0; i < m; i++) y[body + i] *= peak > 1e-5 ? peak : 0.1;    /* no voice at all: the burst alone */
    total = body + m;
  }
  double top = 0, k = 1;
  for (int i = 0; i < total; i++) if (fabs(y[i]) > top) top = fabs(y[i]);
  if (prep && top > 1e-5) k = 0.85 / top;
  for (int i = early * SLOT; i < total; i++) out[i - early * SLOT] = y[i] * k;
  ok = sent == packets ? total - early * SLOT : -2;             /* -2: the message does not fit in this voice */
out:
  free(x); free(y); free(w); free(bits);
  return ok;
}

int nasc_receive(const double *pcm, int n, nasc_received *out, nasc_progress tell) {
  nasc_rx *r = nasc_rx_new();
  nasc_fec *f = malloc(sizeof *f);
  nasc_rx_info i;
  float *llr = 0, *expected = 0;
  int ok = -1;
  memset(out, 0, sizeof *out);
  if (!r || !f) goto out;
  ok = nasc_rx_read(r, pcm, n, tell);
  if (ok <= 0) goto out;
  ok = -1;
  nasc_rx_get(r, &i);
  out->df = i.df;
  out->evidence = i.evidence;
  out->burst_units = i.burst_units;
  out->voice_end = n;
  if (i.burst_units) {
    int at = i.start + (i.burst_end - i.burst_units * NASC_UNIT) * SLOT;
    if (at < n) out->voice_end = at > 0 ? at : 0;
  }
  out->locked = i.evidence >= NASC_MIN_EVIDENCE;
  if (!out->locked) { ok = 0; goto out; }
  llr = calloc((size_t)i.slots * NASC_COLS, sizeof *llr);
  expected = malloc(sizeof *expected * (size_t)i.slots * NASC_COLS);
  if (!llr || !expected) goto out;
  nasc_fec_burst(f, i.burst_end, i.burst_units);
  for (int round = 0;; round++) {
    for (int s = 0; s < i.slots; s++)
      for (int b = 0; b < NASC_BITS; b++) {                    /* in the contract's steps of 1/64 nat */
        double v = rint(i.llr[s * NASC_BITS + b] * 64);
        llr[s * NASC_COLS + b] = (float)((v > 127 ? 127 : v < -127 ? -127 : v) / 64);
      }
    int had = round ? f->n_found : -1;
    int got = round ? nasc_fec_decode_again(f, llr, i.slots, i.row) : nasc_fec_decode(f, llr, i.slots, i.row);
    if (got < 0) goto out;
    if (f->whole || round == 3 || got == had) break;
    int some = nasc_fec_expected(f, llr, i.slots, i.row, expected);
    if (some < 0) goto out;
    if (!some) break;
    if (nasc_rx_reread(r, expected, NASC_COLS) < 0) goto out;
    nasc_rx_get(r, &i);
    out->rereads++;
  }
  out->whole = f->whole;
  out->packets = f->n_found;
  for (int k = 0; k < f->n_found; k++) {
    memcpy(out->msg + out->msg_len, f->found[k].data, f->found[k].len);
    out->msg_len += f->found[k].len;
  }
  ok = f->n_found;
  if (tell) tell(1);
out:
  nasc_rx_free(r);
  free(f); free(llr); free(expected);
  return ok;
}
