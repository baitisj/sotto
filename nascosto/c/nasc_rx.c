/* C5's hiss reader, blind: slot start, pattern row, tuning, the static's level, the filters, the channel as it moves,
 * and from them each bit's soft value. Port of c5_wm_rx/hissrx.py (HissReader.read and reread) and fading.py. The
 * search runs in float, with the same sums as the Python in an order that suits a compiler. SPDX-License-Identifier: MIT */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "nasc.h"

#define SLOT NASC_SLOT
#define T NASC_TONES
#define P NASC_PERIOD
#define SYMBOL 768
#define SR NASC_SR
#define UNIT NASC_UNIT
#define THIN 4
#define HZ(i) ((11 + (i)) * 31.25)
#define DF_MAX 100
#define DF_STEP 7
#define DFS 29                          /* trial tunings */
#define START_STEP 64
#define SPAN 64
#define ACQ_SLOTS 384
#define SHAPES 36
#define CLOSE 0                         /* filter shapes that also take up a slot start 32 samples out */
#define USUAL 1                         /* 12 for a start that is right */
#define CANDIDATES 12
#define CLEAR_PEAK 4.0
#define DOUBTFUL 6
#define BURST_PLACES 3

typedef struct { float r, i; } cf;
typedef struct { int start, row; double df; int at; } place;    /* at: the slot a burst was found at, or -1 */

typedef struct {                        /* the clip as read at one place */
  int slots, start, row, burst_end, burst_units;
  double df, tau, delay, evidence;
  nasc_cpx *m;                          /* [slots][T] matched cells, turns and filters undone */
  double *w;                            /* and their weights */
  float *llr;
} reading;

struct nasc_rx {
  int n, slots;
  double sigma, s2, peak, *power;       /* power: running sum of the band's power */
  nasc_cpx *a;                          /* analytic audio */
  cf *thin, *turned, *ref, *shape;      /* quarter rate round 1500 Hz; the same with a trial tuning off */
  int n_thin;
  double turned_df, energy;
  reading got;
  nasc_progress tell;
};

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static int mod(int a, int b) { return (a % b + b) % b; }
static nasc_cpx cis(double p) { return (nasc_cpx){cos(p), sin(p)}; }
static nasc_cpx mul(nasc_cpx a, nasc_cpx b) { return (nasc_cpx){a.r * b.r - a.i * b.i, a.r * b.i + a.i * b.r}; }
static double sq(nasc_cpx a) { return a.r * a.r + a.i * a.i; }

/* what undoes a delay, and a filter whose delay grows as the square of the distance from 1500 Hz */
static nasc_cpx bend(int i, double tau, double delay) {
  double f = HZ(i) - 1500, x = f / 1200;
  return cis(2 * M_PI * (tau * 1200 * x * x * x / 3 + delay * f));
}

static void free_reading(reading *g) { free(g->m); free(g->w); free(g->llr); memset(g, 0, sizeof *g); }

static void drop_audio(nasc_rx *r) {
  free(r->power); free(r->a); free(r->thin); free(r->turned);
  r->power = 0; r->a = 0; r->thin = r->turned = 0;
}

nasc_rx *nasc_rx_new(void) {
  nasc_rx *r = calloc(1, sizeof *r);
  if (!r) return 0;
  nasc_tables();
  r->ref = malloc(sizeof *r->ref * T * (SYMBOL / THIN));
  r->shape = malloc(sizeof *r->shape * 2 * T * SHAPES);
  if (!r->ref || !r->shape) { nasc_rx_free(r); return 0; }
  for (int k = 0; k < SYMBOL; k++) r->energy += nasc_window[k] * nasc_window[k];
  for (int i = 0; i < T; i++) {
    /* a tone's symbol as the quarter rate has it, the 1500 Hz taken off turned on until the symbol's start */
    for (int k = 0; k < SYMBOL / THIN; k++) {
      double p = -2 * M_PI * ((11 + i) * (nasc_start[i] + THIN * k) % SLOT) / SLOT
               + 2 * M_PI * 1500.0 / SR * (THIN * k + nasc_start[i]);
      r->ref[i * (SYMBOL / THIN) + k] = (cf){(float)(THIN * nasc_window[THIN * k] * cos(p)), (float)(THIN * nasc_window[THIN * k] * sin(p))};
    }
    for (int s = 0; s < SHAPES; s++) {
      nasc_cpx b = bend(i, s / 9 * 1.5e-3, (s % 9 - 4) * 8.0 / SR);
      r->shape[i * SHAPES + s] = (cf){(float)b.r, (float)b.i};
      b = bend(i, s / 3 * 1.5e-3, (s % 3 - 1) * 0.6e-3);
      r->shape[(T + i) * SHAPES + s] = (cf){(float)b.r, (float)b.i};
    }
  }
  return r;
}

void nasc_rx_free(nasc_rx *r) {
  if (!r) return;
  drop_audio(r);
  free(r->ref);
  free(r->shape);
  free_reading(&r->got);
  free(r);
}

void nasc_rx_get(const nasc_rx *r, nasc_rx_info *i) {
  const reading *g = &r->got;
  *i = (nasc_rx_info){g->slots, g->start, g->row, g->df, g->evidence, r->sigma, g->tau, g->delay, r->peak, g->burst_end, g->burst_units, g->llr};
}

/* ------------------------------------------------------------------ cells */

/* [n][T] correlations of the quarter-rate audio with every symbol, df Hz taken off, slot 0 at sample start */
static void thin_cells(nasc_rx *r, double df, int start, int n, cf *out) {
  const int len = SYMBOL / THIN;
  const cf *b = r->thin;
  if (df != 0) {
    if (df != r->turned_df) {
      nasc_cpx step = cis(-2 * M_PI * df * THIN / SR), t = {1, 0};
      for (int k = 0; k < r->n_thin; k++) {
        if (k % 1024 == 0) t = cis(-2 * M_PI * df * THIN / SR * k);
        r->turned[k] = (cf){(float)(b[k].r * t.r - b[k].i * t.i), (float)(b[k].r * t.i + b[k].i * t.r)};
        t = mul(t, step);
      }
      r->turned_df = df;
    }
    b = r->turned;
  }
  start /= THIN;
  for (int i = 0; i < T; i++) {
    const cf *w = r->ref + i * len;
    for (int j = 0; j < n; j++) {
      int at = start + nasc_start[i] / THIN + j * (SLOT / THIN), lo = imax(0, -at), hi = imin(len, r->n_thin - at);
      const cf *x = b + at;
      float re = 0, im = 0;
      for (int k = lo; k < hi; k++) { re += x[k].r * w[k].r - x[k].i * w[k].i; im += x[k].r * w[k].i + x[k].i * w[k].r; }
      out[j * T + i] = (cf){re, im};
    }
  }
}

/* the same at the full rate, for the last reading */
static void full_cells(const nasc_rx *r, double df, int start, int n, nasc_cpx *out) {
  nasc_cpx ref[SYMBOL], fix[SYMBOL];
  for (int k = 0; k < SYMBOL; k++) fix[k] = cis(-2 * M_PI * df / SR * k);
  for (int i = 0; i < T; i++) {
    for (int k = 0; k < SYMBOL; k++) {
      nasc_cpx v = mul(cis(-2 * M_PI * ((11 + i) * (nasc_start[i] + k) % SLOT) / SLOT), fix[k]);
      ref[k] = (nasc_cpx){v.r * nasc_window[k], v.i * nasc_window[k]};
    }
    for (int j = 0; j < n; j++) {
      int at = start + nasc_start[i] + j * SLOT, lo = imax(0, -at), hi = imin(SYMBOL, r->n - at);
      const nasc_cpx *x = r->a + at;
      double re = 0, im = 0;
      for (int k = lo; k < hi; k++) { re += x[k].r * ref[k].r - x[k].i * ref[k].i; im += x[k].r * ref[k].i + x[k].i * ref[k].r; }
      out[j * T + i] = mul((nasc_cpx){re, im}, cis(-2 * M_PI * df / SR * (at - start)));
    }
  }
}

/* hiss_reader.expected_gain(): under speech and in pauses, [n][2] */
static void expected_gain(const nasc_rx *r, int start, int n, double *g) {
  double *p = g + n, mean = 0, still = 0.3 * r->sigma * r->sigma;       /* g's second half is used as it is filled in */
  for (int j = 0; j < n; j++) {
    int a = imin(imax(start + j * SLOT - 256, imax(start, 0)), r->n), b = imin(imax(start + j * SLOT + 768, 0), r->n);
    p[j] = (b > a ? r->power[b] - r->power[a] : 0) / 1024 - still;
    mean += p[j] / n;
  }
  if (mean < 0.02 * r->sigma * r->sigma) mean = 0.02 * r->sigma * r->sigma;
  mean += 1e-20;
  double level = 10 * log10(0.25 * still / mean + 1e-9);
  if (level < -26) level = -26;
  for (int j = 0; j < n; j++) p[j] = 10 * log10(p[j] / mean > 1e-3 ? p[j] / mean : 1e-3);
  for (int j = 0; j < n; j++) {
    double top = -30;
    int all = 1;
    for (int k = j - 2; k <= j + 2; k++) { if (k < 0 || k >= n) continue; if (p[k] > top || all) top = p[k]; all = 0; }
    double q = (level + 4 - top) / 6;
    g[j] = (q < 0 ? 0 : q > 1 ? 1 : q) * pow(10, -16.0 / 20);
  }
  for (int j = 0; j < n; j++) {         /* to pairs, in place */
    p[j] = nasc_speech_gain(p[j]) * sqrt(mean);
    g[j] *= sqrt(mean);
  }
}

/* how loud the hiss probably is in every cell [n][T], and the noise there; e: the cells' power */
static int weights(const nasc_rx *r, const float *e, int start, int n, float *gain, float *noise) {
  double *g = malloc(sizeof *g * 2 * n), *m = malloc(sizeof *m * n);
  float *c = malloc(sizeof *c * n * T);
  if (!g || !m || !c) { free(g); free(m); free(c); return -1; }
  expected_gain(r, start, n, g);
  for (int j = 0; j < n; j++) { m[j] = 0; for (int i = 0; i < T; i++) m[j] += e[j * T + i] / T; }
  for (int j = 0; j < n; j++) {
    double level = (0.25 * (j ? m[j - 1] : 0) + 0.5 * m[j] + 0.25 * (j + 1 < n ? m[j + 1] : 0)) / r->s2, q = (1.4 - level) / 0.4;
    q = 1 - 0.4 * (q < 0 ? 0 : q > 1 ? 1 : q);
    for (int i = 0; i < T; i++) gain[j * T + i] = (float)((g[n + j] * nasc_under_speech[i] + g[j]) * q);
  }
  const float s2 = (float)r->s2;
  for (int j = 0; j < n; j++) {
    const float *u = e + imax(j - 1, 0) * T, *v = e + j * T, *w = e + imin(j + 1, n - 1) * T;
    for (int i = 0; i < T; i++) c[j * T + i] = u[i] + 2 * v[i] + w[i];
  }
  for (int j = 0; j < n; j++) {
    const float *v = c + j * T;
    for (int i = 0; i < T; i++) {
      float near = (v[imax(i - 1, 0)] + v[i] + v[imin(i + 1, T - 1)]) / 12;
      noise[j * T + i] = 0.95f * s2 + 0.38f * near * near / (near + 3 * s2);
    }
  }
  free(g); free(m); free(c);
  return 1;
}

static int quick_weighed(nasc_rx *r, double df, int start, int n, cf *c) {
  float *e = calloc(3 * (size_t)n * T, sizeof *e), *g = e + n * T, *v = g + n * T;
  if (!e) return -1;
  thin_cells(r, df, start, n, c);
  for (int k = 0; k < n * T; k++) e[k] = c[k].r * c[k].r + c[k].i * c[k].i;
  int ok = weights(r, e, start, n, g, v);
  for (int k = 0; k < n * T && ok > 0; k++) { float w = g[k] / v[k]; c[k].r *= w; c[k].i *= w; }
  free(e);
  return ok;
}

/* ------------------------------------------------------------------ the search */

/* For received slot 0 as pattern row `only`, or with -1 as each of the 64: the known cells of w [n][T], turns undone,
 * added across the band for each filter shape, and in step over `span` slots for each tuning left over within near_hz.
 * q: the best sum of each row; res: the tuning it is at. Scales w no further */
static int pattern_search(const nasc_rx *r, const cf *w, int n, int span, double near_hz, int nfft, int only, int set, double *q, double *res) {
  const int rows = only < 0 ? P : 1, ns = set == USUAL ? 12 : SHAPES, cols = rows * ns;
  if (span > n) span = n;
  int hop = imax(span / 2, 1), halves = span == 2 * hop, piece = halves ? hop : span;
  int pieces = halves ? (n - span) / hop + 2 : (n - span) / hop + 1, K = (int)floor(near_hz / ((double)SR / SLOT / nfft));
  int ok = -1;
  /* x: [piece][row, shape] real and imaginary parts apart */
  float *x = malloc(sizeof *x * 2 * piece * cols), *cs = malloc(sizeof *cs * 4 * cols), *y = calloc(4 * (size_t)(K + 1) * cols, sizeof *y);
  float *last = calloc(4 * (size_t)(K + 1) * cols, sizeof *last), *sum = calloc(2 * (size_t)(K + 1) * cols, sizeof *sum), *tw = malloc(sizeof *tw * 2 * nfft);
  if (!x || !cs || !y || !last || !sum || !tw) goto out;
  for (int k = 0; k < nfft; k++) { tw[2 * k] = (float)cos(2 * M_PI * k / nfft); tw[2 * k + 1] = (float)sin(2 * M_PI * k / nfft); }
  for (int p = 0; p < pieces; p++) {
    memset(x, 0, sizeof *x * 2 * piece * cols);
    for (int t = 0; t < piece; t++) {
      const cf *c = w + (p * hop + t) * T;
      for (int i = 0; i < T; i++) {
        float re[SHAPES], im[SHAPES];
        const cf *b = r->shape + (i + set * T) * SHAPES;
        int done = 0;
        for (int row = 0; row < rows; row++) {
          int at = ((only < 0 ? row : only) + p * hop + t) % P;
          if (!nasc_known[at][i]) continue;
          if (!done) for (int s = 0; s < ns; s++) { re[s] = c[i].r * b[s].r - c[i].i * b[s].i; im[s] = c[i].r * b[s].i + c[i].i * b[s].r; }
          done = 1;
          float *xr = x + 2 * t * cols + row * ns, *xi = xr + cols;
          switch (nasc_turns[at][i]) {                          /* times (-i)^turns */
          case 0: for (int s = 0; s < ns; s++) { xr[s] += re[s]; xi[s] += im[s]; } break;
          case 1: for (int s = 0; s < ns; s++) { xr[s] += im[s]; xi[s] -= re[s]; } break;
          case 2: for (int s = 0; s < ns; s++) { xr[s] -= re[s]; xi[s] -= im[s]; } break;
          default: for (int s = 0; s < ns; s++) { xr[s] -= im[s]; xi[s] += re[s]; }
          }
        }
      }
    }
    for (int k = 0; k <= K; k++) {
      /* the piece's spectrum at +k and -k, from its products with one cosine and one sine */
      float *c0 = cs, *c1 = cs + cols, *s0 = cs + 2 * cols, *s1 = cs + 3 * cols;
      memset(cs, 0, sizeof *cs * 4 * cols);
      for (int t = 0; t < piece; t++) {
        const float *xr = x + 2 * t * cols, *xi = xr + cols, c = tw[2 * ((k * t) % nfft)], s = tw[2 * ((k * t) % nfft) + 1];
        for (int j = 0; j < cols; j++) { c0[j] += c * xr[j]; c1[j] += c * xi[j]; }
        for (int j = 0; j < cols; j++) { s0[j] += s * xr[j]; s1[j] += s * xi[j]; }
      }
      float *to = y + 4 * (size_t)k * cols, *was = last + 4 * (size_t)k * cols;
      for (int j = 0; j < cols; j++) {
        to[j] = c0[j] + s1[j];
        to[j + cols] = c1[j] - s0[j];
        to[j + 2 * cols] = c0[j] - s1[j];
        to[j + 3 * cols] = c1[j] + s0[j];
      }
      if (halves && !p) continue;
      /* with the piece before it, hop slots earlier */
      const float c = tw[2 * (k * hop % nfft)], s = tw[2 * (k * hop % nfft) + 1];
      float *up = sum + 2 * (size_t)k * cols, *down = up + cols;
      for (int j = 0; j < cols; j++) {
        float a = was[j] + c * to[j] + s * to[j + cols], b = was[j + cols] + c * to[j + cols] - s * to[j];
        up[j] += a * a + b * b;
      }
      for (int j = 0; j < cols; j++) {
        float a = was[j + 2 * cols] + c * to[j + 2 * cols] - s * to[j + 3 * cols], b = was[j + 3 * cols] + c * to[j + 3 * cols] + s * to[j + 2 * cols];
        down[j] += a * a + b * b;
      }
    }
    if (halves) { float *t = last; last = y; y = t; }
  }
  for (int row = 0; row < rows; row++) {
    q[row] = -1;
    for (int k = 0; k <= K; k++)
      for (int side = 0; side < (k ? 2 : 1); side++)
        for (int s = 0; s < ns; s++) {
          double v = sum[(2 * (size_t)k + side) * cols + row * ns + s];
          if (v > q[row]) { q[row] = v; res[row] = (side ? -k : k) * (double)SR / SLOT / nfft; }
        }
  }
  ok = 1;
out:
  free(x); free(cs); free(y); free(last); free(sum); free(tw);
  return ok;
}

typedef struct { double q; place p; } hit;
static int by_q(const void *a, const void *b) { double x = ((const hit *)a)->q, y = ((const hit *)b)->q; return (x < y) - (x > y); }
static int by_value(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

static double median64(const double *v) {
  double s[P];
  memcpy(s, v, sizeof s);
  qsort(s, P, sizeof *s, by_value);
  return (s[P / 2 - 1] + s[P / 2]) / 2;
}

static int same_place(place a, place b) {
  int turn = P * SLOT, d = mod((a.start - SLOT * a.row) - (b.start - SLOT * b.row), turn);
  return imin(d, turn - d) <= 64 && fabs(a.df - b.df) < 2;
}

static void say(const nasc_rx *r, double x) { if (r->tell) r->tell(x); }

/* where the m slots start whose known cells should stand out the most */
static int loudest(nasc_rx *r, int n, int m, int *at) {
  *at = 0;
  if (m >= n) return 1;
  cf *c = malloc(sizeof *c * n * T);
  float *e = calloc(3 * (size_t)n * T, sizeof *e), *g = e + n * T, *v = g + n * T;
  double *s = calloc(n + 1, sizeof *s);
  int ok = -1;
  if (c && e && s) {
    thin_cells(r, 0, 0, n, c);
    for (int k = 0; k < n * T; k++) e[k] = c[k].r * c[k].r + c[k].i * c[k].i;
    ok = weights(r, e, 0, n, g, v);
  }
  if (ok > 0) {
    for (int j = 0; j < n; j++) { s[j + 1] = s[j]; for (int i = 0; i < T; i++) s[j + 1] += (double)g[j * T + i] * g[j * T + i] / v[j * T + i]; }
    for (int j = 1; j + m <= n; j++) if (s[j + m] - s[j] > s[*at + m] - s[*at]) *at = j;
  }
  free(c); free(e); free(s);
  return ok;
}

/* The likeliest places first, at most DOUBTFUL of them, and how far the first stands out. Returns how many */
static int acquire(nasc_rx *r, place *out, double *peak) {
  const int n = r->slots, m = imin(n, ACQ_SLOTS);
  int at, count = 0, got = 0, ok = -1;
  cf *c = malloc(sizeof *c * n * T);
  hit *h = malloc(sizeof *h * DFS * (SLOT / START_STEP) * 2), seen[CANDIDATES + 8];
  double q[P], res[P];
  if (!c || !h || loudest(r, n, m, &at) < 0) goto out;
  for (int d = 0; d < DFS; d++) {
    double df = -DF_MAX + d * DF_STEP;
    for (int st = 0; st < SLOT; st += START_STEP) {
      if (quick_weighed(r, df, st + at * SLOT, m, c) < 0 || pattern_search(r, c, m, SPAN, DF_STEP / 2.0 + 0.5, 128, -1, CLOSE, q, res) < 0) goto out;
      int a = 0, b = -1;
      for (int k = 1; k < P; k++) if (q[k] > q[a]) { b = a; a = k; } else if (b < 0 || q[k] > q[b]) b = k;
      h[count++] = (hit){q[a], {st, mod(a - at, P), df + res[a], -1}};
      h[count++] = (hit){q[b], {st, mod(b - at, P), df + res[b], -1}};
    }
    say(r, 0.02 + 0.6 * (d + 1) / DFS);
  }
  qsort(h, count, sizeof *h, by_q);
  count = imin(count, CANDIDATES);
  int best = 0;
  for (int i = 0; i < count; i++) {             /* the strongest few, over the whole clip */
    place p = h[i].p;
    if (quick_weighed(r, p.df, p.start, n, c) < 0 || pattern_search(r, c, n, SPAN, 1.5, 256, p.row, CLOSE, q, res) < 0) goto out;
    p.df += res[0];
    seen[i] = (hit){q[0], p};
    if (seen[i].q > seen[best].q) best = i;
  }
  /* A tuning 6.25 Hz out with the slots 2/5 of a slot out lines the known cells up nearly as well (a tone's known
   * cells come every 5 slots), so those neighbours are checked too */
  place p0 = seen[best].p;
  for (int k = -2; k <= 2; k++)
    for (int sign = -1; sign <= 1 && k; sign += 2) {
      int st = mod(THIN * (int)rint((p0.start + sign * k * SLOT * 2 / 5.0) / THIN), SLOT), b = 0;
      double df = p0.df + 6.25 * k;
      if (quick_weighed(r, df, st, n, c) < 0 || pattern_search(r, c, n, SPAN, 1.5, 256, -1, CLOSE, q, res) < 0) goto out;
      for (int j = 1; j < P; j++) if (q[j] > q[b]) b = j;
      seen[count++] = (hit){q[b], {st, b, df + res[b], -1}};
    }
  qsort(seen, count, sizeof *seen, by_q);
  for (int i = 0; i < count && got < DOUBTFUL; i++) {
    int have = 0;
    for (int j = 0; j < got; j++) have |= same_place(seen[i].p, out[j]);
    if (!have) out[got++] = seen[i].p;
  }
  if (quick_weighed(r, out[0].df, (out[0].start + SLOT / 2) % SLOT, n, c) < 0 || pattern_search(r, c, n, SPAN, 1.5, 256, -1, CLOSE, q, res) < 0) goto out;
  *peak = seen[0].q / (median64(q) + 1e-30);
  say(r, 0.7);
  ok = got;
out:
  free(c);
  free(h);
  return ok;
}

/* the same for a burst: hiss by itself, as loud as anything in the clip, looked for where the sound is loudest */
static int find_burst(nasc_rx *r, const double *lev, place *out) {
  const int n = r->slots, m = UNIT + 2;
  int count = 0, got = 0, ok = -1;
  if (n < m) return 0;
  cf *c = malloc(sizeof *c * m * T);
  double *level = calloc(n - m + 1, sizeof *level), q[P], res[P];
  hit *h = malloc(sizeof *h * 2 * DFS * (SLOT / START_STEP));
  if (!c || !level || !h) goto out;
  for (int j = 0; j <= n - m; j++) for (int k = 0; k < m; k++) level[j] += lev[j + k];
  for (int look = 0; look < 2; look++) {
    int at = 0;
    for (int j = 1; j <= n - m; j++) if (level[j] > level[at]) at = j;
    for (int j = imax(at - m / 2, 0); j < imin(at + m / 2, n - m + 1); j++) level[j] = -1;
    for (int d = 0; d < DFS; d++)
      for (int st = 0; st < SLOT; st += START_STEP) {
        double df = -DF_MAX + d * DF_STEP;
        int k = 0;
        thin_cells(r, df, st + at * SLOT, m, c);
        if (pattern_search(r, c, m, m, DF_STEP / 2.0 + 0.5, 128, -1, CLOSE, q, res) < 0) goto out;
        for (int j = 1; j < P; j++) if (q[j] > q[k]) k = j;
        h[count++] = (hit){q[k] / (median64(q) + 1e-30), {st, mod(k - at, P), df + res[k], at}};
      }
  }
  qsort(h, count, sizeof *h, by_q);
  for (int i = 0; i < count && got < BURST_PLACES; i++) {
    int have = 0;
    for (int j = 0; j < got; j++) have |= same_place(h[i].p, out[j]);
    if (!have) out[got++] = h[i].p;
  }
  ok = got;
out:
  free(c); free(level); free(h);
  return ok;
}

/* slot start to 8 samples and the tuning to a fraction of a hertz */
static int refine(nasc_rx *r, place *p) {
  const int n = p->at < 0 ? r->slots : UNIT + 2;
  place best = *p;
  double most = -1, q = 0, res = 0;
  cf *c = malloc(sizeof *c * n * T);
  if (!c) return -1;
  for (int st = p->start - 40; st <= p->start + 40; st += 8) {
    int ok = 1;
    if (p->at < 0) ok = quick_weighed(r, p->df, st, n, c);
    else thin_cells(r, p->df, st + p->at * SLOT, n, c);
    if (ok < 0 || pattern_search(r, c, n, SPAN, 3.2, 4096, mod(p->row + imax(p->at, 0), P), USUAL, &q, &res) < 0) { free(c); return -1; }
    if (q > most) { most = q; best.start = st; best.df = p->df + res; }
  }
  free(c);
  *p = best;
  return 1;
}

/* ------------------------------------------------------------------ the channel (fading.py)
 *
 * It is written as slowly turning, slightly delayed copies of a steady one, each with a likely strength. Copies at
 * +x and -x are as likely, so the sums go over cosines and sines instead, and every matrix is real. */

#define PAD 1.3
#define WINDOW 448
#define OVERLAP 64

static const double TURNS_HZ[] = {0.012, 0.03, 0.07, 0.15, 0.3};
static const double DELAYS_S[] = {0.03e-3, 0.15e-3, 0.3e-3, 0.6e-3};
static const double POWERS[] = {0.02, 0.06, 0.18, 0.5, 1.2};

static void likely(int k, double step, double spread, double *p) {      /* of -k..k steps */
  double s = 0;
  for (int i = -k; i <= k; i++) { double x = i * step / spread; s += p[i + k] = exp(-0.5 * x * x) + 1e-6; }
  for (int i = 0; i <= 2 * k; i++) p[i] /= s;
}

/* Householder: the symmetric a [d][d] to tridiagonal (diagonal di, beside it of[1..]), the same turns on y [2][d] */
static void tridiagonal(double *a, int d, double *y, double *di, double *of, double *v, double *u) {
  for (int k = 0; k < d - 2; k++) {
    double *row = a + (size_t)k * d, norm = 0;
    for (int j = k + 1; j < d; j++) norm += row[j] * row[j];
    norm = sqrt(norm);
    di[k] = row[k];
    of[k + 1] = norm;
    if (norm < 1e-300) continue;
    double alpha = row[k + 1] > 0 ? -norm : norm, h = 0, dot = 0;
    of[k + 1] = alpha;
    for (int j = k + 1; j < d; j++) v[j] = row[j];
    v[k + 1] -= alpha;
    for (int j = k + 1; j < d; j++) h += v[j] * v[j];
    h /= 2;
    for (int i = k + 1; i < d; i++) {
      const double *q = a + (size_t)i * d;
      double s = 0;
      for (int j = k + 1; j < d; j++) s += q[j] * v[j];
      u[i] = s / h;
      dot += s / h * v[i];
    }
    for (int i = k + 1; i < d; i++) u[i] -= dot / (2 * h) * v[i];
    for (int i = k + 1; i < d; i++) {
      double *q = a + (size_t)i * d, vi = v[i], ui = u[i];
      for (int j = k + 1; j < d; j++) q[j] -= vi * u[j] + ui * v[j];
    }
    for (int s = 0; s < 2; s++) {
      double *z = y + (size_t)s * d, t = 0;
      for (int j = k + 1; j < d; j++) t += v[j] * z[j];
      for (int j = k + 1; j < d; j++) z[j] -= t / h * v[j];
    }
  }
  if (d > 1) { di[d - 2] = a[(size_t)(d - 2) * d + d - 2]; of[d - 1] = a[(size_t)(d - 2) * d + d - 1]; }
  di[d - 1] = a[(size_t)d * d - 1];
}

/* matched, weight: [n][T], 0 where nothing is known. gain, unsure: the channel and its variance. Evidence in nats */
static int fit_piece(const nasc_cpx *matched, const double *weight, int n, nasc_cpx *gain, double *unsure, double *evidence) {
  const double slot_s = (double)SLOT / SR, period = n * slot_s * PAD > 8 ? n * slot_s * PAD : 8, width = T * 31.25 * PAD;
  const int kt = (int)ceil(0.6 * period), kf = (int)ceil(1.3e-3 * width), nt = 2 * kt + 1, nf = 2 * kf + 1, d = nt * nf, c0 = d / 2;
  const int lt = 4 * kt + 1, lf = 4 * kf + 1;
  size_t dd = (size_t)d * d;
  double *mem = calloc(3 * dd + 16 * (size_t)d + 2 * (size_t)T * lf, sizeof *mem), best = -1e300, bp = 0;
  double *G = mem, *A = G + dd, *root = A + dd, *y = root + dd, *z = y + 2 * d, *rr = z + 2 * d, *keep_ = rr + d, *di = keep_ + d, *of = di + d, *v = of + d, *u = v + d;
  nasc_cpx *W = calloc((size_t)lt * lf + (size_t)lt * T + d + (size_t)nt * T, sizeof *W), *at = W + (size_t)lt * lf, *pull = at + (size_t)lt * T, *pt = pull + d;
  nasc_cpx *et = malloc(sizeof *et * n * lt), *ef = malloc(sizeof *ef * T * lf), *x = calloc((size_t)nf * d, sizeof *x), *rc = calloc(dd, sizeof *rc);
  double *lik_t = malloc(sizeof(double) * nt), *lik_f = malloc(sizeof(double) * nf);
  int ok = -1;
  if (!mem || !W || !et || !ef || !x || !rc || !lik_t || !lik_f) goto out;
  for (int t = 0; t < n; t++) for (int k = 0; k < lt; k++) et[t * lt + k] = cis(2 * M_PI * (k - 2 * kt) * t * slot_s / period);
  for (int i = 0; i < T; i++) for (int k = 0; k < lf; k++) ef[i * lf + k] = cis(2 * M_PI * (k - 2 * kf) * (HZ(i) - 1500) / width);

  /* W: the weights' sum turned by every difference of two copies; pull: what is matched, by each copy */
  for (int t = 0; t < n; t++)
    for (int k = 0; k < lt; k++) {
      nasc_cpx e = et[t * lt + k], *to = at + k * T;
      for (int i = 0; i < T; i++) { to[i].r += e.r * weight[t * T + i]; to[i].i += e.i * weight[t * T + i]; }
      if (k < kt || k > 3 * kt) continue;
      to = pt + (k - kt) * T;
      for (int i = 0; i < T; i++) {
        nasc_cpx m = matched[t * T + i];
        to[i].r += m.r * e.r + m.i * e.i;
        to[i].i += m.i * e.r - m.r * e.i;
      }
    }
  for (int k = 0; k < lt; k++)
    for (int j = 0; j < lf; j++)
      for (int i = 0; i < T; i++) { nasc_cpx q = mul(at[k * T + i], ef[i * lf + j]); W[k * lf + j].r += q.r; W[k * lf + j].i += q.i; }
  for (int k = 0; k < nt; k++)
    for (int j = 0; j < nf; j++)
      for (int i = 0; i < T; i++) {
        nasc_cpx e = ef[i * lf + j + kf], q = mul(pt[k * T + i], (nasc_cpx){e.r, -e.i});
        pull[k * nf + j].r += q.r;
        pull[k * nf + j].i += q.i;
      }

  /* number p of the copies, counted from the middle one: p < c0 is its cosine, d - 1 - p the sine of the same */
#define LAG(a, b, sign) W[(2 * kt + (a) / nf - kt + sign * ((b) / nf - kt)) * lf + 2 * kf + (a) % nf - kf + sign * ((b) % nf - kf)]
  for (int a = 0; a < c0; a++) {
    int sa = d - 1 - a;
    for (int b = 0; b < c0; b++) {
      int sb = d - 1 - b;
      nasc_cpx p = LAG(a, b, 1), m = LAG(a, b, -1);
      G[(size_t)a * d + b] = m.r + p.r;
      G[(size_t)sa * d + sb] = m.r - p.r;
      G[(size_t)a * d + sb] = G[(size_t)sb * d + a] = p.i - m.i;
    }
    nasc_cpx q = LAG(a, c0, 1);
    G[(size_t)a * d + c0] = G[(size_t)c0 * d + a] = M_SQRT2 * q.r;
    G[(size_t)sa * d + c0] = G[(size_t)c0 * d + sa] = M_SQRT2 * q.i;
    nasc_cpx pa = pull[a], ma = pull[sa];
    y[a] = (pa.r + ma.r) * M_SQRT1_2;
    y[a + d] = (pa.i + ma.i) * M_SQRT1_2;
    y[sa] = (ma.i - pa.i) * M_SQRT1_2;
    y[sa + d] = -(ma.r - pa.r) * M_SQRT1_2;
  }
  G[(size_t)c0 * d + c0] = LAG(c0, c0, 1).r;
  y[c0] = pull[c0].r;
  y[c0 + d] = pull[c0].i;

  for (int a = 0; a < 5; a++)
    for (int b = 0; b < 4; b++) {
      likely(kt, 1 / period, TURNS_HZ[a], lik_t);
      likely(kf, 1 / width, DELAYS_S[b], lik_f);
      for (int i = 0; i < d; i++) { rr[i] = sqrt(lik_t[i / nf] * lik_f[i % nf]); z[i] = y[i] * rr[i]; z[i + d] = y[i + d] * rr[i]; }
      for (int i = 0; i < d; i++) for (int j = 0; j < d; j++) A[(size_t)i * d + j] = G[(size_t)i * d + j] * rr[i] * rr[j];
      tridiagonal(A, d, z, di, of, v, u);
      for (int k = 0; k < 5; k++) {
        double p = POWERS[k], e = 0, was = 0, r0 = 0, r1 = 0;
        for (int i = 0; i < d; i++) {
          double l = i ? p * of[i] / was : 0, q = 1 + p * di[i] - (i ? l * p * of[i] : 0);
          if (q < 1e-9) q = 1e-9;
          r0 = z[i] - l * r0;
          r1 = z[i + d] - l * r1;
          e += p * (r0 * r0 + r1 * r1) / q - log(q);
          was = q;
        }
        if (e > best) { best = e; bp = p; memcpy(keep_, rr, sizeof *rr * d); }
      }
    }

  /* the numbers' covariance at the best, as root root^T */
  for (int i = 0; i < d; i++) for (int j = 0; j <= i; j++) A[(size_t)i * d + j] = bp * G[(size_t)i * d + j] * keep_[i] * keep_[j] + (i == j);
  for (int i = 0; i < d; i++) {                 /* Cholesky, by rows */
    double *q = A + (size_t)i * d;
    for (int j = 0; j <= i; j++) {
      const double *o = A + (size_t)j * d;
      double s = q[j];
      for (int k = 0; k < j; k++) s -= q[k] * o[k];
      q[j] = i == j ? sqrt(s > 1e-12 ? s : 1e-12) : s / o[j];
    }
  }
  for (int c = 0; c < d; c++) {                 /* root[c]: column c of L^-1, so row c of its transpose */
    double *q = root + (size_t)c * d;
    q[c] = 1 / A[(size_t)c * d + c];
    for (int i = c + 1; i < d; i++) {
      const double *o = A + (size_t)i * d;
      double s = 0;
      for (int k = c; k < i; k++) s += o[k] * q[k];
      q[i] = -s / o[i];
    }
  }
  for (int i = 0; i < d; i++) for (int j = i; j < d; j++) root[(size_t)i * d + j] *= keep_[i] * sqrt(bp);
  for (int s = 0; s < 2; s++) {
    for (int j = 0; j < d; j++) { v[j] = 0; for (int i = 0; i <= j; i++) v[j] += root[(size_t)i * d + j] * y[i + s * d]; }
    for (int i = 0; i < d; i++) { z[i + s * d] = 0; for (int j = i; j < d; j++) z[i + s * d] += root[(size_t)i * d + j] * v[j]; }
  }
  /* back to turning copies: sqrt(2) (a cos + b sin) = e+ (a - i b) / sqrt(2) + e- (a + i b) / sqrt(2) */
  for (int a = 0; a <= c0; a++) {
    int sa = d - 1 - a;
    if (a == c0) {
      pull[a] = (nasc_cpx){z[a], z[a + d]};
      for (int j = 0; j < d; j++) rc[(size_t)a * d + j] = (nasc_cpx){root[(size_t)a * d + j], 0};
      break;
    }
    nasc_cpx c = {z[a], z[a + d]}, s = {z[sa], z[sa + d]};
    pull[a] = (nasc_cpx){(c.r + s.i) * M_SQRT1_2, (c.i - s.r) * M_SQRT1_2};
    pull[sa] = (nasc_cpx){(c.r - s.i) * M_SQRT1_2, (c.i + s.r) * M_SQRT1_2};
    for (int j = 0; j < d; j++) {
      double p = root[(size_t)a * d + j] * M_SQRT1_2, q = root[(size_t)sa * d + j] * M_SQRT1_2;
      rc[(size_t)a * d + j] = (nasc_cpx){p, -q};
      rc[(size_t)sa * d + j] = (nasc_cpx){p, q};
    }
  }
  for (int t = 0; t < n; t++) {
    nasc_cpx h[64], cov[64 * 64];
    for (int j = 0; j < nf; j++) {              /* x[delay][number]: the turning copies added up at slot t */
      nasc_cpx *to = x + (size_t)j * d;
      memset(to, 0, sizeof *to * d);
      h[j] = (nasc_cpx){0, 0};
      for (int k = 0; k < nt; k++) {
        nasc_cpx e = et[t * lt + k + kt], *from = rc + (size_t)(k * nf + j) * d, q = mul(pull[k * nf + j], e);
        h[j].r += q.r;
        h[j].i += q.i;
        for (int l = 0; l < d; l++) { to[l].r += from[l].r * e.r - from[l].i * e.i; to[l].i += from[l].r * e.i + from[l].i * e.r; }
      }
    }
    for (int a = 0; a < nf; a++)
      for (int b = 0; b <= a; b++) {
        const nasc_cpx *p = x + (size_t)a * d, *q = x + (size_t)b * d;
        double re = 0, im = 0;
        for (int l = 0; l < d; l++) { re += p[l].r * q[l].r + p[l].i * q[l].i; im += p[l].i * q[l].r - p[l].r * q[l].i; }
        cov[a * nf + b] = (nasc_cpx){re, im};
      }
    for (int i = 0; i < T; i++) {
      nasc_cpx s = {0, 0};
      double c = 0;
      for (int a = 0; a < nf; a++) {
        nasc_cpx e = ef[i * lf + a + kf], q = mul(h[a], e);
        s.r += q.r;
        s.i += q.i;
        for (int b = 0; b <= a; b++) {
          nasc_cpx o = ef[i * lf + b + kf], w = mul(e, (nasc_cpx){o.r, -o.i}), k = cov[a * nf + b];
          c += (a == b ? 1 : 2) * (k.r * w.r - k.i * w.i);
        }
      }
      gain[t * T + i] = s;
      unsure[t * T + i] = c > 0 ? c : 0;
    }
  }
  *evidence = best;
  ok = 1;
out:
  free(mem); free(W); free(et); free(ef); free(x); free(rc); free(lik_t); free(lik_f);
  return ok;
}

static int fit(const nasc_cpx *m, const double *w, int n, nasc_cpx *gain, double *unsure, double *evidence) {
  if (n <= WINDOW) return fit_piece(m, w, n, gain, unsure, evidence);
  nasc_cpx *g = malloc(sizeof *g * WINDOW * T);
  double *u = malloc(sizeof *u * WINDOW * T), e;
  int ok = g && u ? 1 : -1;
  *evidence = 0;
  for (int at = 0, done = 0; ok > 0 && !done;) {
    size_t skip = at ? (size_t)OVERLAP * T : 0, from = (size_t)at * T;
    ok = fit_piece(m + from, w + from, WINDOW, g, u, &e);
    if (ok < 0) break;
    memcpy(gain + from + skip, g + skip, sizeof *g * (WINDOW * T - skip));
    memcpy(unsure + from + skip, u + skip, sizeof *u * (WINDOW * T - skip));
    if (e > *evidence) *evidence = e;
    done = at == n - WINDOW;
    at = imin(at + WINDOW - 2 * OVERLAP, n - WINDOW);
  }
  free(g);
  free(u);
  return ok;
}

/* ------------------------------------------------------------------ reading at a place */

static void soft_bits(reading *g, const nasc_cpx *gain, const double *unsure) {
  for (int j = 0; j < g->slots; j++) {
    float *to = g->llr + j * NASC_BITS;
    for (int i = 0; i < T; i++) {
      if (nasc_known[(g->row + j) % P][i]) continue;
      int k = j * T + i;
      nasc_cpx h = gain[k], z = mul(g->m[k], (nasc_cpx){h.r, -h.i});
      double q = 2 * M_SQRT2 / (1 + g->w[k] * unsure[k]);
      *to++ = (float)(z.r * q);
      *to++ = (float)(z.i * q);
    }
  }
}

/* one delay and one bend for the clip, from the known cells of x (turns undone, 0 elsewhere) */
static int filters(const nasc_cpx *x, int n, double *tau, double *delay, nasc_cpx *h) {
  enum { W = 61 };
  double win[W], most = -1;
  int len = imax(n, W), off = (imin(n, W) - 1) / 2;
  nasc_cpx *s = malloc(sizeof *s * n), b[T];
  if (!s) return -1;
  for (int k = 0; k < W; k++) win[k] = 0.5 - 0.5 * cos(2 * M_PI * (k + 1) / (W + 1));
  for (int a = 0; a < 15; a++)
    for (int c = 0; c < 13; c++) {
      double ta = (-1 + 0.5 * a) * 1e-3, de = (-1.5 + 0.25 * c) * 1e-3, q = 0;
      for (int i = 0; i < T; i++) b[i] = bend(i, ta, de);
      for (int j = 0; j < n; j++) {
        s[j] = (nasc_cpx){0, 0};
        for (int i = 0; i < T; i++) { nasc_cpx v = mul(x[j * T + i], b[i]); s[j].r += v.r; s[j].i += v.i; }
      }
      for (int j = 0; j < len; j += W / 4) {
        nasc_cpx v = {0, 0};
        for (int k = imax(0, j + off - n + 1); k < W && k <= j + off; k++) { v.r += win[k] * s[j + off - k].r; v.i += win[k] * s[j + off - k].i; }
        q += sq(v);
      }
      if (q > most) { most = q; *tau = ta; *delay = de; memcpy(h, b, sizeof b); }
    }
  free(s);
  return 1;
}

static nasc_cpx unturn(nasc_cpx v, int turns) {
  for (; turns; turns--) v = (nasc_cpx){v.i, -v.r};
  return v;
}

/* [n + 2] how strong the hiss is where it comes by itself after the voice, 0 elsewhere: there all that is above the
 * static is hiss. c: cells, turns undone. The last two slots of a burst may be missing */
static int bursts(const nasc_rx *r, const nasc_cpx *c, int n, int row, const nasc_cpx *h, double *alone) {
  int any = 0;
  for (int a = 0; a < n + 2; a++) alone[a] = 0;
  for (int a = mod(-row, UNIT); a + UNIT <= n + 2; a += UNIT) {
    double in_step = 0, all = 0, level = 0;
    for (int s = 0; s < 4; s++)
      for (int b = 0; b < 5; b++) {             /* 8 slots by 15 tones at a time: more would be out of step in fading */
        nasc_cpx sum = {0, 0};
        for (int j = a + 8 * s; j < a + 8 * s + 8 && j < n; j++)
          for (int i = 15 * b; i < 15 * b + 15; i++) {
            if (!nasc_known[(row + j) % P][i]) continue;
            nasc_cpx v = mul(c[j * T + i], h[i]);
            sum.r += v.r;
            sum.i += v.i;
            all += sq(v);
          }
        in_step += sq(sum);
      }
    int m = imin(UNIT, n - a);
    for (int k = a * T; k < (a + m) * T; k++) level += sq(c[k]) / (m * T);
    double sure = (in_step / (all + 1e-30) - 1) / 23, above = 1 - r->s2 / level;
    if (!(sure > 0.05 && sure > 0.5 * above)) continue;
    double g = sqrt(level > r->s2 ? level - r->s2 : 0) / (r->energy * sqrt(2.0 / T));
    for (int j = a; j < a + UNIT; j++) alone[j] = g;
    any |= g > 0;
  }
  return any;
}

static int read_at(nasc_rx *r, place p, reading *g) {
  memset(g, 0, sizeof *g);
  if (refine(r, &p) < 0) return -1;
  if (p.start > SLOT / 2) { p.start -= SLOT; p.row = mod(p.row - 1, P); }       /* slot 0 as close to the first sample as it gets */
  int n = (r->n - p.start - SYMBOL) / SLOT, ok = -1;
  size_t all = (size_t)n * T;
  nasc_cpx *c = malloc(sizeof *c * all), *x = malloc(sizeof *x * all), *gain = malloc(sizeof *gain * all), h[T];
  double *unsure = malloc(sizeof *unsure * all), *alone = malloc(sizeof *alone * (n + 2)), *kw = malloc(sizeof *kw * all);
  float *e = malloc(sizeof *e * 3 * all), *ga = e + all, *v = ga + all;
  g->slots = n;
  g->start = p.start;
  g->row = p.row;
  g->df = p.df;
  g->m = malloc(sizeof *g->m * all);
  g->w = malloc(sizeof *g->w * all);
  g->llr = malloc(sizeof *g->llr * n * NASC_BITS);
  if (!c || !x || !gain || !unsure || !alone || !kw || !e || !g->m || !g->w || !g->llr) goto out;
  full_cells(r, p.df, p.start, n, c);
  for (size_t k = 0; k < all; k++) e[k] = (float)sq(c[k]);
  if (weights(r, e, p.start, n, ga, v) < 0) goto out;
#define KNOWN_AT(k) nasc_known[(p.row + (k) / T) % P][(k) % T]
  for (int round = 0; round < 2; round++) {
    for (int k = 0; k < (int)all; k++) {
      double w = (double)ga[k] / v[k];
      if (!round) c[k] = unturn(c[k], nasc_turns[(p.row + k / T) % P][k % T]);
      x[k] = KNOWN_AT(k) ? (nasc_cpx){c[k].r * w, c[k].i * w} : (nasc_cpx){0, 0};
    }
    if (filters(x, n, &g->tau, &g->delay, h) < 0) goto out;
    if (round || !bursts(r, c, n, p.row, h, alone)) break;
    for (int j = 0; j < n; j++) {                       /* the gain and noise again, now that it is known where */
      double a = alone[j] * r->energy;
      if (alone[j] > 0) for (int i = 0; i < T; i++) { ga[j * T + i] = (float)alone[j]; v[j * T + i] = (float)(r->s2 + 0.05 * a * a * 2 / T); }
    }
  }
  double most = 0;
  for (int a = 0; a < n + 2;) {                         /* the strongest run of units with hiss by itself */
    int b = a;
    double s = 0;
    for (; b < n + 2 && alone[b] > 0; b++) s += alone[b] * alone[b];
    if (b > a && s > most) { most = s; g->burst_end = b; g->burst_units = (b - a) / UNIT; }
    a = b + 1;
  }
  const double k0 = r->energy * sqrt(2.0 / T);
  for (int k = 0; k < (int)all; k++) {
    double w = (double)ga[k] / v[k] * k0, a = ga[k] * k0;
    nasc_cpx q = mul(c[k], h[k % T]);
    int known = KNOWN_AT(k);
    g->m[k] = (nasc_cpx){q.r * w, q.i * w};
    g->w[k] = a * a / v[k];
    x[k] = known ? g->m[k] : (nasc_cpx){0, 0};
    kw[k] = known ? g->w[k] : 0;
  }
  if (fit(x, kw, n, gain, unsure, &g->evidence) < 0) goto out;
  soft_bits(g, gain, unsure);
  ok = 1;
out:
  free(c); free(x); free(gain); free(unsure); free(alone); free(kw); free(e);
  if (ok < 0) free_reading(g);
  return ok;
}

/* The same cells again with the data as further known cells. expected [slots][stride]: what each bit should be, from -1
 * to 1, by anything but the cell itself */
int nasc_rx_reread(nasc_rx *r, const float *expected, int stride) {
  reading *g = &r->got;
  size_t all = (size_t)g->slots * T;
  nasc_cpx *m = malloc(sizeof *m * all), *gain = malloc(sizeof *gain * all);
  double *w = malloc(sizeof *w * all), *unsure = malloc(sizeof *unsure * all), ev;
  int ok = -1;
  if (!m || !gain || !w || !unsure) goto out;
  for (int j = 0; j < g->slots; j++) {
    const float *b = expected + (size_t)j * stride;
    for (int i = 0; i < T; i++) {
      size_t k = (size_t)j * T + i;
      nasc_cpx s = {1, 0};
      if (!nasc_known[(g->row + j) % P][i]) { s = (nasc_cpx){b[0] * M_SQRT1_2, b[1] * M_SQRT1_2}; b += 2; }
      m[k] = mul(g->m[k], (nasc_cpx){s.r, -s.i});
      w[k] = g->w[k] * sq(s);
    }
  }
  if (fit(m, w, g->slots, gain, unsure, &ev) < 0) goto out;
  for (size_t k = 0; k < all; k++) {            /* no cell helps to read itself */
    double own = w[k] * unsure[k];
    if (own > 0.95) own = 0.95;
    gain[k].r = (gain[k].r - unsure[k] * m[k].r) / (1 - own);
    gain[k].i = (gain[k].i - unsure[k] * m[k].i) / (1 - own);
    unsure[k] /= 1 - own;
  }
  soft_bits(g, gain, unsure);
  ok = 1;
out:
  free(m); free(gain); free(w); free(unsure);
  return ok;
}

/* ------------------------------------------------------------------ the whole reading */

/* analytic and quarter-rate audio from one spectrum */
static int load(nasc_rx *r, const double *pcm, int n) {
  const int m = n + mod(-n, THIN), q = m / THIN;
  r->n = n;
  r->n_thin = q;
  r->turned_df = 0;
  r->a = calloc(m, sizeof *r->a);
  r->thin = malloc(sizeof *r->thin * q);
  r->turned = malloc(sizeof *r->turned * q);
  r->power = malloc(sizeof *r->power * (n + 1));
  nasc_cpx *f = calloc(q, sizeof *f);
  int ok = -1;
  if (!r->a || !r->thin || !r->turned || !r->power || !f) goto out;
  for (int i = 0; i < n; i++) r->a[i].r = pcm[i];
  if (nasc_fft(r->a, m, 0) < 0) goto out;
  for (int k = 1; k < m; k++) {
    if (k > m / 2) r->a[k] = (nasc_cpx){0, 0};
    else if (k < m / 2) { r->a[k].r *= 2; r->a[k].i *= 2; }
  }
  for (int k = 0; k < m / 2 && k * (double)SR / m < 3500; k++) { f[k % q].r += r->a[k].r; f[k % q].i += r->a[k].i; }
  if (nasc_fft(f, q, 1) < 0 || nasc_fft(r->a, m, 1) < 0) goto out;
  for (int k = 0; k < q; k++) {
    nasc_cpx v = mul(f[k], cis(-2 * M_PI * (k * 3 % 8) / 8));   /* 1500 Hz at 4 kHz: 3/8 of a turn a sample */
    r->thin[k] = (cf){(float)(v.r / THIN), (float)(v.i / THIN)};
  }
  r->power[0] = 0;
  for (int i = 0; i < n; i++) {
    double y = 0;
    for (int k = imax(0, i + 160 - n + 1); k < 321 && k <= i + 160; k++) y += nasc_band[k] * pcm[i + 160 - k];
    r->power[i + 1] = r->power[i] + y * y;
  }
  ok = 1;
out:
  free(f);
  return ok;
}

int nasc_rx_read(nasc_rx *r, const double *pcm, int n, nasc_progress tell) {
  place p[DOUBTFUL + BURST_PLACES];
  int slots = n / SLOT, count, ok = -1;
  double *lev = malloc(sizeof *lev * 2 * (slots + 1)), band = 0, rms = 0;
  free_reading(&r->got);
  drop_audio(r);
  r->tell = tell;
  r->slots = slots - 2;
  r->peak = 0;
  if (slots < 4) { free(lev); return 0; }
  if (!lev || load(r, pcm, n) < 0) goto out;
  /* the static's level, read off the quietest slots; never under 4 % of the rest, for clean takes */
  for (int j = 0; j < slots; j++) {
    int c = j * SLOT + 256;
    lev[j] = (r->power[imin(c + 512, n)] - r->power[imax(c - 512, 0)]) / 1024;
    rms += lev[j] / slots;
  }
  for (int k = 0; k < 321; k++) band += nasc_band[k] * nasc_band[k];
  double *s = lev + slots, at = 0.05 * (slots - 1);
  memcpy(s, lev, sizeof *s * slots);
  qsort(s, slots, sizeof *s, by_value);
  r->sigma = sqrt((s[(int)at] + (at - (int)at) * (s[imin((int)at + 1, slots - 1)] - s[(int)at])) / band / 0.8);
  rms = sqrt(rms / band);
  if (r->sigma < 0.04 * rms) r->sigma = 0.04 * rms;
  r->s2 = 4 * r->sigma * r->sigma * r->energy + 1e-20;
  if (rms < 1e-9) { ok = 0; goto out; }
  count = acquire(r, p + BURST_PLACES, &r->peak);
  if (count < 0) goto out;
  int first = BURST_PLACES;
  if (r->peak >= CLEAR_PEAK) count = 1;
  else {                                        /* each of the best few is read, and the evidence decides */
    place b[BURST_PLACES];
    int got = find_burst(r, lev, b);
    if (got < 0) goto out;
    first -= got;
    memcpy(p + first, b, sizeof *b * got);
    count += got;
  }
  for (int i = 0; i < count; i++) {
    reading g;
    if (read_at(r, p[first + i], &g) < 0) goto out;
    if (!r->got.llr || g.evidence > r->got.evidence) { free_reading(&r->got); r->got = g; }
    else free_reading(&g);
    if (tell) tell(0.72 + 0.23 * (i + 1) / count);
  }
  ok = r->got.slots;
out:
  free(lev);
  drop_audio(r);
  return ok;
}
