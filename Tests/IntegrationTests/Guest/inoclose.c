// An inotify descriptor closed while another thread reads it, as Linux has it: the read holds the instance, so
// its watch still reports and the read returns that event; a new instance made meanwhile (which may take the
// closed one's place) gets its own events, not the reader's. Prints "inoclose <reader's name> <new one's name>".
#include <sys/inotify.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
static int fd;
static char got[64] = "none";
static void *reader(void *x) {
  (void)x;
  char buf[4096];
  ssize_t n = read(fd, buf, sizeof buf);
  if (n > 0) {
    struct inotify_event *e = (void *)buf;
    snprintf(got, sizeof got, "%s", e->len ? e->name : "-");
  } else snprintf(got, sizeof got, "r%zd", n);
  return NULL;
}
int main(void) {
  const char *d = "/tmp/inoclose";
  mkdir(d, 0755);
  unlink("/tmp/inoclose/made");  // (an earlier run's: its creation is the event)
  fd = inotify_init();
  inotify_add_watch(fd, d, IN_CREATE);
  pthread_t th;
  pthread_create(&th, NULL, reader, NULL);
  usleep(200000);
  close(fd);
  int fd2 = inotify_init1(IN_NONBLOCK);
  inotify_add_watch(fd2, d, IN_CREATE);
  usleep(100000);
  close(open("/tmp/inoclose/made", O_CREAT | O_WRONLY, 0644));
  pthread_join(th, NULL);
  usleep(300000);
  char buf[4096], mine[64] = "none";
  ssize_t n = read(fd2, buf, sizeof buf);
  if (n > 0) {
    struct inotify_event *e = (void *)buf;
    snprintf(mine, sizeof mine, "%s", e->len ? e->name : "-");
  }
  printf("inoclose %s %s\n", got, mine);
  return 0;
}
