// The private protocol between dockless run --exec and a running engine.
// Version 1 uses native-endian fields and passes stdin, stdout and stderr
// with the header. Records may flow both ways after the request.
#pragma once
#include <stdint.h>

#define DKL_EXEC_MAGIC 0x786c6b64u  // "dklx"
#define DKL_EXEC_PROTO 1
struct dkl_xhdr { uint32_t magic, proto, len, pad; };
struct dkl_xrec { char op, pad[3]; int32_t v; };

struct exec_request {
  int tty, fds[3];
  char *ids, *groups, *cwd;
  char **argv, **envp;
  char *storage;
};

int exec_send_request(int fd, const int fds[3], int tty, const char *ids, const char *groups,
                      const char *cwd, char *const argv[], char *const envp[]);
int exec_read_request(int fd, struct exec_request *req);
// Call after every read, including failures. Set each adopted descriptor to -1.
void exec_dispose_request(struct exec_request *req);
int exec_send_record(int fd, char op, int32_t value);
int exec_read_record(int fd, struct dkl_xrec *record);
