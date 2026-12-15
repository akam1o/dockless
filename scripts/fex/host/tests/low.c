// Exercise stage-1 faults and replacement of a translated branch target.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef unsigned char byte;
typedef long (*op)(byte *, uint64_t);
#define M ((byte *)0x20000000)
#define C ((byte *)0x21000000)
#define P 4096
#define CHECK(x) do { if (!(x)) _exit(2); } while (0)
static void map(byte *a, size_t n) {
  CHECK(mmap(a, n, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == a);
}
static op code(byte *a, const char *body, size_t n) {
  map(a, P);
  memcpy(a, body, n);
  CHECK(!mprotect(a, P, 5));
  return (op)a;
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  map(M, 4 * P);
  op rw = code(C, "\x8b\x07\x83\xc0\x11\x89\x06\xc3", 8);
  // mov eax,[rdi]; add eax,17; mov [rsi],eax; ret
  CHECK(rw(M, (uintptr_t)(M + P)) == 17 && M[P] == 17);
  M[2 * P] = M[3 * P] = 1;
  CHECK(!mprotect(M, 4 * P, 3));
  op store = code(C + P, "\x48\x89\x37\xc3", 4);
  store(M + P - 4, 0x5a5a5a5a5a5a5a5aULL);
  CHECK(M[P] == 0x5a);
  memset(M + P - 8, 0x5a, 8);
  switch (argv[1][0]) {
  case 'c':
    // Reuse the same RX code after exec, then change only its immediate.
    CHECK(execl("/low", "/low", "updated", (char *)0) == 0);
    return 1;
  case 'u':
    rw = code(C, "\x8b\x07\x83\xc0\x2a\x89\x06\xc3", 8);
    CHECK(rw(M, (uintptr_t)(M + 8)) == 42 && M[8] == 42);
    puts("ok");
    return 0;
  case 'w':
    CHECK(!mprotect(M, 4 * P, 1));
    store(M + 8, 0);
    break;
  case 'r':
    CHECK(!munmap(M, 4 * P));
    rw(M + 33, 0);
    break;
  case 'b':
    CHECK(!mprotect(M + P, P, 1));
    store(M + P - 4, 0);
    break;
  case 'n':
    CHECK(!mprotect(C, P, 1));
    rw(M, (uintptr_t)(M + 8));
    break;
  case 'g': {
    // mov eax,1; add eax,2; add eax,3; ret. End exactly at the page
    // boundary and change immediates in both halves of the checked span.
    static const byte body[] = {0xb8,1,0,0,0, 0x05,2,0,0,0, 0x05,3,0,0,0, 0xc3};
    map(C, P);
    CHECK(!mprotect(C + P, P, PROT_NONE));
    byte *p = C + P - sizeof body;
    memcpy(p, body, sizeof body);
    CHECK(!mprotect(C, P, PROT_READ | PROT_WRITE | PROT_EXEC));
    op sum = (op)p;
    CHECK(sum(0, 0) == 6);
    p[11] = 9;
    CHECK(sum(0, 0) == 12);
    p[6] = 7;
    CHECK(sum(0, 0) == 17);
    puts("ok");
    return 0;
  }
  case 'x': {
    // Direct jmp rel32 to the next page. Keep the caller linked during remap.
    op jump = code(C, "\xe9\xfb\x0f\0\0", 5);
    code(C + P, "\xb8\x07\0\0\0\xc3", 6);
    CHECK(jump(0, 0) == 7 && jump(0, 0) == 7);
    CHECK(!munmap(C + P, P));
    code(C + P, "\xb8\x2a\0\0\0\xc3", 6);
    CHECK(jump(0, 0) == 42);
    rw = code(C, "\x8b\x07\x83\xc0\x11\x89\x06\xc3", 8);
    CHECK(!mprotect(M + P, P, 1));
    CHECK(rw(M, (uintptr_t)(M + 8)) == 17 && M[8] == 17);
    CHECK(!mprotect(M + P, P, 3));
    // Reinstall the store after remapping the direct target.
    store = code(C + P, "\x48\x89\x37\xc3", 4);
    store(M + P - 4, 0);
    CHECK(!M[P]);
    puts("ok");
    return 0;
  }
  }
  return 3;
}
