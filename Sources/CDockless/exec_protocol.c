#include "exec_protocol.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

_Static_assert(sizeof(struct dkl_xhdr) == 16 && sizeof(struct dkl_xrec) == 8, "exec protocol layout");
enum { FLAGS, IDS, GROUPS, CWD, ARGC, NFIELDS };
enum { MAX_ARGS = 65536, MAX_MESSAGE = 64 << 20 };

static int write_all(int fd, const void *data, size_t len) {
  const char *p = data;
  while (len) {
    ssize_t n = write(fd, p, len);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return -1;
    p += n;
    len -= n;
  }
  return 0;
}

int exec_send_record(int fd, char op, int32_t value) {
  struct dkl_xrec r = {.op = op, .v = value};
  return write_all(fd, &r, sizeof r);
}

// Send the descriptors once, then complete a short write without ancillary data.
static int send_message(int fd, const int fds[3], struct dkl_xhdr *h, char *body) {
  struct iovec iov[] = {{h, sizeof *h}, {body, h->len}};
  union { struct cmsghdr c; char b[CMSG_SPACE(3 * sizeof(int))]; } cm = {0};
  struct msghdr msg = {.msg_iov = iov, .msg_iovlen = 2, .msg_control = cm.b, .msg_controllen = sizeof cm.b};
  struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(3 * sizeof(int));
  memcpy(CMSG_DATA(c), fds, 3 * sizeof(int));
  ssize_t sent;
  do { sent = sendmsg(fd, &msg, 0); } while (sent < 0 && errno == EINTR);
  if (sent <= 0) return -1;
  size_t n = (size_t)sent;
  if (n < sizeof *h) {
    if (write_all(fd, (char *)h + n, sizeof *h - n)) return -1;
    n = sizeof *h;
  }
  n -= sizeof *h;
  return write_all(fd, body + n, h->len - n);
}

// NUL-terminated fields, then argc arguments and the remaining environment.
int exec_send_request(int fd, const int fds[3], int tty, const char *ids, const char *groups,
                      const char *cwd, char *const argv[], char *const envp[]) {
  int argc = 0;
  while (argv[argc]) if (++argc > MAX_ARGS) return -1;
  if (!argc) return -1;
  char num[16];
  snprintf(num, sizeof num, "%d", argc);
  const char *head[NFIELDS] = {[FLAGS] = tty ? "t" : "", [IDS] = ids, [GROUPS] = groups, [CWD] = cwd, [ARGC] = num};
  size_t len = 0;
  for (int k = 0; k < NFIELDS; k++) len += strlen(head[k]) + 1;
  for (int k = 0; k < argc; k++) len += strlen(argv[k]) + 1;
  for (char *const *e = envp; e && *e; e++) len += strlen(*e) + 1;
  if (len > MAX_MESSAGE) return -1;
  char *body = malloc(len);
  if (!body) return -1;
  char *p = body;
  for (int k = 0; k < NFIELDS; k++) p = stpcpy(p, head[k]) + 1;
  for (int k = 0; k < argc; k++) p = stpcpy(p, argv[k]) + 1;
  for (char *const *e = envp; e && *e; e++) p = stpcpy(p, *e) + 1;
  struct dkl_xhdr h = {.magic = DKL_EXEC_MAGIC, .proto = DKL_EXEC_PROTO, .len = (uint32_t)len};
  int r = send_message(fd, fds, &h, body);
  free(body);
  return r;
}

static int read_all(int fd, void *data, size_t len, int fds[3]) {
  int count = 0;
  size_t off = 0;
  while (off < len) {
    struct iovec iov = {(char *)data + off, len - off};
    union { struct cmsghdr h; char b[CMSG_SPACE(3 * sizeof(int))]; } cm;
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = fds ? cm.b : NULL, .msg_controllen = fds ? sizeof cm.b : 0};
    ssize_t n = recvmsg(fd, &msg, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return -1;
    for (struct cmsghdr *h = fds ? CMSG_FIRSTHDR(&msg) : NULL; h; h = CMSG_NXTHDR(&msg, h)) {
      if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS) continue;
      for (size_t i = 0; i < (h->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) {
        int received = ((int *)CMSG_DATA(h))[i];
        if (count < 3) fds[count++] = received;
        else close(received);
      }
    }
    off += (size_t)n;
  }
  return 0;
}

int exec_read_record(int fd, struct dkl_xrec *record) {
  return read_all(fd, record, sizeof *record, NULL);
}

int exec_read_request(int fd, struct exec_request *req) {
  *req = (struct exec_request){.fds = {-1, -1, -1}};
  struct dkl_xhdr h;
  if (read_all(fd, &h, sizeof h, req->fds) || h.magic != DKL_EXEC_MAGIC) return -1;
  if (h.proto != DKL_EXEC_PROTO) { exec_send_record(fd, 'v', DKL_EXEC_PROTO); return -1; }
  if (req->fds[2] < 0 || !h.len || h.len > MAX_MESSAGE) return -1;
  req->storage = malloc(h.len);
  if (!req->storage || read_all(fd, req->storage, h.len, NULL) || req->storage[h.len - 1]) return -1;
  char *p = req->storage, *end = p + h.len, *head[NFIELDS];
  for (int k = 0; k < NFIELDS; k++) {
    if (p == end) return -1;
    head[k] = p;
    p += strlen(p) + 1;
  }
  req->tty = strchr(head[FLAGS], 't') != NULL;
  req->ids = head[IDS];
  req->groups = head[GROUPS];
  req->cwd = head[CWD];
  char *tail;
  long argc = strtol(head[ARGC], &tail, 10);
  if (*tail || argc < 1 || argc > MAX_ARGS) return -1;
  req->argv = calloc((size_t)argc + 1, sizeof *req->argv);
  if (!req->argv) return -1;
  for (long k = 0; k < argc; k++) {
    if (p == end) return -1;
    req->argv[k] = p;
    p += strlen(p) + 1;
  }
  size_t ne = 0;
  for (char *e = p; e < end; e += strlen(e) + 1) ne++;
  req->envp = calloc(ne + 1, sizeof *req->envp);
  if (!req->envp) return -1;
  for (size_t k = 0; k < ne; k++) {
    req->envp[k] = p;
    p += strlen(p) + 1;
  }
  return 0;
}

void exec_dispose_request(struct exec_request *req) {
  for (int k = 0; k < 3; k++) if (req->fds[k] >= 0) close(req->fds[k]);
  free(req->storage);
  free(req->argv);
  free(req->envp);
}
