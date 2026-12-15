// Exercise writes to a full private JIT chunk, including the window used for host I/O.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "watch failed at %d\n", __LINE__); _exit(1); } } while (0)
static unsigned char *code;
static int (*volatile run)(void);
static atomic_int turn;

static void *writer(void *arg) {
  (void)arg;
  for (int i = 0; i < 64; i++) {
    while (!atomic_load(&turn)) {}
    code[1] = i;
    atomic_store(&turn, 0);
  }
  return NULL;
}

int main(void) {
  int rwx = PROT_READ | PROT_WRITE | PROT_EXEC;
  code = mmap((void *)0x10000000, 16384, rwx, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  CHECK(code != MAP_FAILED);
  run = (int (*)(void))code;
  // MOVAPS to memory can replace the very next instruction, even though
  // its register form and XORPD need no checks on a watched page.
  memset(code, 0x90, 48);
  memcpy(code, "\x0f\x28\x05\x19\0\0\0", 7);      // movaps xmm0,[rip+25]
  memcpy(code + 9, "\x0f\x29\x05\0\0\0\0", 7);  // movaps [rip],xmm0
  memcpy(code + 16, "\xb8\x01\0\0\0\xc3", 6);
  memcpy(code + 32, "\xb8\x02\0\0\0\xc3", 6);
  CHECK(run() == 2);
  memcpy(code, "\xb8\x01\0\0\0\xc3", 6);  // mov eax,1; ret
  CHECK(run() == 1);
  code[1] = 2;
  CHECK(run() == 2);

  int fd[2];
  CHECK(pipe(fd) == 0);
  CHECK(write(fd[1], "\x03", 1) == 1 && read(fd[0], code + 1, 1) == 1);
  CHECK(run() == 3);
  close(fd[0]);
  close(fd[1]);

  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    CHECK(run() == 3);
    code[1] = 99;
    CHECK(run() == 99);
    _exit(0);
  }
  int status;
  CHECK(waitpid(child, &status, 0) == child && status == 0 && run() == 3);

  pthread_t thread;
  CHECK(!pthread_create(&thread, NULL, writer, NULL));
  for (int i = 0; i < 64; i++) {
    atomic_store(&turn, 1);
    while (atomic_load(&turn)) {}
    CHECK(run() == i);
  }
  CHECK(!pthread_join(thread, NULL));

  // A write in the first instruction changes the next mov's immediate.
  memcpy(code, "\xc6\x05\x01\0\0\0\x05\xb8\x01\0\0\0\xc3", 13);
  CHECK(run() == 5);
  CHECK(!munmap(code + 4096, 4096));
  CHECK(mmap(code + 4096, 4096, rwx, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == code + 4096);
  code[4096] = 1;
  CHECK(run() == 5);
  puts("ok");
}
