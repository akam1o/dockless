// reads and writes past 64 MB, as Linux makes them: one line per case, compared with Docker's on arm64 Linux.
// A file of 300 MB whose 4-byte words are their own index; buffers mapped and never touched
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define MB (1024L * 1024)
#define SIZE (300 * MB)
static const char *path = "/tmp/bigio2";

static void *fresh(size_t n) {
  void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  return p == MAP_FAILED ? NULL : p;
}
// whether n bytes at p are the file's words from byte offset off on
static int words(const void *p, long n, long off) {
  const uint32_t *w = p;
  for (long i = 0; i < n / 4; i++) if (w[i] != (uint32_t)(off / 4 + i)) return 0;
  return 1;
}
static const char *res(long r) {
  static char bs[4][64];
  static int k;
  char *b = bs[k++ & 3];  // (two in one printf)
  if (r < 0) snprintf(b, 64, "%s", strerror(errno));
  else snprintf(b, 64, "%ldMB+%ld", r / MB, r % MB);
  return b;
}
static void alarmed(int s) { (void)s; write(1, "alarm: a read waited\n", 21); _exit(1); }

static int sharedfd;
static long got[2];
static uint32_t first[2];
static void *reader(void *x) {
  long k = (long)x;
  char *b = fresh(150 * MB);
  got[k] = read(sharedfd, b, 150 * MB);
  first[k] = got[k] > 0 && words(b, got[k], (long)((uint32_t *)b)[0] * 4) ? ((uint32_t *)b)[0] : 0xffffffff;
  munmap(b, 150 * MB);
  return NULL;
}
static volatile int seeking;
static void *seeker(void *x) {
  (void)x;
  for (long i = 0; seeking; i++) lseek(sharedfd, (i * 7919 % 200) * MB, SEEK_SET);
  return NULL;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  signal(SIGALRM, alarmed);
  // the file, written from an untouched buffer with write, then pwrite, writev, pwritev over it (11)
  {
    uint32_t *w = fresh(SIZE);
    for (long i = 0; i < SIZE / 4; i++) w[i] = (uint32_t)i;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    printf("write        %s\n", res(write(fd, w, SIZE)));
    munmap(w, SIZE);
    char *u = fresh(SIZE);
    int scratch = open("/tmp/bigio2.w", O_RDWR | O_CREAT | O_TRUNC, 0644);
    printf("pwrite       %s\n", res(pwrite(scratch, u, SIZE, 0)));
    struct iovec v[2] = {{u, 100 * MB}, {u + 100 * MB, 200 * MB}};
    printf("writev       %s\n", res(writev(scratch, v, 2)));
    printf("pwritev      %s\n", res(pwritev(scratch, v, 2, 0)));
    close(scratch);
    unlink("/tmp/bigio2.w");
    munmap(u, SIZE);
    close(fd);
  }
  int fd = open(path, O_RDONLY);
  // a regular file in one call, by each (1)
  {
    char *b = fresh(SIZE);
    long r = read(fd, b, SIZE);
    printf("read         %s words=%d\n", res(r), r == SIZE && words(b, SIZE, 0));
    munmap(b, SIZE); b = fresh(SIZE);
    r = pread(fd, b, SIZE, 0);
    printf("pread        %s words=%d\n", res(r), r == SIZE && words(b, SIZE, 0));
    munmap(b, SIZE); b = fresh(SIZE);
    struct iovec v[2] = {{b, 10 * MB}, {b + 10 * MB, SIZE - 10 * MB}};
    lseek(fd, 0, SEEK_SET);
    r = readv(fd, v, 2);
    printf("readv        %s words=%d\n", res(r), r == SIZE && words(b, SIZE, 0));
    munmap(b, SIZE); b = fresh(SIZE);
    v[0].iov_base = b; v[1].iov_base = b + 10 * MB;
    r = preadv(fd, v, 2, 0);
    printf("preadv       %s words=%d\n", res(r), r == SIZE && words(b, SIZE, 0));
    // its end (2)
    lseek(fd, 0, SEEK_END);
    printf("at-end       %s\n", res(read(fd, b, SIZE)));
    lseek(fd, -100, SEEK_END);
    printf("end-100      %s\n", res(read(fd, b, SIZE)));
    munmap(b, SIZE);
  }
  // more than Linux's most for one call, across 1 GB boundaries (3)
  {
    char *b = fresh(4096 * MB);
    if (!b) printf("4GB mapping failed\n");
    else {
      struct iovec v[2] = {{b, 2048 * MB}, {b + 2048 * MB, 2048 * MB}};
      lseek(fd, 0, SEEK_SET);
      long r = readv(fd, v, 2);
      printf("readv-4GB    %s words=%d\n", res(r), r == SIZE && words(b, SIZE, 0));
      lseek(fd, 0, SEEK_SET);
      r = read(fd, b + 700 * MB, 3072 * MB);
      printf("read-3GB     %s words=%d\n", res(r), r == SIZE && words(b + 700 * MB, SIZE, 0));
      munmap(b, 4096 * MB);
    }
  }
  // a pipe and a stream socket: what is there, at once (4, 5)
  for (int k = 0; k < 2; k++) {
    int p[2];
    if (k == 0) pipe(p); else socketpair(AF_UNIX, SOCK_STREAM, 0, p);
    int rd = k == 0 ? p[0] : p[0], wr = k == 0 ? p[1] : p[1];
    char small[4096] = {1};
    write(wr, small, sizeof small);
    char *b = fresh(SIZE);
    struct iovec v[2] = {{small, 4096}, {b, SIZE}};
    alarm(3);
    long r = readv(rd, v, 2);
    write(wr, small, 1000);
    long r2 = read(rd, b, SIZE);
    alarm(0);
    printf("%-12s readv %s read %s\n", k == 0 ? "pipe" : "stream", res(r), res(r2));
    munmap(b, SIZE);
    close(p[0]); close(p[1]);
  }
  // a datagram: one, across the iovecs (6)
  {
    int p[2];
    socketpair(AF_UNIX, SOCK_DGRAM, 0, p);
    char d[100];
    for (int i = 0; i < 100; i++) d[i] = (char)i;
    send(p[1], d, 100, 0);
    char head[50], *b = fresh(SIZE);
    struct iovec v[2] = {{head, 50}, {b, SIZE}};
    alarm(3);
    long r = readv(p[0], v, 2);
    alarm(0);
    printf("datagram     %s tail=%d\n", res(r), r == 100 && b[0] == 50 && b[49] == 99);
    munmap(b, SIZE);
    close(p[0]); close(p[1]);
  }
  // devices (7)
  {
    char *b = fresh(SIZE);
    int z = open("/dev/zero", O_RDONLY), u = open("/dev/urandom", O_RDONLY);
    long r = read(z, b, SIZE), nz = 0;
    for (long i = 0; i < SIZE; i += 4096) nz += b[i] != 0;
    printf("dev-zero     %s nonzero=%ld\n", res(r), nz);
    munmap(b, SIZE); b = fresh(SIZE);
    printf("dev-urandom  %s\n", res(read(u, b, SIZE)));
    munmap(b, SIZE);
    close(z); close(u);
  }
  // a hole in what is read into: as far as it (8)
  {
    char *b = fresh(SIZE);
    munmap(b + 100 * MB, 4096);
    lseek(fd, 0, SEEK_SET);
    long r = read(fd, b, SIZE);
    printf("hole-100MB   %s words=%d pos=%ld\n", res(r), r > 0 && words(b, r, 0), (long)lseek(fd, 0, SEEK_CUR) / MB);
    munmap(b, SIZE);
    b = fresh(SIZE);
    munmap(b, 4096);
    lseek(fd, 0, SEEK_SET);
    r = read(fd, b, SIZE);
    printf("hole-first   %s pos=%ld\n", res(r), (long)lseek(fd, 0, SEEK_CUR));
    munmap(b + 4096, SIZE - 4096);
  }
  // a read while another thread seeks: from one place, whole (9)
  {
    sharedfd = fd;
    seeking = 1;
    pthread_t s;
    pthread_create(&s, NULL, seeker, NULL);
    char *b = fresh(100 * MB);
    long bad = 0, zero = 0;
    for (int i = 0; i < 5; i++) {
      long r = read(fd, b, 100 * MB);
      if (r == 0) zero++;
      else if (r < 0 || !words(b, r, (long)((uint32_t *)b)[0] * 4)) bad++;
      munmap(b, 100 * MB); b = fresh(100 * MB);
    }
    seeking = 0;
    pthread_join(s, NULL);
    munmap(b, 100 * MB);
    printf("seeking      apart=%ld zero=%ld\n", bad, zero);
  }
  // two reads on one description: each whole, apart (10)
  {
    lseek(fd, 0, SEEK_SET);
    pthread_t a, b;
    pthread_create(&a, NULL, reader, (void *)0);
    pthread_create(&b, NULL, reader, (void *)1);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    long lo = first[0] < first[1] ? first[0] : first[1], hi = first[0] < first[1] ? first[1] : first[0];
    printf("shared       %s %s apart=%d\n", res(got[0]), res(got[1]), lo == 0 && hi == 150 * MB / 4);
  }
  // a pipe written more than 64 MB, its reader slow: all of it (11)
  {
    int p[2];
    pipe(p);
    char *b = fresh(SIZE);
    if (!fork()) {
      close(p[1]);
      char buf[65536];
      long t = 0, n;
      usleep(100000);
      while ((n = read(p[0], buf, sizeof buf)) > 0) t += n;
      _exit(t == 100 * MB ? 0 : 1);
    }
    close(p[0]);
    long r = write(p[1], b, 100 * MB);
    close(p[1]);
    int st;
    wait(&st);
    printf("pipe-write   %s reader=%d\n", res(r), WIFEXITED(st) && !WEXITSTATUS(st));
    munmap(b, SIZE);
  }
  close(fd);
  unlink(path);
  return 0;
}
