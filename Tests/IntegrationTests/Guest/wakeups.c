// A signal from another thread wakes a task wherever it waits in the host: pselect with no timeout, a
// blocking read of an empty eventfd, opening a FIFO nobody opens for writing, pause. The handler has
// no SA_RESTART, so each call returns EINTR; the signal comes 50 ms in, and some calls start late.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void on_usr1(int s) { (void)s; }
static pthread_t victim;
static void *sender(void *x) { usleep(50000); pthread_kill(victim, SIGUSR1); return 0; }
static int armed(void) { pthread_t th; victim = pthread_self(); return pthread_create(&th, 0, sender, 0) == 0 && pthread_detach(th) == 0; }

int main(void) {
  struct sigaction sa = {0};
  sa.sa_handler = on_usr1;  // no SA_RESTART
  sigaction(SIGUSR1, &sa, 0);
  armed(); fd_set r; FD_ZERO(&r); int p[2]; pipe(p); FD_SET(p[0], &r);
  int a = pselect(p[0] + 1, &r, 0, 0, 0, 0); printf("pselect=%d,%d ", a, errno == EINTR);
  armed(); int e = eventfd(0, 0); uint64_t v; ssize_t b = read(e, &v, 8); printf("eventfd=%zd,%d ", b, errno == EINTR);
  mkfifo("/tmp/wakeups.fifo", 0600);
  armed(); int c = open("/tmp/wakeups.fifo", O_RDONLY); printf("fifo=%d,%d ", c, errno == EINTR);
  armed(); int d = pause(); printf("pause=%d,%d\n", d, errno == EINTR);
  unlink("/tmp/wakeups.fifo");
  return 0;
}
