/* C3 and the sender's audio: the hiss under the voice, the burst after it, the treble lift and the compressor.
 * Port of c3_wm_tx/hiss.py and lift.py, pipeline/voice_prep.py and c2_fec/hiss_fec.py's slot_weights(), on whole
 * clips. SPDX-License-Identifier: MIT */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "nasc.h"

#define SLOT NASC_SLOT
#define T NASC_TONES
#define RAMP 256
#define SYMBOL (SLOT + RAMP)
#define MS 16
#define SR NASC_SR
#define FIRST_TONE 11

double nasc_window[SYMBOL], nasc_under_speech[T], nasc_band[321];
int nasc_start[T];
uint8_t nasc_turns[NASC_PERIOD][T], nasc_known[NASC_PERIOD][T];

static double sinc(double x) { return x == 0 ? 1 : sin(M_PI * x) / (M_PI * x); }
static double clip(double x, double lo, double hi) { return x < lo ? lo : x > hi ? hi : x; }
static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }

void nasc_tables(void) {
  uint32_t v = 0x4E415343;
  for (int i = 0; i < RAMP; i++) nasc_window[i] = nasc_window[SYMBOL - 1 - i] = sin(M_PI / 2 * (i + 0.5) / RAMP);
  for (int i = RAMP; i < SLOT; i++) nasc_window[i] = 1;
  for (int i = 0; i < T; i++) {
    double f = (FIRST_TONE + i) * (double)SR / SLOT;
    nasc_start[i] = 316 * i % SLOT;
    nasc_under_speech[i] = pow(10, -30.0 / 20 * clip((1300 - f) / 300, 0, 1));
  }
  for (int j = 0; j < NASC_PERIOD; j++)
    for (int i = 0; i < T; i++) {
      v ^= v << 13; v ^= v >> 17; v ^= v << 5;
      nasc_turns[j][i] = v >> 30;
      nasc_known[j][i] = (i + 2 * j) % 5 == 0;
    }
  for (int i = 0; i < 321; i++) {
    double k = i - 160, hi = 2 * 2700.0 / SR, lo = 2 * 300.0 / SR;
    nasc_band[i] = (sinc(hi * k) * hi - sinc(lo * k) * lo) * (0.54 - 0.46 * cos(2 * M_PI * i / 320));
  }
}

/* ------------------------------------------------------------------ small filters, one value a millisecond */

/* np.hanning(n + 2)[1:-1], adding up to 1 */
static void hann(int n, double *w) {
  double s = 0;
  for (int i = 0; i < n; i++) s += w[i] = 0.5 - 0.5 * cos(2 * M_PI * (i + 1) / (n + 1));
  for (int i = 0; i < n; i++) w[i] /= s;
}

/* _smooth(): a Hann average over n | 1 values, the ends held */
static int smooth(const double *v, int len, int n, double *out) {
  n |= 1;
  double *w = malloc(sizeof *w * n), *p = malloc(sizeof *p * (len + n));
  if (!w || !p || !len) { free(w); free(p); return len ? -1 : 1; }
  hann(n, w);
  for (int i = 0; i < len + n - 1; i++) p[i] = v[imin(imax(i - n / 2, 0), len - 1)];
  for (int i = 0; i < len; i++) {
    double s = 0;
    for (int k = 0; k < n; k++) s += w[k] * p[i + k];
    out[i] = s;
  }
  free(w);
  free(p);
  return 1;
}

static void lowest(const double *v, int n, int r, double *out) {
  for (int i = 0; i < n; i++) {
    double m = v[i];
    for (int k = imax(i - r, 0); k <= imin(i + r, n - 1); k++) if (v[k] < m) m = v[k];
    out[i] = m;
  }
}

static void release(double *g, int n, double ms) {
  double k = 1 - exp(-1 / ms), s = n ? g[0] : 0;
  for (int i = 0; i < n; i++) { s = g[i] < s ? g[i] : s + (g[i] - s) * k; g[i] = s; }
}

/* fills in v where ok is 0, in a straight line between the values round it, the ends held */
static void fill(double *v, const uint8_t *ok, int n) {
  int last = -1;
  for (int i = 0; i <= n; i++) {
    if (i < n && !ok[i]) continue;
    for (int k = last + 1; k < i; k++)
      v[k] = last < 0 ? v[i] : i == n ? v[last] : v[last] + (v[i] - v[last]) * (k - last) / (i - last);
    last = i;
  }
}

static int by_value(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static double percentile(const double *v, int n, double p) {
  double *s = malloc(sizeof *s * n), at = p / 100 * (n - 1), r = 0;
  if (!s) return 0;
  memcpy(s, v, sizeof *s * n);
  qsort(s, n, sizeof *s, by_value);
  int i = (int)at;
  r = i + 1 < n ? s[i] + (at - i) * (s[i + 1] - s[i]) : s[n - 1];
  free(s);
  return r;
}

/* ------------------------------------------------------------------ the voice before it is marked */

void nasc_lift(const double *x, int n, double *y) {
  double z = 2 * SR / (2 * M_PI * 550.0), p = 2 * SR / (2 * M_PI * 2600.0), pole = (p - 1) / (p + 1), level = pow(10, -5.9 / 20);
  double b0 = level * (1 + z) / (1 + p), b1 = level * (1 - z) / (1 + p), taps[16];
  for (int i = 0; i < 16; i++) taps[i] = b0 * pow(pole, i) + (i ? b1 * pow(pole, i - 1) : 0);
  for (int i = n - 1; i >= 0; i--) {
    double s = 0;
    for (int k = 0; k < 16 && k <= i; k++) s += taps[k] * x[i - k];
    y[i] = s;
  }
}

/* the analytic signal from low_hz to 2800 Hz, [n] of it kept */
static nasc_cpx *band(const double *x, int n, double low_hz) {
  int m = n + SR / 4;
  nasc_cpx *s = calloc(m, sizeof *s);
  if (!s) return 0;
  for (int i = 0; i < n; i++) s[i].r = x[i];
  if (nasc_fft(s, m, 0) < 0) { free(s); return 0; }
  for (int k = 0; k < m; k++) {
    double f = (k < (m + 1) / 2 ? k : k - m) * (double)SR / m;
    double w = 2 * clip((f - low_hz + 50) / 50, 0, 1) * clip((2850 - f) / 50, 0, 1);
    s[k].r *= w;
    s[k].i *= w;
  }
  if (nasc_fft(s, m, 1) < 0) { free(s); return 0; }
  return s;
}

int nasc_envelope_peak(const double *x, int n, double *peak) {
  nasc_cpx *s = band(x, n, 300);
  if (!s) return -1;
  *peak = 0;
  for (int i = 0; i < n; i++) { double e = hypot(s[i].r, s[i].i); if (e > *peak) *peak = e; }
  free(s);
  return 1;
}

/* voice_prep.gain_db(): one value a millisecond */
static int gain_db(const double *x, int n_x, double *g) {
  int n = n_x / MS, ok = -1, some = 0;
  double *mem = malloc(sizeof *mem * 7 * (n ? n : 1));
  uint8_t *speech = calloc(2, n ? n : 1), *known = speech + n;
  nasc_cpx *s = band(x, n_x, 300);
  if (!mem || !speech || !s) goto out;
  double *peak = mem, *power = mem + n, *db = mem + 2 * n, *a = mem + 3 * n, *b = mem + 4 * n, *c = mem + 5 * n, *d = mem + 6 * n;
  double mean = 0, top, sum = 0;
  for (int i = 0; i < n; i++) {
    double most = 0, p = 0;
    for (int k = i * MS; k < (i + 1) * MS; k++) { double e = s[k].r * s[k].r + s[k].i * s[k].i; p += e; if (e > most) most = e; }
    peak[i] = 20 * log10(sqrt(most) + 1e-9);
    a[i] = p / MS;
    g[i] = 0;
  }
  if (smooth(a, n, 20, power) < 0) goto out;
  for (int i = 0; i < n; i++) db[i] = 10 * log10(power[i] + 1e-18);
  top = percentile(db, n, 98);
  for (int i = 0; i < n; i++) if (db[i] > top - 30) { mean += power[i]; some++; }
  ok = 1;
  if (top < -100 || !some) goto out;
  ok = -1;
  mean = 10 * log10(mean / some);
  for (int i = some = 0; i < n; i++) some += speech[i] = db[i] > mean - 24;

  /* levelling: the mean over speech nearby, against the whole take's */
  for (int i = 0; i < n; i++) { a[i] = speech[i] ? power[i] : 0; b[i] = speech[i]; }
  if (smooth(a, n, 1500, c) < 0 || smooth(b, n, 1500, d) < 0) goto out;
  int any = 0;
  for (int i = 0; i < n; i++) {
    any |= known[i] = d[i] > 0.05;
    a[i] = 10 * log10(c[i] / (d[i] > 1e-3 ? d[i] : 1e-3) + 1e-18);
  }
  if (any) fill(a, known, n);
  for (int i = 0; i < n; i++) g[i] = clip(mean - (any ? a[i] : mean), -12, 12);

  /* compression above the threshold; under it, the same gain for all */
  for (int i = 0; i < n; i++) { double o = db[i] + g[i] - mean + 6; a[i] = o > 0 ? -o * 0.75 : 0; }
  lowest(a, n, 5, b);
  release(b, n, 80);
  if (smooth(b, n, 10, a) < 0) goto out;
  for (int i = 0; i < n; i++) { g[i] += a[i]; if (speech[i]) sum += pow(10, (db[i] + g[i]) / 10); }
  sum = mean - 10 * log10(sum / some);
  for (int i = 0; i < n; i++) b[i] = g[i] += sum;

  /* in a pause no more gain than the speech round it has */
  fill(b, speech, n);
  if (smooth(b, n, 40, a) < 0) goto out;
  for (int i = 0; i < n; i++) if (!speech[i] && a[i] < g[i]) g[i] = a[i];
  if (smooth(g, n, 10, a) < 0) goto out;

  /* the last peaks */
  for (int i = 0; i < n; i++) { double k = mean + 7 - peak[i] - a[i]; b[i] = k < 0 ? k : 0; }
  lowest(b, n, 3, c);
  release(c, n, 30);
  if (smooth(c, n, 6, b) < 0) goto out;
  for (int i = 0; i < n; i++) g[i] = a[i] + b[i] - 24 - mean + 3;
  ok = 1;
out:
  free(mem); free(speech); free(s);
  return ok;
}

int nasc_prepare(double *x, int n) {
  if (n < 100 * MS) return 1;
  int m = n / MS;
  double *g = malloc(sizeof *g * m);
  if (!g || gain_db(x, n, g) < 0) { free(g); return -1; }
  for (int i = 0; i < n; i++) {
    double t = clip((i - MS / 2) / (double)MS, 0, m - 1);
    int k = imin((int)t, m - 2);
    x[i] *= pow(10, (g[k] + (t - k) * (g[k + 1] - g[k])) / 20);
  }
  free(g);
  nasc_cpx *s = band(x, n, 150);
  if (!s) return -1;
  for (int i = 0; i < n; i++) x[i] = s[i].r;
  free(s);
  return 1;
}

/* ------------------------------------------------------------------ how loud */

double nasc_speech_gain(double db) {
  return pow(10, (db - (8 + 18 * clip((2 - db) / 10, 0, 1))) / 20);
}

/* hiss.Loudness over a whole clip: the hiss's amplitude under speech and in pauses, for sample 16 i */
static int loudness(const double *x, int n, int count, double *speech, double *pause) {
  enum { H = 80, W = 19, EDGE = H + W };
  int len = count + 10 + EDGE, np = len + W, ok = -1;      /* value 0 is 10 ms before sample 0 */
  double *p = calloc(np, sizeof *p), *db = malloc(sizeof *db * (len + EDGE)), *ref = calloc(len + EDGE, sizeof *ref);
  double *fade = malloc(sizeof *fade * (len + EDGE)), wa[39], wc[19], mean = 0;
  int heard = 0, silent = 0;
  if (!p || !db || !ref || !fade) goto out;
  hann(39, wa);
  hann(19, wc);
  for (int i = 0; i < np; i++) {                 /* band power; the filter lags by 160 samples */
    if (i * MS - 320 >= n) break;
    double s = 0;
    for (int k = i * MS; k < (i + 1) * MS; k++) {
      double y = 0;
      for (int q = imax(0, k - n + 1); q < 321 && q <= k; q++) y += nasc_band[q] * x[k - q];
      s += y * y;
    }
    p[i] = s / MS;
  }
  for (int i = 0; i < EDGE; i++) db[i] = -99;
  for (int i = 0; i < len; i++) {
    double v = 0;
    for (int k = imax(0, W - i); k < 39; k++) v += wa[k] * p[i + k - W];
    if (v > mean * pow(10, -2.6) && v > 1e-9) {  /* the talker's mean power, from what is loud enough to be speech */
      if (v > 10 * mean) heard = imin(heard, 300);
      heard = imin(heard + 1, 4000);
      mean += (v - mean) / heard;
      silent = 0;
    } else if (++silent > 2000) mean *= pow(10, -0.3 / 1000);
    db[i + EDGE] = mean > 0 ? 10 * log10(v / mean + 1e-10) : -99;
    ref[i + EDGE] = sqrt(mean);
  }
  for (int i = H; i < len + EDGE - H; i++) {
    double top = -1e9;
    for (int k = i - H; k <= i + H; k++) if (db[k] > top) top = db[k];
    fade[i] = pow(10, -16.0 / 20) * clip(1 - (top + 26) / 8, 0, 1);
  }
  for (int i = 0; i < count; i++) {
    int at = i + 10 + EDGE;
    double a = 0, s = 0;
    for (int k = -W; k <= W; k++) a += wa[k + W] * fade[at + k];
    for (int k = -9; k <= 9; k++) s += wc[k + 9] * nasc_speech_gain(db[at + k]) * ref[at + k];
    pause[i] = a * ref[at];
    speech[i] = s;
  }
  ok = 1;
out:
  free(p); free(db); free(ref); free(fade);
  return ok;
}

/* ------------------------------------------------------------------ the hiss itself */

static void symbols(int j, const uint8_t *bits, nasc_cpx *s) {
  int p = ((j % NASC_PERIOD) + NASC_PERIOD) % NASC_PERIOD;
  for (int i = 0; i < T; i++) {
    nasc_cpx v = {1, 0};
    if (!nasc_known[p][i]) {
      v = (nasc_cpx){bits[0] ? M_SQRT1_2 : -M_SQRT1_2, bits[1] ? M_SQRT1_2 : -M_SQRT1_2};
      bits += 2;
    }
    for (int q = nasc_turns[p][i]; q; q--) v = (nasc_cpx){-v.i, v.r};
    s[i] = v;
  }
}

static void turn_table(nasc_cpx *t) {
  for (int i = 0; i < SLOT; i++) t[i] = (nasc_cpx){cos(2 * M_PI * i / SLOT), sin(2 * M_PI * i / SLOT)};
}

int nasc_add_hiss(const double *voice, double *y, int n, const uint8_t *bits, int n_slots, int stride) {
  int count = n / MS + 2, ok = -1;
  double *g = malloc(sizeof *g * 2 * count), *sum = calloc(2 * (size_t)(n + 2 * SYMBOL + SLOT), sizeof *sum);
  nasc_cpx turn[SLOT], s[T];
  if (!g || !sum || loudness(voice, n, count, g, g + count) < 0) goto out;
  turn_table(turn);
  for (int j = 0; j < n_slots && j * SLOT < n; j++) {
    symbols(j, bits + (size_t)j * stride, s);
    for (int i = 0; i < T; i++) {
      double *to = sum + 2 * ((size_t)j * SLOT + nasc_start[i]), a = sqrt(2.0 / T);
      for (int k = 0; k < SYMBOL; k++) {
        nasc_cpx t = turn[(FIRST_TONE + i) * (nasc_start[i] + k) % SLOT];
        double w = (s[i].r * t.r - s[i].i * t.i) * nasc_window[k] * a;
        to[2 * k] += w * nasc_under_speech[i];
        to[2 * k + 1] += w;
      }
    }
  }
  for (int i = 0; i < n; i++) {
    int k = i / MS;
    double u = (i % MS) / (double)MS;
    y[i] += (g[k] * (1 - u) + g[k + 1] * u) * sum[2 * i] + (g[count + k] * (1 - u) + g[count + k + 1] * u) * sum[2 * i + 1];
  }
  ok = 1;
out:
  free(g);
  free(sum);
  return ok;
}

int nasc_burst_len(int n_slots) { return (n_slots + 1) * SLOT + RAMP; }

int nasc_burst(const uint8_t *bits, int n_slots, int stride, int first, double *out) {
  int len = nasc_burst_len(n_slots), m = 2 * len, ok = -1;
  nasc_cpx turn[SLOT], s[T], *x = calloc(m, sizeof *x);
  if (!x) return -1;
  turn_table(turn);
  for (int j = 0; j < n_slots; j++) {
    symbols(first + j, bits + (size_t)j * stride, s);
    for (int i = 0; i < T; i++)
      for (int k = 0; k < SYMBOL; k++) {
        nasc_cpx t = turn[(FIRST_TONE + i) * (nasc_start[i] + k) % SLOT], *to = &x[j * SLOT + nasc_start[i] + k];
        to->r += (s[i].r * t.r - s[i].i * t.i) * nasc_window[k];
        to->i += (s[i].r * t.i + s[i].i * t.r) * nasc_window[k];
      }
  }
  double top = 0, most = 0;
  for (int i = 0; i < len; i++) top += x[i].r * x[i].r + x[i].i * x[i].i;
  top = 1.5 * sqrt(top / len);
  for (int round = 0; round < 8 && n_slots; round++) {       /* round off the peaks, keeping the band */
    for (int i = 0; i < m; i++) {
      double a = i < len ? hypot(x[i].r, x[i].i) : 0, k = i >= len ? 0 : a > top ? top / a : 1;
      x[i].r *= k;
      x[i].i *= k;
    }
    if (nasc_fft(x, m, 0) < 0) goto out;
    for (int k = 0; k < m; k++) {
      double f = (k < m / 2 ? k : k - m) * (double)SR / m;
      if (f <= 343.75 - 40 || f >= 2656.25 + 40) x[k].r = x[k].i = 0;
    }
    if (nasc_fft(x, m, 1) < 0) goto out;
  }
  for (int i = 0; i < len; i++) { double a = hypot(x[i].r, x[i].i); if (a > most) most = a; }
  for (int i = 0; i < len; i++) out[i] = most > 0 ? x[i].r / most : 0;
  ok = len;
out:
  free(x);
  return ok;
}

/* ------------------------------------------------------------------ how much each slot can carry */

int nasc_slot_weights(const double *x, int n, double *w) {
  int slots = n / SLOT, count = slots * 32, ok = -1;
  if (!slots) return 0;
  double *g = malloc(sizeof *g * 2 * count), win[SLOT], norm = 0, power = 0;
  nasc_cpx *s = malloc(sizeof *s * SLOT);
  if (!g || !s || loudness(x, n, count, g, g + count) < 0) goto out;
  for (int i = 0; i < n; i++) {
    double y = 0;
    for (int k = imax(0, i + 160 - n + 1); k < 321 && k <= i + 160; k++) y += nasc_band[k] * x[i + 160 - k];
    power += y * y;
  }
  power = power / n + 1e-12;
  for (int i = 0; i < SLOT; i++) { win[i] = 0.5 - 0.5 * cos(2 * M_PI * i / (SLOT - 1)); norm += win[i] * win[i]; }
  for (int j = 0; j < slots; j++) {
    double sp = 0, pa = 0, sum = 0;
    for (int k = j * 32; k < (j + 1) * 32; k++) { sp += g[k] / 32; pa += g[count + k] / 32; }
    for (int i = 0; i < SLOT; i++) s[i] = (nasc_cpx){x[j * SLOT + i] * win[i], 0};
    if (nasc_fft(s, SLOT, 0) < 0) goto out;
    for (int i = 0; i < T; i++) {
      nasc_cpx v = s[FIRST_TONE + i];
      double h = sp * nasc_under_speech[i] + pa;
      sum += log2(1 + h * h / T / (power / T + (v.r * v.r + v.i * v.i) * 2 / (SLOT * norm)));
    }
    w[j] = 0.012 * 0.8 * sum;
  }
  ok = slots;
out:
  free(g);
  free(s);
  return ok;
}
