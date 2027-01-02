/* A short-wave SSB channel to practise on: crystal filters at both ends, two-path fading, tuning error and noise.
 * The same recipe as c4_channel, with its own random numbers. SPDX-License-Identifier: MIT */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "nasc.h"

static uint32_t next(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }
static double uniform(uint32_t *s) { return (next(s) + 0.5) / 4294967296.0; }
static void normal2(uint32_t *s, double *a, double *b) {
  double r = sqrt(-2 * log(uniform(s))), p = 2 * M_PI * uniform(s);
  *a = r * cos(p);
  *b = r * sin(p);
}

static nasc_cpx mul(nasc_cpx a, nasc_cpx b) { return (nasc_cpx){a.r * b.r - a.i * b.i, a.r * b.i + a.i * b.r}; }
static nasc_cpx over(nasc_cpx a, nasc_cpx b) {
  double d = b.r * b.r + b.i * b.i;
  return (nasc_cpx){(a.r * b.r + a.i * b.i) / d, (a.i * b.r - a.r * b.i) / d};
}

/* The crystal filter at f Hz: an 8-pole Chebyshev low-pass (1 dB ripple, 1200 Hz) round 1500 Hz, bilinear, its usual
 * delay of 17 samples taken out (c4_channel/filters.py ssb_crystal8) */
static nasc_cpx crystal(double f) {
  double w = 2 * M_PI * (f - 1500) / NASC_SR, warp = tan(M_PI * 1200 / NASC_SR);
  double eps = sqrt(pow(10, 0.1) - 1), mu = asinh(1 / eps) / 8, t = tan(w / 2) / warp;
  nasc_cpx h = {1 / sqrt(1 + eps * eps), 0}, turn;
  for (int k = 0; k < 8; k++) {
    double th = M_PI * (2 * k + 1) / 16;
    nasc_cpx p = {-sinh(mu) * sin(th), cosh(mu) * cos(th)}, a = {-p.r, -p.i}, b = {-p.r, t - p.i};
    h = mul(h, over(a, b));
  }
  turn = (nasc_cpx){cos(2 * M_PI * f / NASC_SR * 17), sin(2 * M_PI * f / NASC_SR * 17)};
  return mul(h, turn);
}

static double band_power(const nasc_cpx *s, int m, int n) {     /* of a real signal, from its spectrum */
  double p = 0;
  for (int k = 0; k <= m / 2; k++) {
    double f = k * (double)NASC_SR / m;
    if (f >= 300 && f <= 2700) p += 2 * (s[k].r * s[k].r + s[k].i * s[k].i);
  }
  return p / m / n;
}

int nasc_channel(double *x, int n, double snr_db, double cfo_hz, int use_filter, int fading, int level_n, uint32_t seed) {
  static const double delay_ms[] = {0, 0.5, 1, 2}, spread[] = {0, 0.1, 0.5, 1};
  enum { PATHS = 2, WAVES = 32 };
  int m = 1, ok = -1;
  uint32_t r = seed * 2654435761u ^ 0x6E617363;
  if (!r) r = 1;
  for (int i = 0; i < 8; i++) next(&r);
  while (m < n + 4096) m *= 2;
  if (level_n <= 0 || level_n > n) level_n = n;
  if (fading < 0 || fading > 3) return -1;
  nasc_cpx *s = calloc(m, sizeof *s), *late = calloc(m, sizeof *late), *e = calloc(m, sizeof *e);
  if (!s || !late || !e) goto out;
  for (int i = 0; i < n; i++) s[i].r = x[i];
  for (int i = 0; i < level_n; i++) e[i].r = x[i];
  if (nasc_fft(s, m, 0) < 0 || nasc_fft(e, m, 0) < 0) goto out;
  for (int k = 0; k < m; k++) {
    double f = k * (double)NASC_SR / m, d = -2 * M_PI * f * delay_ms[fading] / 1000;
    if (k > m / 2) { s[k] = late[k] = e[k] = (nasc_cpx){0, 0}; continue; }
    nasc_cpx h = use_filter ? crystal(f) : (nasc_cpx){1, 0};
    s[k] = mul(s[k], h);
    e[k] = mul(e[k], h);
    s[k].r *= 2;
    s[k].i *= 2;
    late[k] = mul(s[k], (nasc_cpx){cos(d), sin(d)});
  }
  double noise = sqrt(band_power(e, m, level_n) / pow(10, snr_db / 10) * (NASC_SR / 2) / 2400), turn = 2 * M_PI * uniform(&r);
  if (nasc_fft(s, m, 1) < 0 || (fading && nasc_fft(late, m, 1) < 0)) goto out;
  double hz[PATHS][WAVES], ph[PATHS][WAVES];
  for (int p = 0; p < PATHS; p++)
    for (int k = 0; k < WAVES; k++) { double a, b; normal2(&r, &a, &b); hz[p][k] = a * spread[fading] / 2; ph[p][k] = 2 * M_PI * uniform(&r); }
  nasc_cpx g[PATHS] = {{1, 0}, {0, 0}}, to[PATHS] = {{1, 0}, {0, 0}};
  for (int i = 0; i < n; i++) {
    nasc_cpx v = s[i];
    double a, b, t = i / (double)NASC_SR;
    if (fading) {
      int u = i % 160;
      if (!u)
        for (int p = 0; p < PATHS; p++)
          for (int end = i ? 1 : 0; end < 2; end++) {           /* the paths' strengths, every 10 ms */
            double at = t + 0.01 * end;
            g[p] = to[p];
            to[p] = (nasc_cpx){0, 0};
            for (int k = 0; k < WAVES; k++) { double q = 2 * M_PI * hz[p][k] * at + ph[p][k]; to[p].r += cos(q) / 8; to[p].i += sin(q) / 8; }
          }
      nasc_cpx h[PATHS];
      for (int p = 0; p < PATHS; p++) h[p] = (nasc_cpx){g[p].r + (to[p].r - g[p].r) * u / 160, g[p].i + (to[p].i - g[p].i) * u / 160};
      nasc_cpx one = mul(v, h[0]), two = mul(late[i], h[1]);
      v = (nasc_cpx){one.r + two.r, one.i + two.i};
    }
    double q = 2 * M_PI * cfo_hz * t + (cfo_hz != 0 ? turn : 0);
    normal2(&r, &a, &b);
    x[i] = v.r * cos(q) - v.i * sin(q) + (snr_db < 100 ? noise * a : 0);
  }
  if (use_filter) {                                             /* the receiver's own */
    memset(s, 0, sizeof *s * m);
    for (int i = 0; i < n; i++) s[i].r = x[i];
    if (nasc_fft(s, m, 0) < 0) goto out;
    for (int k = 0; k < m; k++) {
      nasc_cpx h = k > m / 2 ? (nasc_cpx){0, 0} : crystal(k * (double)NASC_SR / m);
      s[k] = mul(s[k], h);
    }
    if (nasc_fft(s, m, 1) < 0) goto out;
    for (int i = 0; i < n; i++) x[i] = 2 * s[i].r;
  }
  ok = 1;
out:
  free(s); free(late); free(e);
  return ok;
}
