#include <stdio.h>
static volatile long double a = 1.5L, b = 2.25L;
int main(void) {
  volatile long double result = a * b;
  if (result != 3.375L) return 1;
  puts("x87=3.375");
}
