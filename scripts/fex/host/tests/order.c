// PR_GET_MEM_MODEL reports the task's mode across a wait and clone.
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <unistd.h>

static int tso(void) { return prctl(0x6d4d444c, 0L, 0L, 0L, 0L) == 1; }
static void *worker(void *unused) {
  usleep(1000);
  return tso() ? NULL : (void *)1;
}
int main(void) {
  pthread_t t;
  void *result;
  if (!tso() || pthread_create(&t, NULL, worker, NULL)) return 1;
  if (pthread_join(t, &result) || result || !tso()) return 2;
  if (prctl(0x4d4d444c, 0L, 0L, 0L, 0L) != -1 || errno != EINVAL || !tso()) return 3;
  puts("tso=1");
}
