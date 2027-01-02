/* Complex FFT of any length: kiss_fft where the length has small factors, Bluestein's way round where not,
 * so that lengths, and with them the results, are the Python's. SPDX-License-Identifier: MIT */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "nasc.h"
#include "kiss_fft.h"           /* built with kiss_fft_scalar=double */

typedef char same_size[sizeof(kiss_fft_cpx) == sizeof(nasc_cpx) ? 1 : -1];

static int smooth(int n) {
  static const int p[] = {2, 3, 5, 7, 11, 13};
  for (int i = 0; i < 6; i++) while (n % p[i] == 0) n /= p[i];
  return n == 1;
}

static int direct(nasc_cpx *x, int n, int inv) {
  kiss_fft_cfg c = kiss_fft_alloc(n, inv, 0, 0);
  nasc_cpx *t = malloc(sizeof *t * n);
  if (!c || !t) { free(c); free(t); return -1; }
  kiss_fft(c, (kiss_fft_cpx *)x, (kiss_fft_cpx *)t);
  memcpy(x, t, sizeof *t * n);
  free(t);
  free(c);
  return 1;
}

static nasc_cpx mul(nasc_cpx a, nasc_cpx b) { return (nasc_cpx){a.r * b.r - a.i * b.i, a.r * b.i + a.i * b.r}; }

static int bluestein(nasc_cpx *x, int n, int inv) {
  int m = 1, ok = -1;
  while (m < 2 * n - 1) m *= 2;
  nasc_cpx *w = malloc(sizeof *w * n), *a = calloc(m, sizeof *a), *b = calloc(m, sizeof *b);
  if (!w || !a || !b) goto out;
  for (int k = 0; k < n; k++) {
    double p = M_PI * (double)((int64_t)k * k % (2 * (int64_t)n)) / n;
    w[k] = (nasc_cpx){cos(p), inv ? sin(p) : -sin(p)};
    a[k] = mul(x[k], w[k]);
    b[k] = (nasc_cpx){w[k].r, -w[k].i};
    if (k) b[m - k] = b[k];
  }
  if (direct(a, m, 0) < 0 || direct(b, m, 0) < 0) goto out;
  for (int k = 0; k < m; k++) a[k] = mul(a[k], b[k]);
  if (direct(a, m, 1) < 0) goto out;
  for (int k = 0; k < n; k++) {
    x[k] = mul(a[k], w[k]);
    x[k].r /= m;
    x[k].i /= m;
  }
  ok = 1;
out:
  free(w);
  free(a);
  free(b);
  return ok;
}

int nasc_fft(nasc_cpx *x, int n, int inv) {
  if (n < 1) return -1;
  int ok = smooth(n) ? direct(x, n, inv) : bluestein(x, n, inv);
  if (ok > 0 && inv)
    for (int k = 0; k < n; k++) { x[k].r /= n; x[k].i /= n; }
  return ok;
}
