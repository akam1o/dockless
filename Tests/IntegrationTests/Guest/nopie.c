// A fixed-address (non-PIE) program: absolute pointers in its data, read and written in many ways.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int add(int a, int b) { return a + b; }
static int mul(int a, int b) { return a * b; }
static int (*const ops[])(int, int) = {add, mul};          // code pointers in .rodata
static const char *const names[] = {"add", "mul"};         // data pointers in .rodata
static const char *greeting = "hello from a fixed address"; // a pointer in .data
static char buf[64];
static long counter;
static struct node { int v; struct node *next; } n3 = {3, 0}, n2 = {2, &n3}, n1 = {1, &n2};

static void *worker(void *arg) {
  for (int i = 0; i < 100000; i++) __atomic_add_fetch(&counter, 1, __ATOMIC_SEQ_CST);
  return arg;
}

int main(void) {
  int r = 0;
  for (int k = 0; k < 2; k++) r += ops[k](6, 7);
  memcpy(buf, greeting, strlen(greeting) + 1);   // libc reading and writing low memory
  int sum = 0;
  for (struct node *p = &n1; p; p = p->next) sum += p->v;
  pthread_t t[4];
  for (int k = 0; k < 4; k++) pthread_create(&t[k], 0, worker, 0);
  for (int k = 0; k < 4; k++) pthread_join(t[k], 0);
  char *heap = strdup(buf);
  printf("%s %s %d %s sum=%d counter=%ld main=%s\n", names[0], names[1], r, heap, sum, counter,
         (unsigned long)&main < 0x100000000ul ? "low" : "high");
  write(1, buf, 5);   // a system call handed a low pointer
  write(1, "\n", 1);
  return 0;
}
