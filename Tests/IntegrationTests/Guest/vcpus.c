// vCPUs kept by waiting threads (futex waits keep theirs while plenty are free) must come back when
// running threads need them: 45 threads block, then 18 spin until all of them have arrived.
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cv = PTHREAD_COND_INITIALIZER; static int go;
static volatile int arrived;
static void *sleeper(void *x) { pthread_mutex_lock(&m); while (!go) pthread_cond_wait(&cv, &m); pthread_mutex_unlock(&m); return 0; }
static void *spinner(void *x) { __atomic_add_fetch(&arrived, 1, __ATOMIC_SEQ_CST); while (__atomic_load_n(&arrived, __ATOMIC_SEQ_CST) < 18) {} return 0; }
int main(void) {
  pthread_t s[45], p[18];
  for (int i = 0; i < 45; i++) pthread_create(&s[i], 0, sleeper, 0);
  usleep(300000);
  for (int i = 0; i < 18; i++) pthread_create(&p[i], 0, spinner, 0);
  for (int i = 0; i < 18; i++) pthread_join(p[i], 0);
  printf("spinners done\n");
  pthread_mutex_lock(&m); go = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&m);
  for (int i = 0; i < 45; i++) pthread_join(s[i], 0);
  printf("sleepers done\n");
}
