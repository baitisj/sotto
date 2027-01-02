/* C2: polar blocks interleaved over the hiss's places. Port of c2_fec/polar.py (the exact rule), framing.py and
 * interleave.py, for messages of one stream read with a known pattern row. SPDX-License-Identifier: MIT */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "nasc.h"

#define COLS NASC_COLS
#define HISS NASC_BITS
#define STEP 32
#define FIRST 32
#define LAST 64
#define CRC_BITS 16
#define GROUP_MAX 4
#define MIN_SLOTS 32             /* per block */
#define SPAN_MAX 448
#define NMAX 4096
#define KMAX (8 * NASC_MAX_BLOCK + CRC_BITS)
#define FIRST_BAR 3.5            /* bits of surprise that confirm a group by one block */
#define GROUP_BAR 1.0            /* ... and for the others in it */
#define MIN_INFO 72.0
#define Z_MEDIUM 2.5
#define Z_STRONG 4.0
#define TRIALS 4                 /* per 12 s */

static const uint8_t SIZES[] = {8, 12, 16, 20, 24, 26, 28, 30, 32, 34, 36, 38, 40, 42, 44, 46, 48, 50, 52, 54, 56, 58, 60, 62, 64};
#define N_SIZES ((int)sizeof SIZES)

/* ------------------------------------------------------------------ polar code */

static int ilog2(int n) { int m = 0; while (n >> (m + 1)) m++; return m; }

typedef struct { double w; int i; } rank;
static int by_rank(const void *a, const void *b) {
  const rank *x = a, *y = b;
  return x->w < y->w ? -1 : x->w > y->w ? 1 : x->i - y->i;
}

/* is[i]: input i holds information. The k most reliable by polarization weight */
static void info_set(int n, int k, uint8_t *is) {
  static rank r[NMAX];
  int m = ilog2(n);
  for (int i = 0; i < n; i++) {
    double w = 0;
    for (int j = 0; j < m; j++) if (i >> j & 1) w += pow(2.0, j / 4.0);
    r[i] = (rank){w, i};
  }
  qsort(r, n, sizeof *r, by_rank);
  memset(is, 0, n);
  for (int i = n - k; i < n; i++) is[r[i].i] = 1;
}

int nasc_polar_encode(const uint8_t *info, int k, uint8_t *x, int n) {
  static uint8_t is[NMAX];
  if (n > NMAX || (n & (n - 1)) || k > n) return -1;
  info_set(n, k, is);
  for (int i = 0, j = 0; i < n; i++) x[i] = is[i] ? info[j++] : 0;
  for (int half = 1; half < n; half *= 2)
    for (int a = 0; a < n; a += 2 * half)
      for (int i = a; i < a + half; i++) x[i] ^= x[i + half];
  return 1;
}

/* ln(1 + e^-x) for x >= 0, from a table: off by 1e-5 at most */
#define LT 64
static float soft_tab[16 * LT + 2];
static inline float soft1(float x) {
  x *= LT;
  if (!(x < 16 * LT)) return 0;
  int i = (int)x;
  return soft_tab[i] + (x - i) * (soft_tab[i + 1] - soft_tab[i]);
}
static inline float pen(float d) { return d > 0 ? d + soft1(d) : soft1(-d); }        /* ln(1 + e^d) */
static inline float check(float a, float b) {
  float x = fabsf(a), y = fabsf(b), m = x < y ? x : y;
  if ((a < 0) != (b < 0)) m = -m;
  return m + soft1(fabsf(a + b)) - soft1(fabsf(a - b));
}

typedef struct { float cost; int i; } guess;
static int by_cost(const void *a, const void *b) {
  const guess *x = a, *y = b;
  return x->cost < y->cost ? -1 : x->cost > y->cost ? 1 : x->i - y->i;
}
/* puts the `keep` cheapest of g[0 .. n) first */
static void cheapest(guess *g, int n, int keep) {
  int lo = 0, hi = n - 1;
  while (lo < hi) {
    float p = g[(lo + hi) / 2].cost;
    int i = lo, j = hi;
    while (i <= j) {
      while (g[i].cost < p) i++;
      while (g[j].cost > p) j--;
      if (i <= j) { guess t = g[i]; g[i++] = g[j]; g[j--] = t; }
    }
    if (keep - 1 <= j) hi = j;
    else if (keep - 1 >= i) lo = i;
    else return;
  }
}

/* Level s of the tree works on groups of 2^s. A path's values at a level are found through a reference, so splitting a
 * path copies references and no values. All paths write a level at the same time, so nobody's values are overwritten. */
int nasc_polar_decode(const float *soft, int n, int k, int width, uint8_t *out) {
  int m = ilog2(n), paths = 1, done = 0, ok = -1;
  if (n > NMAX || (n & (n - 1)) || k > n || width < 1) return -1;
  for (int i = 0; i <= 16 * LT + 1; i++) soft_tab[i] = log1p(exp(-(double)i / LT));
  uint8_t *is = malloc(n), *left = malloc((size_t)width * n), *x = malloc((size_t)width * n), *bits = malloc((size_t)k * width);
  float *llr = malloc(sizeof *llr * (size_t)width * n), *top = malloc(sizeof *top * n), *cost = calloc(width, sizeof *cost);
  int *ref = calloc((size_t)(2 * m + 2) * width, sizeof *ref), *tmp = malloc(sizeof *tmp * width);
  int16_t *from = malloc(sizeof *from * (size_t)k * width);
  guess *g = malloc(sizeof *g * 2 * width);
  if (!is || !left || !x || !bits || !llr || !top || !cost || !ref || !tmp || !from || !g) goto out;
  int *rl = ref, *rb = ref + (size_t)(m + 1) * width;
  /* level s < m starts at width * (2^s - 1) */
#define AT(s) ((size_t)width * ((1 << (s)) - 1))
  info_set(n, k, is);
  for (int i = 0; i < n; i++) top[i] = -soft[i];                  /* inside, above 0 favours 0 */
  for (int i = 0; i < n; i++) {
    int s = m;
    if (i) {
      s = 0;
      while (!(i >> s & 1)) s++;
      int h = 1 << s;
      for (int p = 0; p < paths; p++) {
        const float *a = s + 1 == m ? top : llr + AT(s + 1) + (size_t)rl[(s + 1) * width + p] * 2 * h;
        const uint8_t *u = left + AT(s) + (size_t)rb[s * width + p] * h;
        float *d = llr + AT(s) + (size_t)p * h;
        for (int j = 0; j < h; j++) d[j] = u[j] ? a[j + h] - a[j] : a[j + h] + a[j];
      }
      for (int p = 0; p < paths; p++) rl[s * width + p] = p;
    }
    while (s-- > 0) {
      int h = 1 << s;
      for (int p = 0; p < paths; p++) {
        const float *a = s + 1 == m ? top : llr + AT(s + 1) + (size_t)rl[(s + 1) * width + p] * 2 * h;
        float *d = llr + AT(s) + (size_t)p * h;
        for (int j = 0; j < h; j++) d[j] = check(a[j], a[j + h]);
      }
      for (int p = 0; p < paths; p++) rl[s * width + p] = p;
    }
    const float *d = llr;                                           /* level 0, just written: path p at p */
    if (!is[i]) {
      for (int p = 0; p < paths; p++) { cost[p] += pen(-d[p]); x[(size_t)p * n] = 0; }
    } else {
      int keep = 2 * paths > width ? width : 2 * paths;
      for (int p = 0; p < paths; p++) {
        g[p] = (guess){cost[p] + pen(-d[p]), p};
        g[p + paths] = (guess){cost[p] + pen(d[p]), p + paths};
      }
      if (keep < 2 * paths) cheapest(g, 2 * paths, keep);
      for (int q = 0; q < keep; q++) {
        cost[q] = g[q].cost;
        from[(size_t)done * width + q] = g[q].i % paths;
        x[(size_t)q * n] = bits[(size_t)done * width + q] = g[q].i >= paths;
      }
      const int16_t *f = from + (size_t)done * width;
      for (int t = 0; t < 2 * m + 2; t++) {
        int *r = ref + (size_t)t * width;
        for (int q = 0; q < keep; q++) tmp[q] = r[f[q]];
        memcpy(r, tmp, sizeof *r * keep);
      }
      paths = keep;
      done++;
    }
    for (s = 0; i >> s & 1; s++) {
      int h = 1 << s;
      for (int p = 0; p < paths; p++) {
        uint8_t *v = x + (size_t)p * n;
        const uint8_t *u = left + AT(s) + (size_t)rb[s * width + p] * h;
        memcpy(v + h, v, h);
        for (int j = 0; j < h; j++) v[j] ^= u[j];
      }
    }
    if (s < m)
      for (int p = 0; p < paths; p++) {
        memcpy(left + AT(s) + ((size_t)p << s), x + (size_t)p * n, (size_t)1 << s);
        rb[s * width + p] = p;
      }
  }
  for (int p = 0; p < paths; p++) g[p] = (guess){cost[p], p};
  qsort(g, paths, sizeof *g, by_cost);
  for (int q = 0; q < paths; q++)
    for (int j = k - 1, p = g[q].i; j >= 0; j--) {
      out[(size_t)q * k + j] = bits[(size_t)j * width + p];
      p = from[(size_t)j * width + p];
    }
  ok = paths;
out:
  free(is); free(left); free(x); free(bits); free(llr); free(top); free(cost); free(ref); free(tmp); free(from); free(g);
  return ok;
}

/* ------------------------------------------------------------------ blocks */

static int crc16(const uint8_t *bits, int n) {
  int r = 0xFFFF;
  for (int i = 0; i < n; i++) r = ((r << 1) & 0xFFFF) ^ ((r >> 15 ^ bits[i]) & 1 ? 0x1021 : 0);
  return r;
}

static int info_bits(int size) { return 8 * size + CRC_BITS; }

int nasc_coded(int size, int n) {
  while (n > 1024 && n / 2 >= 7 * info_bits(size)) n /= 2;
  return n;
}

int nasc_block_size(int len) {
  int best = 0, cost = 0;
  for (int i = 0; i < N_SIZES; i++) {
    int c = info_bits(SIZES[i]) * ((len + SIZES[i] - 1) / SIZES[i]);
    if (!best || c < cost) { best = SIZES[i]; cost = c; }
  }
  return best;
}

static void frame(const uint8_t *data, int len, int size, int marks, uint8_t *bits) {
  for (int i = 0; i < 8 * size; i++) bits[i] = i / 8 < len ? data[i / 8] >> (7 - i % 8) & 1 : 0;
  int c = crc16(bits, 8 * size) ^ (size - len) ^ marks;
  for (int i = 0; i < CRC_BITS; i++) bits[8 * size + i] = c >> (CRC_BITS - 1 - i) & 1;
}

/* the payload's length, or 0 when the checksum says no */
static int unframe(const uint8_t *bits, int size, int *marks, uint8_t *data) {
  int got = 0;
  for (int i = 0; i < CRC_BITS; i++) got = got << 1 | bits[8 * size + i];
  int x = crc16(bits, 8 * size) ^ got, pad;
  *marks = x & (FIRST | LAST);
  pad = x ^ *marks;
  if (pad >= (size < FIRST ? size : FIRST)) return 0;
  for (int i = 0; i < size; i++) {
    data[i] = 0;
    for (int b = 0; b < 8; b++) data[i] = data[i] << 1 | bits[8 * i + b];
    if (i >= size - pad && data[i]) return 0;
  }
  return size - pad;
}

/* how sure it is that this block was sent, in bits beyond what noise would give (framing.surprise) */
static double surprise(const float *s, const uint8_t *coded, int n, int k) {
  double top = 1e-9, total = 0, lo = -7, hi = 7, lc = 0;
  for (int i = 0; i < n; i++) if (fabs(s[i]) > top) top = fabs(s[i]);
  for (int i = 0; i < n; i++) total += s[i] / top * (coded[i] ? 1 : -1);
  for (int r = 0; r < 24; r++) {
    double mid = (lo + hi) / 2, t = exp(mid), sum = 0;
    for (int i = 0; i < n; i++) { double a = fabs(s[i]) / top; sum += a * tanh(t * a); }
    if (sum < total) lo = mid; else hi = mid;
  }
  double t = exp(lo);
  for (int i = 0; i < n; i++) { double a = t * fabs(s[i]) / top; lc += log1p(exp(-2 * a)) + a - M_LN2; }
  return (t * total - lc) / M_LN2 - k;
}

/* ------------------------------------------------------------------ places */

static int stride_of(int n) {
  int s = (int)floor(n * 0.6180339887 + 0.5);
  for (;; s++) { int a = s, b = n; while (b) { int t = a % b; a = b; b = t; } if (a == 1) return s; }
}

/* at[place] = block * n + coded bit, for span * COLS places */
static void layout(int span, int g, int n, int *at) {
  int st = stride_of(n);
  for (int b = 0; b < g; b++) {
    int64_t k = 0;
    for (int part = 0; part < 2; part++)
      for (int s = 0; s < span; s++)
        for (int c = part ? HISS : 0; c < (part ? COLS : HISS); c++)
          if ((s + c) % g == b) at[s * COLS + c] = b * n + (int)(k++ * st % n);
  }
}

static void whitening(int span, int g, int size, uint8_t *w) {
  uint32_t v = 0x49000000u | (uint32_t)size << 17 | (uint32_t)span << 8 | (uint32_t)g;
  for (int i = 0; i < span * COLS; i++) {
    if (i % 32 == 0) { v ^= v << 13; v ^= v >> 17; v ^= v << 5; }
    w[i] = v >> (31 - i % 32) & 1;
  }
}

/* soft values of the group's blocks, one after the other; w NULL: the power pw of each instead, signs and all */
static void gather(const float *llr, int a, int span, int g, int n, const int *at, const uint8_t *w, int pw, double *out) {
  const float *v = llr + (size_t)a * COLS;
  memset(out, 0, sizeof *out * g * n);
  for (int i = 0; i < span * COLS; i++) {
    double x = v[i];
    if (x == 0) continue;
    if (w) out[at[i]] += w[i] ? -x : x;
    else out[at[i]] += pw == 2 ? x * x : x * x * x * x;
  }
}

static double information(const double *s, int n) {
  double t = 0;
  for (int i = 0; i < n; i++) {
    double a = fabs(s[i]) < 50 ? fabs(s[i]) : 50, e = exp(-a);
    t += 1 - (log1p(e) + a * e / (1 + e)) / M_LN2;
  }
  return t;
}

/* ------------------------------------------------------------------ sender */

int nasc_plan(const double *weights, int n_slots, int n_blocks, nasc_group *out) {
  int units = n_slots / STEP, cap = units < n_blocks ? units : n_blocks;
  if (units <= 0 || cap <= 0) return 0;
  double *cum = calloc(units + 1, sizeof *cum), *worst = malloc(sizeof *worst * (units + 1) * (cap + 1));
  int *best = malloc(sizeof *best * 2 * (units + 1) * (cap + 1)), *came = malloc(sizeof *came * 2 * (units + 1) * (cap + 1));
  int count = -1;
  if (!cum || !worst || !best || !came) goto out;
#define W(t, k) worst[(t) * (cap + 1) + (k)]
#define B(t, k) (best + 2 * ((t) * (cap + 1) + (k)))
#define C(t, k) (came + 2 * ((t) * (cap + 1) + (k)))
  for (int u = 0; u < units; u++) {
    cum[u + 1] = cum[u];
    for (int i = 0; i < STEP; i++) { double w = weights[u * STEP + i]; cum[u + 1] += w > 0 ? w : 0; }
  }
  for (int i = 0; i < (units + 1) * (cap + 1); i++) { worst[i] = -1; best[2 * i] = 1; }
  W(0, 0) = 1e300;
  for (int t = 0; t < units; t++)
    for (int k = 0; k < cap; k++) {
      if (W(t, k) < 0) continue;
      for (int du = 1; du * STEP <= SPAN_MAX && t + du <= units; du++)
        for (int g = 1; g <= GROUP_MAX && g <= du && k + g <= cap; g++) {
          double v = (cum[t + du] - cum[t]) / g;
          if (W(t, k) < v) v = W(t, k);
          if (v > W(t + du, k + g)) W(t + du, k + g) = v;
        }
    }
  int m = cap, end = 0;
  for (; m > 0; m--) {
    end = 0;
    for (int t = 1; t <= units; t++) if (W(t, m) > W(end, m)) end = t;
    if (W(end, m) >= 0) break;
  }
  count = 0;
  if (!m) goto out;
  double floor_ = W(end, m);
  B(0, 0)[0] = 0;
  B(0, 0)[1] = 1000000000;
  for (int t = 0; t < units; t++)                       /* fewest groups, then the widest shortest span */
    for (int k = 0; k < m; k++) {
      if (B(t, k)[0] > 0) continue;
      for (int du = 1; du * STEP <= SPAN_MAX && t + du <= end; du++)
        for (int g = 1; g <= GROUP_MAX && g <= du && k + g <= m; g++) {
          if ((cum[t + du] - cum[t]) / g < floor_ - 1e-9) continue;
          int a = B(t, k)[0] - 1, s = B(t, k)[1] < du * STEP ? B(t, k)[1] : du * STEP, *to = B(t + du, k + g);
          if (to[0] > 0 || a > to[0] || (a == to[0] && s > to[1])) {
            to[0] = a;
            to[1] = s;
            C(t + du, k + g)[0] = du;
            C(t + du, k + g)[1] = g;
          }
        }
    }
  for (int t = end, k = m; k;) {
    int du = C(t, k)[0], g = C(t, k)[1];
    t -= du;
    k -= g;
    out[count++] = (nasc_group){t * STEP, du * STEP, g};
  }
  for (int i = 0; i < count / 2; i++) { nasc_group t = out[i]; out[i] = out[count - 1 - i]; out[count - 1 - i] = t; }
out:
  free(cum); free(worst); free(best); free(came);
  return count;
}

int nasc_plan_burst(int end, int n_blocks, int each, nasc_group *out) {
  int at = end - n_blocks * each, c = 0;
  for (int k = 0; k < n_blocks; k += GROUP_MAX) {
    int g = n_blocks - k < GROUP_MAX ? n_blocks - k : GROUP_MAX, span = k ? g * each : SPAN_MAX;
    out[c++] = (nasc_group){at + g * each - span, span, g};
    at += g * each;
  }
  return c;
}

int nasc_fec_encode(const uint8_t *msg, int len, const nasc_group *gr, int n_groups, int coded_bits, int n_slots, uint8_t *bits) {
  static uint8_t info[KMAX], coded[GROUP_MAX * NMAX];
  int size = nasc_block_size(len), n = nasc_coded(size, coded_bits), need = (len + size - 1) / size, sent = 0;
  int *at = malloc(sizeof *at * SPAN_MAX * COLS);
  uint8_t *w = malloc(SPAN_MAX * COLS);
  if (!at || !w) { free(at); free(w); return -1; }
  for (int i = 0; i < n_groups; i++) sent += gr[i].blocks;
  memset(bits, 0, (size_t)n_slots * COLS);
  for (int i = 0, k = 0; i < n_groups; i++) {
    nasc_group g = gr[i];
    int marks = (i == 0 ? FIRST : 0) | (i == n_groups - 1 && sent == need ? LAST : 0);
    for (int b = 0; b < g.blocks; b++, k++) {
      int from = k * size, l = len - from < size ? len - from : size;
      frame(msg + from, l, size, marks, info);
      nasc_polar_encode(info, info_bits(size), coded + b * n, n);
    }
    layout(g.span, g.blocks, n, at);
    whitening(g.span, g.blocks, size, w);
    for (int s = 0; s < g.span; s++) {
      int j = g.start + s;
      if (j >= 0 && j < n_slots)
        for (int c = 0; c < COLS; c++) bits[j * COLS + c] = coded[at[s * COLS + c]] ^ w[s * COLS + c];
    }
  }
  free(at);
  free(w);
  return sent;
}

/* ------------------------------------------------------------------ receiver */

typedef struct { double z; int a, s, g, size; } place;
typedef struct { int tried, ok, len, marks; double margin; uint8_t data[NASC_MAX_BLOCK]; } attempt;

static int by_z(const void *a, const void *b) {
  const place *x = a, *y = b;
  if (x->z != y->z) return x->z < y->z ? 1 : -1;
  if (x->a != y->a) return y->a - x->a;
  if (x->s != y->s) return y->s - x->s;
  if (x->g != y->g) return y->g - x->g;
  return y->size - x->size;
}

/* where a group may be, by how well the places that repeat a coded bit agree: the likeliest first */
static int places(const nasc_fec *f, const float *llr, int n, int row, place **out) {
  int cap = 1024, count = 0, seen[3];
  place *c = malloc(sizeof *c * cap);
  int *at[3] = {0};
  uint8_t *w = malloc((size_t)N_SIZES * SPAN_MAX * COLS);
  double *one = malloc(sizeof *one * GROUP_MAX * NMAX), *two = malloc(sizeof *two * GROUP_MAX * NMAX);
  for (int i = 0; i < 3; i++) at[i] = malloc(sizeof(int) * SPAN_MAX * COLS);
  if (!c || !w || !one || !two || !at[0] || !at[1] || !at[2]) { count = -1; goto out; }
  for (int span = STEP; span <= SPAN_MAX && span <= n; span += STEP)
    for (int g = 1; g <= GROUP_MAX && span >= MIN_SLOTS * g; g++) {
      int ready = 0;
      for (int a = f->n_only >= 0 ? 0 : ((-row) % STEP + STEP) % STEP; a + span <= n; a += f->n_only >= 0 ? 1 : STEP) {
        if (f->n_only >= 0) {
          int in = 0;
          for (int i = 0; i < f->n_only; i++) in |= f->only[i].start == a && f->only[i].span == span && f->only[i].blocks == g;
          if (!in) continue;
        }
        int any = 0;
        for (const float *p = llr + (size_t)a * COLS, *e = p + span * COLS; p < e && !any; p++) any = *p != 0;
        if (!any) continue;
        if (!ready) {
          for (int i = 0; i < 3; i++) if ((1024 << i) <= f->coded_bits) layout(span, g, 1024 << i, at[i]);
          for (int i = 0; i < N_SIZES; i++) whitening(span, g, SIZES[i], w + (size_t)i * SPAN_MAX * COLS);
          ready = 1;
        }
        double mean[3], stray[3];
        seen[0] = seen[1] = seen[2] = 0;
        for (int i = 0; i < N_SIZES; i++) {
          int bits = nasc_coded(SIZES[i], f->coded_bits), l = ilog2(bits) - 10;
          double most = 0, sum = 0;
          gather(llr, a, span, g, bits, at[l], w + (size_t)i * SPAN_MAX * COLS, 1, one);
          for (int b = 0; b < g; b++) { double x = information(one + b * bits, bits); if (x > most) most = x; }
          if (most < MIN_INFO) continue;
          if (!seen[l]) {                       /* what the coherence comes to by chance, and how far it strays */
            double t2 = 0, sq = 0, t4 = 0;
            gather(llr, a, span, g, bits, at[l], 0, 2, two);
            for (int j = 0; j < g * bits; j++) { t2 += two[j]; sq += two[j] * two[j]; }
            for (const float *p = llr + (size_t)a * COLS, *e = p + span * COLS; p < e; p++) { double x = *p; t4 += x * x * x * x; }
            mean[l] = t2;
            stray[l] = sqrt(2 * (sq - t4) > 0 ? 2 * (sq - t4) : 0);
            seen[l] = 1;
          }
          for (int j = 0; j < g * bits; j++) sum += one[j] * one[j];
          if (count == cap) {
            place *t = realloc(c, sizeof *c * (cap *= 2));
            if (!t) { count = -1; goto out; }
            c = t;
          }
          c[count++] = (place){stray[l] > 0 ? (sum - mean[l]) / stray[l] : 0, a, span, g, SIZES[i]};
        }
      }
    }
  qsort(c, count, sizeof *c, by_z);
out:
  free(w); free(one); free(two);
  for (int i = 0; i < 3; i++) free(at[i]);
  if (count < 0) { free(c); c = 0; }
  *out = c;
  return count;
}

/* polar-decodes one block */
static int attempt_block(const double *soft, int n, int size, int width, attempt *t) {
  int k = info_bits(size), marks, len;
  uint8_t data[NASC_MAX_BLOCK], *out = malloc((size_t)width * k), *coded = malloc(n);
  float *s = malloc(sizeof *s * n);
  int count = -1;
  if (out && coded && s) {
    for (int i = 0; i < n; i++) s[i] = (float)soft[i];
    count = nasc_polar_decode(s, n, k, width, out);
  }
  memset(t, 0, sizeof *t);
  t->tried = 1;
  for (int q = 0; q < count; q++) {
    if (!(len = unframe(out + (size_t)q * k, size, &marks, data))) continue;
    nasc_polar_encode(out + (size_t)q * k, k, coded, n);
    double m = surprise(s, coded, n, k);
    if (!t->ok || m > t->margin) {
      t->ok = 1;
      t->margin = m;
      t->len = len;
      t->marks = marks;
      memcpy(t->data, data, size);
    }
  }
  free(out); free(coded); free(s);
  return count < 0 ? -1 : 1;
}

static void keep(nasc_fec *f, const attempt *t, int a, int s, int g, int order, int size) {
  if (f->n_found == NASC_MAX_PACKETS) return;
  nasc_found *x = &f->found[f->n_found++];
  *x = (nasc_found){.start = a, .end = a + s, .blocks = g, .order = order, .size = size, .len = t->len, .marks = t->marks, .margin = t->margin};
  memcpy(x->data, t->data, size);
}

static int by_slot(const void *a, const void *b) {
  const nasc_found *x = a, *y = b;
  return x->start != y->start ? x->start - y->start : x->order - y->order;
}

typedef struct {
  nasc_fec *f;
  const float *llr;
  uint8_t *covered, *w;
  int *at;
  double *soft;
  int left;
} search;

/* tries up to `most` more blocks of a place. 1: more could be tried later; -1: out of memory */
static int probe(search *q, const place *c, attempt *t, int most) {
  int n = nasc_coded(c->size, q->f->coded_bits), sure = 0, good = 0, took = 0;
  double info[GROUP_MAX];
  if (q->left <= 0) return 0;
  for (int i = c->a; i < c->a + c->s; i++) if (q->covered[i]) return 0;
  if (most > q->left) most = q->left;
  layout(c->s, c->g, n, q->at);
  whitening(c->s, c->g, c->size, q->w);
  gather(q->llr, c->a, c->s, c->g, n, q->at, q->w, 1, q->soft);
  for (int b = 0; b < c->g; b++) info[b] = information(q->soft + b * n, n);
  for (; took < most; took++) {
    int b = -1;
    for (int j = 0; j < c->g; j++) if (!t[j].tried && (b < 0 || info[j] > info[b])) b = j;
    if (b < 0) break;
    if (attempt_block(q->soft + b * n, n, c->size, q->f->list_size, &t[b]) < 0) return -1;
  }
  if (!took) return 0;
  for (int b = 0; b < c->g; b++) if (t[b].ok) { sure |= t[b].margin >= FIRST_BAR; good += t[b].margin >= GROUP_BAR; }
  if (sure || good > 1) {
    for (int b = 0; b < c->g; b++) {
      if (!t[b].tried && attempt_block(q->soft + b * n, n, c->size, q->f->list_size, &t[b]) < 0) return -1;
      if (t[b].ok && t[b].margin >= GROUP_BAR) keep(q->f, &t[b], c->a, c->s, c->g, b, c->size);
    }
    memset(q->covered + c->a, 1, c->s);
    return 0;
  }
  q->left -= took;                      /* only what comes to nothing counts, so a long message may take many */
  for (int b = 0; b < c->g; b++) if (!t[b].tried) return 1;
  return 0;
}

/* adds what it finds to f->found */
static int decode(nasc_fec *f, const float *llr, int n, int row) {
  place *c = 0;
  attempt *t = 0;
  uint8_t *again = 0;
  int count, ok = -1, trials = (int)floor(TRIALS * n / 375.0 + 0.5);
  search q = {f, llr, calloc(n, 1), malloc(SPAN_MAX * COLS), malloc(sizeof(int) * SPAN_MAX * COLS), malloc(sizeof(double) * GROUP_MAX * NMAX), 0};
  q.left = trials > TRIALS ? trials : TRIALS;
  if (f->n_only >= 0) {
    q.left = 0;
    for (int i = 0; i < f->n_only; i++) q.left += N_SIZES * f->only[i].blocks;
  }
  if (!q.covered || !q.w || !q.at || !q.soft) goto out;
  count = places(f, llr, n, row, &c);
  if (count < 0) goto out;
  t = calloc((size_t)count * GROUP_MAX + 1, sizeof *t);
  again = calloc(count + 1, 1);
  if (!t || !again) goto out;
  for (int round = 0; round < 2; round++)
    for (int i = 0; i < count && q.left > 0; i++) {
      if (round && !again[i]) continue;
      int r = probe(&q, &c[i], t + (size_t)i * GROUP_MAX, round ? 1 : c[i].z >= Z_STRONG ? c[i].g : c[i].z >= Z_MEDIUM ? 2 : 1);
      if (r < 0) goto out;
      again[i] = r;
    }
  ok = 1;
out:
  free(q.covered); free(q.w); free(q.at); free(q.soft); free(c); free(t); free(again);
  return ok;
}

static int finish(nasc_fec *f) {
  nasc_found *x = f->found;
  int n = f->n_found;
  qsort(x, n, sizeof *x, by_slot);
  f->whole = n > 0;
  for (int i = 0; i < n && f->whole; i += x[i].blocks) {
    int g = x[i].blocks, want = (i == 0 ? FIRST : 0) | (i + g >= n ? LAST : 0);
    if (i + g > n || (i && x[i - 1].end != x[i].start)) { f->whole = 0; break; }
    for (int b = 0; b < g; b++)
      if (x[i + b].start != x[i].start || x[i + b].end != x[i].end || x[i + b].blocks != g || x[i + b].order != b || x[i + b].marks != want)
        f->whole = 0;
  }
  return n;
}

void nasc_fec_init(nasc_fec *f) {
  memset(f, 0, sizeof *f);
  f->coded_bits = 4096;
  f->list_size = 256;
  f->n_only = -1;
}

void nasc_fec_burst(nasc_fec *f, int end, int units) {
  nasc_fec_init(f);
  if (units <= 0) return;
  f->coded_bits = 2048;                 /* a longer code would hold each bit only once */
  f->room_before = SPAN_MAX;
  f->room_after = STEP;                 /* the end is easily cut short */
  f->n_only = 0;
  for (int each = 1; each <= 2; each++) {
    int lost = units % each ? each - units % each : 0;  /* units too few for whole blocks: a fade hid some */
    for (int late = 0; late <= lost; late++) {
      nasc_group g[NASC_MAX_PACKETS];
      int blocks = (units + lost) / each;
      if (blocks > NASC_MAX_PACKETS) blocks = NASC_MAX_PACKETS;
      int n = nasc_plan_burst(end + f->room_before + late * STEP, blocks, each * STEP, g);
      for (int i = 0; i < n; i++) {
        int have = 0;
        for (int j = 0; j < f->n_only; j++)
          have |= f->only[j].start == g[i].start && f->only[j].span == g[i].span && f->only[j].blocks == g[i].blocks;
        if (!have && f->n_only < 256) f->only[f->n_only++] = g[i];
      }
    }
  }
}

/* the slots heard, with room beside them */
static float *roomy(const nasc_fec *f, const float *llr, int n, int *total) {
  *total = f->room_before + n + f->room_after;
  float *g = calloc((size_t)*total * COLS, sizeof *g);
  if (g) memcpy(g + (size_t)f->room_before * COLS, llr, sizeof *g * n * COLS);
  return g;
}

int nasc_fec_decode(nasc_fec *f, const float *llr, int n_slots, int row) {
  int n;
  f->n_found = f->whole = 0;
  float *g = roomy(f, llr, n_slots, &n);
  if (!g) return -1;
  int ok = n < STEP ? 1 : decode(f, g, n, row - f->room_before);
  free(g);
  return ok < 0 ? -1 : finish(f);
}

int nasc_fec_decode_again(nasc_fec *f, const float *llr, int n_slots, int row) {
  int n, ok = -1, had = f->n_found;
  float *g = roomy(f, llr, n_slots, &n);
  int *at = malloc(sizeof *at * SPAN_MAX * COLS);
  uint8_t *w = malloc(SPAN_MAX * COLS);
  double *soft = malloc(sizeof *soft * GROUP_MAX * NMAX);
  if (!g || !at || !w || !soft) goto out;
  for (int i = 0; i < had; i++) {               /* the missing blocks of a group found in part */
    nasc_found x = f->found[i];
    int have = 0, first = 1, span = x.end - x.start, bits = nasc_coded(x.size, f->coded_bits);
    for (int j = 0; j < had; j++)
      if (f->found[j].start == x.start) { have |= 1 << f->found[j].order; first &= j >= i; }
    if (!first || have == (1 << x.blocks) - 1) continue;
    layout(span, x.blocks, bits, at);
    whitening(span, x.blocks, x.size, w);
    gather(g, x.start, span, x.blocks, bits, at, w, 1, soft);
    for (int b = 0; b < x.blocks; b++) {
      attempt t;
      if (have >> b & 1) continue;
      if (attempt_block(soft + b * bits, bits, x.size, f->list_size, &t) < 0) goto out;
      if (t.ok && t.margin >= GROUP_BAR && t.marks == x.marks) keep(f, &t, x.start, span, x.blocks, b, x.size);
    }
  }
  for (int i = 0; i < had; i++)
    memset(g + (size_t)f->found[i].start * COLS, 0, sizeof *g * COLS * (f->found[i].end - f->found[i].start));
  int from = f->n_found, to = from;
  if (decode(f, g, n, row - f->room_before) < 0) goto out;
  for (int i = from; i < f->n_found; i++) {     /* not over what was there */
    int clear = 1;
    for (int j = 0; j < had; j++) clear &= f->found[i].end <= f->found[j].start || f->found[j].end <= f->found[i].start;
    if (clear) f->found[to++] = f->found[i];
  }
  f->n_found = to;
  ok = 1;
out:
  free(g); free(at); free(w); free(soft);
  return ok < 0 ? -1 : finish(f);
}

int nasc_fec_expected(nasc_fec *f, const float *llr, int n_slots, int row, float *out) {
  static uint8_t info[KMAX], coded[NMAX];
  int n, count = -1, any = 0;
  place *c = 0;
  float *g = roomy(f, llr, n_slots, &n), *e = calloc((size_t)(n ? n : 1) * COLS, sizeof *e);
  int *at = malloc(sizeof *at * SPAN_MAX * COLS);
  uint8_t *w = malloc(SPAN_MAX * COLS), *taken = calloc(n ? n : 1, 1);
  double *soft = malloc(sizeof *soft * GROUP_MAX * NMAX);
  if (!g || !e || !at || !w || !taken || !soft) goto out;
  for (int i = 0; i < f->n_found; i++) {        /* sure where a block was found */
    const nasc_found *x = &f->found[i];
    int span = x->end - x->start, bits = nasc_coded(x->size, f->coded_bits);
    frame(x->data, x->len, x->size, x->marks, info);
    nasc_polar_encode(info, info_bits(x->size), coded, bits);
    layout(span, x->blocks, bits, at);
    whitening(span, x->blocks, x->size, w);
    for (int p = 0; p < span * COLS; p++)
      if (at[p] / bits == x->order) e[(size_t)x->start * COLS + p] = (coded[at[p] % bits] ^ w[p]) ? 1 : -1;
    memset(g + (size_t)x->start * COLS, 0, sizeof *g * span * COLS);
  }
  count = places(f, g, n, row - f->room_before, &c);
  for (int i = 0; i < count && c[i].z >= Z_MEDIUM; i++) {       /* elsewhere what the other places of each bit say */
    int bits = nasc_coded(c[i].size, f->coded_bits), busy = 0;
    for (int s = c[i].a; s < c[i].a + c[i].s; s++) busy |= taken[s];
    if (busy) continue;
    memset(taken + c[i].a, 1, c[i].s);
    layout(c[i].s, c[i].g, bits, at);
    whitening(c[i].s, c[i].g, c[i].size, w);
    gather(g, c[i].a, c[i].s, c[i].g, bits, at, w, 1, soft);
    for (int p = 0; p < c[i].s * COLS; p++) {
      size_t q = (size_t)c[i].a * COLS + p;
      if (e[q] == 0) e[q] = (float)tanh(((w[p] ? -soft[at[p]] : soft[at[p]]) - g[q]) / 2);
    }
  }
  memcpy(out, e + (size_t)f->room_before * COLS, sizeof *out * n_slots * COLS);
  for (int i = 0; i < n_slots * COLS && !any; i++) any = i % COLS < HISS && out[i] != 0;
out:
  free(g); free(e); free(at); free(w); free(taken); free(soft); free(c);
  return count < 0 ? -1 : any;
}
