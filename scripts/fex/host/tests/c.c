#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef __x86_64__
#include <emmintrin.h>
#endif
static int compare(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}
static uint64_t data[8192];
static double samples[8192];
int main(void) {
  uint64_t seed = 17;
  for (int i = 0; i < 8192; i++) {
    seed = seed * 6364136223846793005ULL + 1;
    data[i] = seed;
  }
  qsort(data, 8192, sizeof(*data), compare);
  for (int i = 0; i < 8192; i++) {
    if (i && data[i - 1] > data[i])
      return 1;
    samples[i] = (data[i] & 1023) / 1024.0;
  }
  double sum[2] = {0};
  for (int k = 0; k < 8192; k++) {
    for (int i = 0; i < 8192; i += 2) {
      seed = (seed ^ data[i]) * 1099511628211ULL + data[i + 1];
#ifdef __x86_64__
      __m128d v = _mm_loadu_pd(samples + i);
      _mm_storeu_pd(sum, _mm_add_pd(_mm_loadu_pd(sum), _mm_mul_pd(v, v)));
#else
      sum[0] += samples[i] * samples[i];
      sum[1] += samples[i + 1] * samples[i + 1];
#endif
    }
  }
  printf("median=%016llx hash=%016llx sums=%.10f %.10f\n", (unsigned long long)data[4096],
         (unsigned long long)seed, sum[0], sum[1]);
}
