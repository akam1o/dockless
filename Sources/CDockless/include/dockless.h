// libdockless: run Linux arm64 containers on macOS, each in a Hypervisor.framework VM with no kernel
// in it: the calling process is their kernel.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dkl_options {
  const char *root;                // directory holding the Linux root filesystem
  const char *argv0;               // guest argv[0]; NULL keeps argv[0]
  const char *net_dir;             // virtual network state directory (with ip), or NULL
  const char *ip;                  // this container's address in 10.89.0.0/16
  const char *const *publish;      // "GUEST_PORT:HOST_PORT" entries
  int npublish;
  char *const *envp;               // NULL: a minimal container environment
  int uid, gid;                    // the guest's identity; 0 is root (the Mac user)
  const char *const *mounts;       // "HOST:GUEST[:ro]": HOST (absolute, a directory or a file) seen at GUEST
  int nmounts;
  int tty;                         // the caller's stdin, a terminal, is the container's too (-t)
} dkl_options;

// Runs the guest program at `path` (a path inside root) as the container's first process and exits
// with its status. Returns only on failure, with a negative Linux errno.
__attribute__((visibility("default"))) int dkl_exec(const dkl_options *o, const char *path, char *const argv[]);

// Entry for `run [-t] [--ids U:U:U:G:G:G] [--env-fd N] [--path-cache 1] [--net DIR --ip IP
// [--hosts FILE]] [-p G:H]... [-e K=V]... [-v HOST:GUEST[:ro]]... ROOT PATH [ARGS...]`: argv[0] is the
// program name and argv[1] is "run". -t: stdin is a terminal the container takes as its own; --env-fd
// reads NUL-separated -e entries from an inherited fd (off the command line); --path-cache is for a
// root only dockless changes; --hosts names the file of DIR that is /etc/hosts (DIR/hosts otherwise);
// --hostname is the name uname gives (the Mac's otherwise); --control-fd: an inherited fd a server writes
// Linux signal numbers to, a line each, for the container's first process.
__attribute__((visibility("default"))) int dkl_main(int argc, char **argv);

#ifdef __cplusplus
}
#endif
