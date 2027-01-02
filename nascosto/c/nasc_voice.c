/* The neural voice: received audio and its words -> clear speech. Port of c6_neural/ (features.py, place.py, voice.py)
 * and of its three networks, which are ConvNeXt blocks all through (train/nets.py, and Vocos). The weights come from
 * voice_file.py, most of them in 4 bits. SPDX-License-Identifier: MIT */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "nasc.h"

#define N_FFT 512
#define HOP 128
#define LO 8
#define HI 129
#define QUICK 24
#define FEATURES (HI - LO + QUICK)
#define MELS 100
#define MARKS 4                         /* stress 1, stress 2, long, starts a word */
#define VOCOS_FFT 1024
#define VOCOS_HOP 256
#define PANEL 8

typedef float v4 __attribute__((vector_size(16), aligned(4)));
typedef struct { int in, out; float *w, *bias; } linear;        /* w in panels of 8 outputs: [panel][in][8] */
typedef struct { int n; float eps, *gain, *bias; } norm;
typedef struct { int dim, kernel, dilation; float *dw, *dw_bias, *scale; norm n; linear a, b; } block;

static struct {
  int ready;
  struct { linear i, q, sil, fl, k, du; block enc[10], txt[4]; norm qn, kn; float *pe; } place;
  struct { linear i, fl, j, sp0, sp2, o; block enc[6], dec[8]; norm spl, nl; float *pe; } mel;
  struct { linear in, out; norm first, last; block b[8]; } vocos;
} net;

/* ------------------------------------------------------------------ the file */

typedef struct { const uint8_t *p, *end; int bad; } reader;

static float half(const uint8_t *p) {
  int h = p[0] | p[1] << 8, e = h >> 10 & 31, m = h & 1023;
  float v = e ? ldexpf((float)(1024 + m), e - 25) : ldexpf((float)m, -24);
  return h & 0x8000 ? -v : v;
}

static const uint8_t *take(reader *r, size_t n) {
  const uint8_t *p = r->p;
  if (r->bad || (size_t)(r->end - p) < n) { r->bad = 1; return 0; }
  r->p += n;
  return p;
}

static float *halves(reader *r, int n) {
  const uint8_t *p = take(r, 2 * (size_t)n);
  float *v = p ? malloc(sizeof *v * n) : 0;
  if (!v) { r->bad = 1; return 0; }
  for (int i = 0; i < n; i++) v[i] = half(p + 2 * i);
  return v;
}

/* by output, its inputs in blocks of 32: a scale and 32 numbers of 4 bits; or, when bits is 16, halves */
static linear read_linear(reader *r, int in, int out, int bits) {
  linear l = {in, out, 0, 0};
  int panels = (out + PANEL - 1) / PANEL;
  if (!(l.w = calloc((size_t)panels * in * PANEL, sizeof(float)))) { r->bad = 1; return l; }
  for (int o = 0; o < out; o++) {
    float *w = l.w + (size_t)(o / PANEL) * in * PANEL + o % PANEL;
    if (bits == 16) {
      const uint8_t *p = take(r, 2 * (size_t)in);
      if (!p) return l;
      for (int i = 0; i < in; i++) w[i * PANEL] = half(p + 2 * i);
    } else for (int at = 0; at < in; at += 32) {
      const uint8_t *p = take(r, 18);
      if (!p) return l;
      float s = half(p);
      for (int i = 0; i < 32 && at + i < in; i++) w[(at + i) * PANEL] = s * (float)((p[2 + i / 2] >> (i % 2 * 4) & 15) - 8);
    }
  }
  l.bias = halves(r, out);
  return l;
}

static norm read_norm(reader *r, int n, float eps) {
  norm x = {n, eps, halves(r, n), 0};
  x.bias = halves(r, n);
  return x;
}

static block read_block(reader *r, int dim, int kernel, int dilation, float eps) {
  block b = {.dim = dim, .kernel = kernel, .dilation = dilation};
  b.dw = halves(r, dim * kernel);
  b.dw_bias = halves(r, dim);
  b.n = read_norm(r, dim, eps);
  b.a = read_linear(r, dim, 3 * dim, 4);
  b.b = read_linear(r, 3 * dim, dim, 4);
  b.scale = halves(r, dim);
  return b;
}

int nasc_voice_set(const void *file, int bytes) {
  static const int SPREAD[10] = {1, 2, 4, 1, 2, 4, 8, 16, 1, 2};
  reader r = {file, (const uint8_t *)file + bytes, 0};
  const uint8_t *head = take(&r, 8);
  if (net.ready) return 1;
  if (!head || memcmp(head, "NASCVO\x01\x04", 8)) return -1;
  net.place.i = read_linear(&r, FEATURES, 256, 4);
  for (int k = 0; k < 10; k++) net.place.enc[k] = read_block(&r, 256, 7, SPREAD[k], 1e-5f);
  net.place.qn = read_norm(&r, 256, 1e-5f);
  net.place.q = read_linear(&r, 256, 128, 4);
  net.place.sil = read_linear(&r, 256, 1, 16);
  net.place.pe = halves(&r, 64 * 256);
  net.place.fl = read_linear(&r, 4, 256, 16);
  for (int k = 0; k < 4; k++) net.place.txt[k] = read_block(&r, 256, 5, 1, 1e-5f);
  net.place.kn = read_norm(&r, 256, 1e-5f);
  net.place.k = read_linear(&r, 256, 128, 4);
  net.place.du = read_linear(&r, 256, 1, 16);
  net.mel.i = read_linear(&r, FEATURES, 256, 4);
  for (int k = 0; k < 6; k++) net.mel.enc[k] = read_block(&r, 256, 7, SPREAD[k % 3], 1e-5f);
  net.mel.pe = halves(&r, 64 * 256);
  net.mel.fl = read_linear(&r, 6, 256, 16);
  net.mel.j = read_linear(&r, 512, 256, 4);
  for (int k = 0; k < 8; k++) net.mel.dec[k] = read_block(&r, 256, 7, SPREAD[k % 4], 1e-5f);
  net.mel.spl = read_norm(&r, 1024, 1e-5f);
  net.mel.sp0 = read_linear(&r, 1024, 256, 4);
  net.mel.sp2 = read_linear(&r, 256, 4096, 4);
  net.mel.nl = read_norm(&r, 256, 1e-5f);
  net.mel.o = read_linear(&r, 256, MELS, 4);
  net.vocos.in = read_linear(&r, 7 * MELS, 512, 16);
  net.vocos.first = read_norm(&r, 512, 1e-6f);
  for (int k = 0; k < 8; k++) net.vocos.b[k] = read_block(&r, 512, 7, 1, 1e-6f);
  net.vocos.last = read_norm(&r, 512, 1e-6f);
  net.vocos.out = read_linear(&r, 512, VOCOS_FFT + 2, 4);
  return net.ready = r.bad || r.p != r.end ? -1 : 1;
}

/* ------------------------------------------------------------------ layers: x is [n][channels] */

static void kernel(const float *x, int step, int rows, const float *w, int in, float out[4][PANEL]) {
  v4 a[4][2] = {{{0}}};
  if (rows == 4)
    for (int i = 0; i < in; i++, w += PANEL) {
      v4 w0 = *(const v4 *)w, w1 = *(const v4 *)(w + 4);
      float p = x[i], q = x[i + step], r = x[i + 2 * step], s = x[i + 3 * step];
      a[0][0] += p * w0; a[0][1] += p * w1;
      a[1][0] += q * w0; a[1][1] += q * w1;
      a[2][0] += r * w0; a[2][1] += r * w1;
      a[3][0] += s * w0; a[3][1] += s * w1;
    }
  else
    for (int k = 0; k < rows; k++) {
      const float *v = w;
      for (int i = 0; i < in; i++, v += PANEL) { a[k][0] += x[k * step + i] * *(const v4 *)v; a[k][1] += x[k * step + i] * *(const v4 *)(v + 4); }
    }
  memcpy(out, a, sizeof a);
}

static void run_linear(const linear *l, const float *x, int n, float *y) {
  float t[4][PANEL];
  for (int at = 0; at < n; at += 4) {
    int rows = n - at < 4 ? n - at : 4;
    for (int o = 0; o < l->out; o += PANEL) {
      int m = l->out - o < PANEL ? l->out - o : PANEL;
      kernel(x + (size_t)at * l->in, l->in, rows, l->w + (size_t)(o / PANEL) * l->in * PANEL, l->in, t);
      for (int k = 0; k < rows; k++) for (int j = 0; j < m; j++) y[(size_t)(at + k) * l->out + o + j] = t[k][j] + l->bias[o + j];
    }
  }
}

static void run_norm(const norm *l, float *x, int n) {
  for (int t = 0; t < n; t++, x += l->n) {
    float m = 0, v = 0;
    for (int i = 0; i < l->n; i++) m += x[i];
    m /= (float)l->n;
    for (int i = 0; i < l->n; i++) v += (x[i] - m) * (x[i] - m);
    v = 1 / sqrtf(v / (float)l->n + l->eps);
    for (int i = 0; i < l->n; i++) x[i] = (x[i] - m) * v * l->gain[i] + l->bias[i];
  }
}

/* x * (1 + erf(x / sqrt 2)) / 2, from a table of its second factor */
static void gelu(float *x, int n) {
  enum { STEPS = 256, REACH = 6 };
  static float at[2 * REACH * STEPS + 2];
  if (at[2 * REACH * STEPS] == 0)
    for (int i = 0; i < 2 * REACH * STEPS + 2; i++) at[i] = (float)(0.5 + 0.5 * erf((i / (double)STEPS - REACH) / sqrt(2)));
  for (int i = 0; i < n; i++) {
    float p = (x[i] + REACH) * STEPS;
    if (!(p > 0)) { x[i] = 0; continue; }
    if (p >= 2 * REACH * STEPS) continue;
    int k = (int)p;
    x[i] *= at[k] + (at[k + 1] - at[k]) * (p - (float)k);
  }
}

static const nasc_progress *teller;
static double told, work;
static void tell(double w) { told += w; if (teller && *teller) (*teller)(told < work ? told / work : 1); }

/* gain, offset: what is known of the talker, or null */
static int run_block(const block *b, float *h, int n, const float *gain, const float *offset) {
  enum { ROWS = 32 };
  int d = b->dim, ok = -1;
  float *y = malloc(sizeof *y * n * d), *z = malloc(sizeof *z * ROWS * 3 * d), *o = malloc(sizeof *o * ROWS * d);
  if (!y || !z || !o) goto out;
  for (int t = 0; t < n; t++) {
    float *v = y + (size_t)t * d;
    memcpy(v, b->dw_bias, sizeof *v * d);
    for (int k = 0; k < b->kernel; k++) {
      int s = t + (k - b->kernel / 2) * b->dilation;
      if (s < 0 || s >= n) continue;
      const float *x = h + (size_t)s * d, *w = b->dw + k * d;
      for (int i = 0; i < d; i++) v[i] += w[i] * x[i];
    }
  }
  run_norm(&b->n, y, n);
  if (gain) for (int t = 0; t < n; t++) for (int i = 0; i < d; i++) y[t * d + i] = y[t * d + i] * (1 + gain[i]) + offset[i];
  for (int at = 0; at < n; at += ROWS) {
    int m = n - at < ROWS ? n - at : ROWS;
    run_linear(&b->a, y + (size_t)at * d, m, z);
    gelu(z, m * 3 * d);
    run_linear(&b->b, z, m, o);
    for (int t = 0; t < m; t++) for (int i = 0; i < d; i++) h[(size_t)(at + t) * d + i] += b->scale[i] * o[t * d + i];
    tell((double)m * d * d);
  }
  ok = 1;
out:
  free(y); free(z); free(o);
  return ok;
}

/* ------------------------------------------------------------------ the audio in */

/* scipy.signal.resample_poly(x, up, down): a Kaiser-windowed (5.0) sinc of 20 * max(up, down) + 1 taps */
static double bessel0(double x) { double s = 1, t = 1; for (int k = 1; k < 40; k++) { t *= x * x / (4.0 * k * k); s += t; } return s; }
static double *resample(const double *x, int n, int up, int down, int *m) {
  int top = up > down ? up : down, half_ = 10 * top;
  double h[2 * 10 * 4 + 1], sum = 0, *y;
  for (int i = -half_; i <= half_; i++) {
    double p = (double)i / half_, t = M_PI * i / top;
    sum += h[i + half_] = (i ? sin(t) / t : 1) * bessel0(5 * sqrt(1 - p * p)) / bessel0(5);
  }
  *m = (int)(((int64_t)n * up + down - 1) / down);
  if (!(y = calloc(*m + 1, sizeof *y))) return 0;
  for (int k = 0; k < *m; k++) {
    int64_t c = (int64_t)k * down, a = (c - half_ + up - 1) / up, b = (c + half_) / up;
    if (c < half_) a = 0;
    for (int64_t i = a; i <= b && i < n; i++) y[k] += x[i] * h[c - i * up + half_];
    y[k] *= up / sum;
  }
  return y;
}

/* 16 kHz -> 12 kHz with the tuning error taken out, peak 1 */
static double *tuned(const double *pcm, int n, double df, int *m) {
  double *x = malloc(sizeof *x * n), *y = 0, top = 1e-9;
  nasc_cpx *z = 0;
  if (!x) return 0;
  memcpy(x, pcm, sizeof *x * n);
  if (df != 0) {
    if (!(z = calloc(n, sizeof *z))) goto out;
    for (int i = 0; i < n; i++) z[i].r = x[i];
    if (nasc_fft(z, n, 0) < 0) goto out;
    for (int k = 1; k < n; k++) {
      double g = 2 * k < n ? 2 : 2 * k == n ? 1 : 0;
      z[k].r *= g;
      z[k].i *= g;
    }
    if (nasc_fft(z, n, 1) < 0) goto out;
    for (int i = 0; i < n; i++) { double p = 2 * M_PI * df * i / NASC_SR; x[i] = z[i].r * cos(p) + z[i].i * sin(p); }
  }
  if (!(y = resample(x, n, 3, 4, m))) goto out;
  for (int i = 0; i < *m; i++) if (fabs(y[i]) > top) top = fabs(y[i]);
  for (int i = 0; i < *m; i++) y[i] /= top;
out:
  free(x); free(z);
  return y;
}

static void level(double *a, int n, int width, float *out) {    /* log, then mean 0 and spread 1 over everything */
  double m = 0, s = 0;
  size_t all = (size_t)n * width;
  for (size_t i = 0; i < all; i++) m += a[i];
  m = 1e-3 * m / all + 1e-9;
  for (size_t i = 0; i < all; i++) a[i] = log(a[i] + m);
  m = 0;
  for (size_t i = 0; i < all; i++) m += a[i];
  m /= all;
  for (size_t i = 0; i < all; i++) s += (a[i] - m) * (a[i] - m);
  s = sqrt(s / (all - 1));
  for (int t = 0; t < n; t++) for (int i = 0; i < width; i++) out[t * FEATURES + i] = (float)((a[t * width + i] - m) / s);
}

static float *features(const double *x, int m, int n) {
  double *fine = malloc(sizeof *fine * n * (HI - LO)), *quick = malloc(sizeof *quick * n * QUICK);
  float *out = malloc(sizeof *out * n * FEATURES);
  nasc_cpx z[N_FFT];
  int ok = fine && quick && out;
  for (int t = 0; ok && t < n; t++)
    for (int pass = 0; pass < 2; pass++) {
      for (int i = 0; i < N_FFT; i++) {
        int s = t * HOP + i - N_FFT / 2, j = i - 168;
        double w = pass ? (j >= 0 && j < 176 ? 0.5 - 0.5 * cos(2 * M_PI * j / 176) : 0) : 0.5 - 0.5 * cos(2 * M_PI * i / N_FFT);
        if (s < 0) s = -s;                                     /* reflected at both ends */
        if (s >= m) s = 2 * (m - 1) - s;
        z[i] = (nasc_cpx){w ? w * x[s] : 0, 0};
      }
      if (nasc_fft(z, N_FFT, 0) < 0) { ok = 0; break; }
      if (!pass) for (int k = LO; k < HI; k++) fine[t * (HI - LO) + k - LO] = hypot(z[k].r, z[k].i);
      else for (int b = 0; b < QUICK; b++) {
        double step = (double)(HI - 1 - LO) / (QUICK + 1), a = LO + b * step, s = 0;
        for (int k = (int)a; k <= (int)(a + 2 * step) + 1; k++) {
          double g = fmin((k - a) / step, (a + 2 * step - k) / step);
          if (g > 0) s += g * (z[k].r * z[k].r + z[k].i * z[k].i);
        }
        quick[t * QUICK + b] = sqrt(s);
      }
    }
  if (ok) { level(fine, n, HI - LO, out); level(quick, n, QUICK, out + HI - LO); }
  free(fine); free(quick);
  if (!ok) { free(out); return 0; }
  return out;
}

/* ------------------------------------------------------------------ when each phoneme is said */

typedef struct { int id; float mark[MARKS]; int from, to; } phone;

/* SottoTTS symbols -> what is really said: marks go to the phoneme they belong to */
static int phones(const uint8_t *ids, int m, phone *p) {
  float mark[MARKS] = {0};
  int n = 0;
  for (int i = 0; i < m; i++) {
    int s = ids[i];
    if (s < 10 || s >= 60) mark[3] = 1;
    else if (s == 10 || s == 11) { mark[0] = s == 10; mark[1] = s == 11; }
    else if (s == 12) { if (n) p[n - 1].mark[2] = 1; }
    else {
      p[n].id = s;
      memcpy(p[n++].mark, mark, sizeof mark);
      memset(mark, 0, sizeof mark);
    }
  }
  return n;
}

static void pause_(double *best, const double *silent, int n, double cost, int *since) {
  double top = -1e300;
  int at = 0;
  for (int t = 0; t <= n; t++) {
    double a = best[t] - silent[t] - cost;
    if (a >= top) { top = a; at = t; }
    if (top + silent[t] > best[t]) { best[t] = top + silent[t]; since[t] = at; } else since[t] = t;
  }
}

/* odds [n][k + 1], the last one silence: the best way to say them all in order (place.py) */
static int place(const float *odds, const float *len, phone *p, int k, int n) {
  enum { LONGEST = 45 };
  double *sum = calloc((size_t)(n + 1) * (k + 1), sizeof *sum), *best = malloc(sizeof *best * (n + 1)), *start = malloc(sizeof *start * (n + 1)), lengths[LONGEST];
  int *began = malloc(sizeof *began * (size_t)(k + 1) * (n + 1)), *paused = malloc(sizeof *paused * (size_t)(k + 1) * (n + 1)), ok = -1;
  if (!sum || !best || !start || !began || !paused) goto out;
#define SUM(c) (sum + (size_t)(c) * (n + 1))
  for (int c = 0; c <= k; c++)
    for (int t = 0; t < n; t++) { double o = odds[(size_t)t * (k + 1) + c]; SUM(c)[t + 1] = SUM(c)[t] + 0.1 * (o > -12 ? o : -12); }
  for (int j = 0; j < LONGEST; j++) lengths[j] = log(j + 1);
  for (int t = 0; t <= n; t++) best[t] = t ? -1e18 : 0;
  for (int c = 0; c < k; c++) {
    int *since = paused + (size_t)c * (n + 1), *from = began + (size_t)c * (n + 1);
    double cost[LONGEST];
    for (int t = 0; t <= n; t++) since[t] = t;
    if (!c || p[c].mark[3]) pause_(best, SUM(k), n, c ? 2 : 0, since);
    for (int t = 0; t <= n; t++) start[t] = best[t] - SUM(c)[t];
    for (int j = 0; j < LONGEST; j++) cost[j] = (lengths[j] - len[c]) * (lengths[j] - len[c]) / (2 * 0.35 * 0.35);
    for (int t = 0; t <= n; t++) {
      double top = -1e18;
      int at = 0;
      for (int j = 0; j < LONGEST && j < t; j++) { double v = start[t - j - 1] - cost[j]; if (v > top) { top = v; at = j; } }
      best[t] = top + SUM(c)[t];
      from[t] = t - at - 1;
    }
  }
  pause_(best, SUM(k), n, 0, paused + (size_t)k * (n + 1));
  for (int c = k - 1, end = paused[(size_t)k * (n + 1) + n]; c >= 0; c--) {
    int s = began[(size_t)c * (n + 1) + end];
    p[c].from = s > 0 ? s : 0;
    p[c].to = end;
    end = paused[(size_t)c * (n + 1) + p[c].from];
  }
  ok = 1;
out:
  free(sum); free(best); free(start); free(began); free(paused);
  return ok;
}

static int place_all(const float *audio, int n, phone *p, int k) {
  float *h = malloc(sizeof *h * n * 256), *t = malloc(sizeof *t * k * 256), *q = malloc(sizeof *q * n * 128), *v = malloc(sizeof *v * k * 128);
  float *sil = malloc(sizeof *sil * n), *len = malloc(sizeof *len * k), *odds = malloc(sizeof *odds * (size_t)n * (k + 1)), e[256];
  int ok = -1;
  if (!h || !t || !q || !v || !sil || !len || !odds) goto out;
  run_linear(&net.place.i, audio, n, h);
  for (int b = 0; b < 10; b++) if (run_block(&net.place.enc[b], h, n, 0, 0) < 0) goto out;
  run_norm(&net.place.qn, h, n);
  run_linear(&net.place.q, h, n, q);
  run_linear(&net.place.sil, h, n, sil);
  for (int c = 0; c < k; c++) {
    run_linear(&net.place.fl, p[c].mark, 1, e);
    for (int i = 0; i < 256; i++) t[c * 256 + i] = e[i] + net.place.pe[p[c].id * 256 + i];
  }
  for (int b = 0; b < 4; b++) if (run_block(&net.place.txt[b], t, k, 0, 0) < 0) goto out;
  run_norm(&net.place.kn, t, k);
  run_linear(&net.place.k, t, k, v);
  run_linear(&net.place.du, t, k, len);
  for (int s = 0; s < n; s++) {
    float *o = odds + (size_t)s * (k + 1), top;
    double sum = 0;
    for (int c = 0; c < k; c++) {
      float a = 0;
      for (int i = 0; i < 128; i++) a += q[s * 128 + i] * v[c * 128 + i];
      o[c] = a / sqrtf(128);
    }
    top = o[k] = sil[s];
    for (int c = 0; c < k; c++) if (o[c] > top) top = o[c];
    for (int c = 0; c <= k; c++) sum += exp(o[c] - top);
    for (int c = 0; c <= k; c++) o[c] -= top + (float)log(sum);
  }
  ok = place(odds, len, p, k, n);
out:
  free(h); free(t); free(q); free(v); free(sil); free(len); free(odds);
  return ok;
}

/* ------------------------------------------------------------------ the clean spectrum, and its sound */

static float *clean(const float *audio, int n, const phone *p, int k) {
  enum { D = 256, SILENCE = 2, UNKNOWN = 1 };
  int *id = malloc(sizeof *id * n), ok = 0, heard = 0;
  float *flag = calloc((size_t)n * 6, sizeof *flag), *h = malloc(sizeof *h * n * D), *z = malloc(sizeof *z * n * D), *both = calloc((size_t)n * 2 * D, sizeof *both);
  float *mel = malloc(sizeof *mel * n * MELS), talker[4 * D], mid[D], film[16 * D];
  double mean[2 * D] = {0}, spread[2 * D] = {0};
  if (!id || !flag || !h || !z || !both || !mel) goto out;
  for (int t = 0; t < n; t++) id[t] = k ? SILENCE : UNKNOWN;
  for (int c = 0; c < k; c++) {
    int a = p[c].from, b = p[c].to > a ? p[c].to : a + 1;
    if (b > n) b = n;
    for (int t = a; t < b; t++) {
      id[t] = p[c].id;
      memcpy(flag + t * 6, p[c].mark, sizeof p[c].mark);
      flag[t * 6 + 4] = ((float)(t - a) + 0.5f) / (float)(b - a);
      flag[t * 6 + 5] = b - a < 40 ? (float)(b - a) / 20 : 2;
    }
  }
  run_linear(&net.mel.i, audio, n, h);
  for (int b = 0; b < 6; b++) if (run_block(&net.mel.enc[b], h, n, 0, 0) < 0) goto out;
  run_linear(&net.mel.fl, flag, n, z);
  for (int t = 0; t < n; t++) {
    memcpy(both + t * 2 * D, h + t * D, sizeof *h * D);
    for (int i = 0; i < D; i++) both[t * 2 * D + D + i] = z[t * D + i] + net.mel.pe[id[t] * D + i];
  }
  run_linear(&net.mel.j, both, n, z);
  for (int t = 0; t < n; t++) memcpy(both + t * 2 * D + D, z + t * D, sizeof *z * D);
  for (int t = 0; t < n; t++) if (id[t] > 9 || id[t] == 1) { heard++; for (int i = 0; i < 2 * D; i++) mean[i] += both[t * 2 * D + i]; }
  if (!heard) heard = 1;
  for (int i = 0; i < 2 * D; i++) mean[i] /= heard;
  for (int t = 0; t < n; t++) if (id[t] > 9 || id[t] == 1) for (int i = 0; i < 2 * D; i++) { double d = both[t * 2 * D + i] - mean[i]; spread[i] += d * d; }
  for (int i = 0; i < 2 * D; i++) { talker[i] = (float)mean[i]; talker[2 * D + i] = (float)sqrt(spread[i] / heard + 1e-5); }
  run_norm(&net.mel.spl, talker, 1);
  run_linear(&net.mel.sp0, talker, 1, mid);
  gelu(mid, D);
  run_linear(&net.mel.sp2, mid, 1, film);
  for (int b = 0; b < 8; b++) if (run_block(&net.mel.dec[b], z, n, film + 2 * b * D, film + (2 * b + 1) * D) < 0) goto out;
  run_norm(&net.mel.nl, z, n);
  run_linear(&net.mel.o, z, n, mel);
  ok = 1;
out:
  free(id); free(flag); free(h); free(z); free(both);
  if (!ok) { free(mel); return 0; }
  return mel;
}

static double *sound(const float *mel, int n, int *len) {       /* at 24 kHz; frame k is centred on sample 256 k */
  enum { D = 512, BINS = VOCOS_FFT / 2 + 1 };
  float *near = calloc((size_t)n * 7 * MELS, sizeof *near), *h = malloc(sizeof *h * n * D), *s = malloc(sizeof *s * n * 2 * BINS);
  double *y = 0, *w = 0;
  nasc_cpx z[VOCOS_FFT];
  int all = VOCOS_FFT + VOCOS_HOP * (n - 1), ok = 0;
  if (!near || !h || !s) goto out;
  for (int t = 0; t < n; t++)
    for (int k = 0; k < 7; k++) {
      int f = t + k - 3;
      if (f >= 0 && f < n) memcpy(near + (t * 7 + k) * MELS, mel + f * MELS, sizeof *mel * MELS);
    }
  run_linear(&net.vocos.in, near, n, h);
  run_norm(&net.vocos.first, h, n);
  for (int b = 0; b < 8; b++) if (run_block(&net.vocos.b[b], h, n, 0, 0) < 0) goto out;
  run_norm(&net.vocos.last, h, n);
  run_linear(&net.vocos.out, h, n, s);
  y = calloc(all, sizeof *y);
  w = calloc(all, sizeof *w);
  if (!y || !w) goto out;
  for (int t = 0; t < n; t++) {
    const float *a = s + (size_t)t * 2 * BINS, *b = a + BINS;
    for (int k = 0; k < BINS; k++) {
      double size = exp(a[k] < 4.6051702f ? a[k] : 4.6051702), im = k && k < BINS - 1 ? size * sin(b[k]) : 0;
      z[k] = (nasc_cpx){size * cos(b[k]), im};
      if (k && k < BINS - 1) z[VOCOS_FFT - k] = (nasc_cpx){z[k].r, -im};
    }
    if (nasc_fft(z, VOCOS_FFT, 1) < 0) goto out;
    for (int i = 0; i < VOCOS_FFT; i++) {
      double g = 0.5 - 0.5 * cos(2 * M_PI * i / VOCOS_FFT);
      y[t * VOCOS_HOP + i] += z[i].r * g;
      w[t * VOCOS_HOP + i] += g * g;
    }
  }
  *len = all - VOCOS_FFT;
  for (int i = 0; i < *len; i++) y[i] = y[i + VOCOS_FFT / 2] / fmax(w[i + VOCOS_FFT / 2], 1e-8);
  ok = 1;
out:
  free(near); free(h); free(s); free(w);
  if (!ok) { free(y); return 0; }
  return y;
}

int nasc_speak_sounds(const double *pcm, int n, double df, const uint8_t *ids, int n_ids, double *out, nasc_progress say) {
  phone *p = calloc((size_t)(n_ids > 0 ? n_ids : 0) + 1, sizeof *p);
  double *x = 0, *y = 0, *z = 0, top = 1e-3;
  float *audio = 0, *mel = 0;
  int ok = -1, m = 0, len = 0, k;
  if (!p || net.ready != 1 || n < NASC_SR / 4) goto out;
  k = phones(ids, n_ids, p);
  if (!(x = tuned(pcm, n, df, &m))) goto out;
  int frames = 1 + m / HOP;
  teller = &say;
  told = 0;
  work = 65536.0 * (24.0 * frames + 4.0 * k) + 8.0 * 512 * 512 * frames;
  if (!(audio = features(x, m, frames))) goto out;
  if (k && place_all(audio, frames, p, k) < 0) goto out;
  if (!(mel = clean(audio, frames, p, k)) || !(y = sound(mel, frames, &len)) || !(z = resample(y, len, 2, 3, &m))) goto out;
  for (int i = 0; i < n; i++) { out[i] = i < m ? z[i] : 0; if (fabs(out[i]) > top) top = fabs(out[i]); }
  for (int i = 0; i < n; i++) out[i] *= 0.6 / top;
  ok = k;
out:
  teller = 0;
  free(p); free(x); free(y); free(z); free(audio); free(mel);
  return ok;
}

int nasc_speak(const double *pcm, int n, double df, const char *text, double *out, nasc_progress say) {
  int cap = 64 + 64 * (int)strlen(text), m;
  uint8_t *ids = malloc(cap);
  m = ids ? nasc_text_sounds(text, ids, cap) : -1;
  if (m >= 0) m = nasc_speak_sounds(pcm, n, df, ids, m, out, say);
  free(ids);
  return m;
}
