#include <stdint.h>
#include <signal.h>
#include <unistd.h>
#ifdef __APPLE__
static void caught(int sig) {
  (void)sig;
  _exit(139);
}
#endif
int main(void) {
#ifdef __APPLE__
  signal(SIGSEGV, caught);
  signal(SIGBUS, caught);
#endif
  volatile uintptr_t address = 0x123456789abcULL;
  (void)*(volatile unsigned char *)address;
  return 1;
}
