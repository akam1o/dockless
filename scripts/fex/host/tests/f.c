// Compute a SHA-256 digest of stdin.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t word;
static const word k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
static word state[] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
static word rot(word x, int n) { return (x >> n) | (x << (32 - n)); }
static void block(const unsigned char *in) {
  word w[64];
  for (int i = 0; i < 16; i++, in += 4)
    w[i] = ((word)in[0] << 24) | (in[1] << 16) | (in[2] << 8) | in[3];
  for (int i = 16; i < 64; i++) {
    word x = w[i - 15], y = w[i - 2];
    w[i] = w[i - 16] + (rot(x, 7) ^ rot(x, 18) ^ (x >> 3)) + w[i - 7] + (rot(y, 17) ^ rot(y, 19) ^ (y >> 10));
  }
  word a = state[0], b = state[1], c = state[2], d = state[3];
  word e = state[4], f = state[5], g = state[6], h = state[7];
  for (int i = 0; i < 64; i++) {
    word t = h + (rot(e, 6) ^ rot(e, 11) ^ rot(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
    word u = (rot(a, 2) ^ rot(a, 13) ^ rot(a, 22)) + ((a & b) ^ (b & c) ^ (a & c));
    h = g;
    g = f;
    f = e;
    e = d + t;
    d = c;
    c = b;
    b = a;
    a = t + u;
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
}
int main(void) {
  unsigned char buf[16384];
  uint64_t bits = 0;
  for (;;) {
    size_t n = fread(buf, 1, sizeof buf, stdin);
    if (ferror(stdin))
      return 1;
    bits += 8 * n;
    size_t i = 0;
    for (; i + 64 <= n; i += 64)
      block(buf + i);
    if (n == sizeof buf)
      continue;
    unsigned char last[128] = {0};
    size_t len = n - i, end = len < 56 ? 64 : 128;
    memcpy(last, buf + i, len);
    last[len] = 128;
    for (int j = 0; j < 8; j++)
      last[end - 1 - j] = (unsigned char)(bits >> (8 * j));
    block(last);
    if (end == 128)
      block(last + 64);
    break;
  }
  for (int i = 0; i < 8; i++)
    printf("%08x", state[i]);
  puts("");
}
