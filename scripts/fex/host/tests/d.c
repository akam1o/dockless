#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER, go = PTHREAD_COND_INITIALIZER;
static int waiting, start, protected_count;
static atomic_uint counter;
static _Thread_local volatile uintptr_t local;
static void *worker(void *arg) {
  local = (uintptr_t)arg;
  pthread_mutex_lock(&lock);
  waiting++;
  pthread_cond_signal(&ready);
  while (!start)
    pthread_cond_wait(&go, &lock);
  pthread_mutex_unlock(&lock);
  for (int i = 0; i < 50000; i++) {
    atomic_fetch_add(&counter, 1);
    if (i % 50 == 0) {
      pthread_mutex_lock(&lock);
      protected_count++;
      pthread_mutex_unlock(&lock);
    }
  }
  return (void *)local;
}
int main(void) {
  pthread_t t[4];
  for (uintptr_t i = 0; i < 4; i++)
    if (pthread_create(t + i, 0, worker, (void *)(i + 1)))
      return 1;
  pthread_mutex_lock(&lock);
  while (waiting < 4)
    pthread_cond_wait(&ready, &lock);
  start = 1;
  pthread_cond_broadcast(&go);
  pthread_mutex_unlock(&lock);
  for (uintptr_t i = 0; i < 4; i++) {
    void *ret = 0;
    if (pthread_join(t[i], &ret) || (uintptr_t)ret != i + 1)
      return 2;
  }
  printf("threads=%d mutex=%d atomic=%u\n", waiting, protected_count, atomic_load(&counter));
  return counter != 200000 || protected_count != 4000;
}
