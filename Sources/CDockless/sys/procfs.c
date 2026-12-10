// dockless's private directory, /etc/resolv.conf, the CPU count under /sys, and the /proc files sys/
// answers (the VM's own processes are vm/procfs.c's).
#include "sys.h"

static FILE *open_private(const char *path);
static void proc_cleanup(void);

// The files programs commonly read, written fresh on each lookup into a per-process directory.
char dkl_exe_guest[4096];  // the guest path being run, for /proc/self/exe
char proc_dir[256];

// when the Mac booted, as Linux's btime: what ps adds a process's start (since boot, in ticks) to
static time_t boot_time(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);  // the clock /proc/uptime and a process's start are measured by
  return time(NULL) - ts.tv_sec;
}
static FILE *open_private(const char *path) {
  unlink(path);
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  return fd < 0 ? NULL : fdopen(fd, "w");
}

static void proc_cleanup(void) {
  if (!proc_dir[0]) return;
  DIR *d = opendir(proc_dir);
  if (d) {
    struct dirent *e;
    char p[512];
    while ((e = readdir(d))) if (e->d_name[0] != '.') { snprintf(p, sizeof p, "%s/%s", proc_dir, e->d_name); unlink(p); }
    closedir(d);
  }
  rmdir(proc_dir);
}

// a private directory for generated files: mkdtemp in the per-user temporary directory
// <per-user temporary directory>/dockless: private to the user, and the only place generated files go
static char private_dir[256];
void sys_set_private_dir(const char *d) { strlcpy(private_dir, d, sizeof private_dir); }  // from the parent, already checked

const char *sys_private_dir(void) {
  char *dir = private_dir;
  if (dir[0]) return dir;
  char base[200];
  if (!confstr(_CS_DARWIN_USER_TEMP_DIR, base, sizeof base)) return NULL;
  snprintf(dir, sizeof private_dir, "%sdockless", base);
  mkdir(dir, 0700);
  struct stat st;
  if (lstat(dir, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077)) { dir[0] = 0; return NULL; }
  char real[PATH_MAX];  // the resolved spelling (/private/var/...), which is what the sandbox matches
  if (realpath(dir, real)) strlcpy(private_dir, real, sizeof private_dir);
  return dir;
}

int proc_dir_ready(void) {
  if (proc_dir[0]) return 1;
  const char *base = sys_private_dir();
  if (!base) return 0;
  char tmpl[256];
  snprintf(tmpl, sizeof tmpl, "%s/proc-XXXXXX", base);
  if (!mkdtemp(tmpl)) { DBG("proc dir %s: %s\n", tmpl, strerror(errno)); return 0; }
  strlcpy(proc_dir, tmpl, sizeof proc_dir);
  return 1;
}

// /sys/devices/system/cpu/{online,possible,present}: what glibc's get_nprocs reads first
int sys_cpu_path(const char *name, char *out) {
  if (strcmp(name, "online") && strcmp(name, "possible") && strcmp(name, "present")) return -2;
  if (!proc_dir_ready()) return -2;
  snprintf(out, 4096, "%s/cpu-%s", proc_dir, name);
  int n = 1; size_t l = sizeof n; sysctlbyname("hw.ncpu", &n, &l, NULL, 0);
  FILE *f = open_private(out);
  if (!f) return -2;
  if (n > 1) fprintf(f, "0-%d\n", n - 1); else fputs("0\n", f);
  fclose(f);
  return 0;
}

// /etc/resolv.conf: the Mac's IPv4 name servers (a link-local IPv6 one cannot be reached from here),
// else public ones
int resolv_path(char *out) {
  const char *priv = sys_private_dir();
  if (!priv) return -2;
  snprintf(out, 4096, "%s/resolv.conf", priv);
  return 0;
}

// written before the sandbox closes /etc off, by the process a container starts with
void sys_prepare_resolv(void) {
  char out[4096];
  if (resolv_path(out)) return;
  FILE *f = open_private(out), *in = fopen("/etc/resolv.conf", "r");
  if (!f) { if (in) fclose(in); return; }
  int n = 0;
  char line[512];
  while (in && fgets(line, sizeof line, in)) {
    char ip[256];
    struct in_addr a;
    if (sscanf(line, "nameserver %255s", ip) == 1 && inet_pton(AF_INET, ip, &a) == 1) { fprintf(f, "nameserver %s\n", ip); n++; }
  }
  if (in) fclose(in);
  if (!n) fputs("nameserver 1.1.1.1\nnameserver 8.8.8.8\n", f);
  fclose(f);
}

int proc_path(const char *guest, char *out, int follow) {
  if (dkl_proc_hook) { if (!proc_dir_ready()) return -2; int r = dkl_proc_hook(guest, out, follow, proc_dir); if (r != 1) return r; }
  char me[32];
  snprintf(me, sizeof me, "/proc/%d/", getpid());
  const char *rest = !strncmp(guest, "/proc/self/", 11) ? guest + 11 : !strncmp(guest, "/proc/thread-self/", 18) ? guest + 18
                   : !strncmp(guest, me, strlen(me)) ? guest + strlen(me) : NULL;
  if (!strcmp(guest, "/proc/self") || !strcmp(guest, "/proc") || !strcmp(guest, "/proc/thread-self")) {  // directories
    if (!proc_dir_ready()) return -2;
    strlcpy(out, proc_dir, 4096);
    return 0;
  }
  if (rest && !strncmp(rest, "fd/", 3)) { snprintf(out, 4096, "/dev/fd/%s", rest + 3); return 0; }
  if (rest && !strcmp(rest, "exe")) return resolve_at(root, dkl_exe_guest, out, 1, 0);  // the running program
  if (rest && !strcmp(rest, "root")) { strlcpy(out, root, 4096); return 0; }
  if (rest && !strcmp(rest, "cwd")) { if (!getcwd(out, 4096)) return -2; return 0; }
  if (rest && !strcmp(rest, "fd")) { strlcpy(out, "/dev/fd", 4096); return 0; }
  const char *name = rest ? rest : guest + 6;
  if (!proc_dir_ready()) return -2;
  char flat[256];
  snprintf(flat, sizeof flat, "%s%s", rest ? "self-" : "", name);
  for (char *p = flat; *p; p++) if (*p == '/') *p = '_';
  snprintf(out, 4096, "%s/%s", proc_dir, flat);
  FILE *f = NULL;
  #define OPEN() (f = open_private(out))
  if (rest && !strcmp(name, "stat")) {
    if (OPEN()) fprintf(f, "%d (%s) R %d %d %d 0 -1 4194304 0 0 0 0 0 0 0 0 20 0 1 0 0 0 0\n", getpid(),
                        strrchr(dkl_exe_guest, '/') ? strrchr(dkl_exe_guest, '/') + 1 : "dockless", getppid(), getpgrp(), getsid(0));
  } else if (rest && !strcmp(name, "status")) {
    pthread_mutex_lock(&dkl_ids_mu);  // (one state of the ids)
    struct dkl_ids id = *IDS;
    pthread_mutex_unlock(&dkl_ids_mu);
    if (OPEN()) fprintf(f, "Name:\t%s\nState:\tR (running)\nPid:\t%d\nPPid:\t%d\nUid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nThreads:\t1\n",
                        strrchr(dkl_exe_guest, '/') ? strrchr(dkl_exe_guest, '/') + 1 : "dockless", getpid(), getppid(), id.r_uid, id.e_uid, id.s_uid,
                        id.fs_uid, id.r_gid, id.e_gid, id.s_gid, id.fs_gid);
  } else if (rest && !strcmp(name, "cmdline")) {
    if (OPEN()) fputs(dkl_exe_guest, f), fputc(0, f);
  } else if (!rest && !strcmp(name, "meminfo")) {
    uint64_t mem = 0; size_t l = sizeof mem; sysctlbyname("hw.memsize", &mem, &l, NULL, 0);
    if (OPEN()) fprintf(f, "MemTotal: %llu kB\nMemFree: %llu kB\nMemAvailable: %llu kB\nBuffers: 0 kB\nCached: 0 kB\nSwapTotal: 0 kB\nSwapFree: 0 kB\n",
                        mem / 1024, mem / 2048, mem / 2048);
  } else if (!rest && !strcmp(name, "cpuinfo")) {
    int n = 1; size_t l = sizeof n; sysctlbyname("hw.ncpu", &n, &l, NULL, 0);
    if (OPEN()) for (int k = 0; k < n; k++) fprintf(f, "processor\t: %d\nBogoMIPS\t: 48.00\nFeatures\t: fp asimd aes pmull sha1 sha2 crc32 atomics\nCPU implementer\t: 0x61\n\n", k);
  } else if (!rest && !strcmp(name, "stat")) {  // glibc counts the cpuN lines for get_nprocs
    int n = 1; size_t l = sizeof n; sysctlbyname("hw.ncpu", &n, &l, NULL, 0);
    if (OPEN()) { fprintf(f, "cpu  0 0 0 0 0 0 0 0 0 0\n"); for (int k = 0; k < n; k++) fprintf(f, "cpu%d 0 0 0 0 0 0 0 0 0 0\n", k); fprintf(f, "btime %ld\n", (long)boot_time()); }
  } else if (!rest && !strcmp(name, "uptime")) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    if (OPEN()) fprintf(f, "%ld.%02ld 0.00\n", (long)ts.tv_sec, ts.tv_nsec / 10000000);
  } else if (!rest && !strcmp(name, "loadavg")) {
    if (OPEN()) fputs("0.00 0.00 0.00 1/1 1\n", f);
  } else if (!rest && !strcmp(name, "version")) {
    if (OPEN()) fputs("Linux version 6.8.0-dockless (dockless) #1 SMP\n", f);
  } else if (rest && (!strcmp(name, "cgroup") || !strcmp(name, "mountinfo") || !strcmp(name, "mounts")) ) {
    if (OPEN()) { if (name[0] == 'c') fputs("0::/\n", f); else if (name[5] == 'i') fputs("1 0 0:1 / / rw - overlay overlay rw\n", f); else fputs("overlay / overlay rw 0 0\n", f); }
  } else if (!rest && !strcmp(name, "mounts")) {
    if (OPEN()) fputs("overlay / overlay rw 0 0\n", f);
  } else if (!rest && !strcmp(name, "sys/kernel/hostname")) {
    char hn[256]; sys_hostname(hn, sizeof hn); if (OPEN()) fprintf(f, "%s\n", hn);
  } else if (!rest && !strcmp(name, "sys/kernel/ostype")) {
    if (OPEN()) fputs("Linux\n", f);
  } else if (!rest && !strcmp(name, "sys/kernel/osrelease")) {
    if (OPEN()) fputs("6.8.0-dockless\n", f);
  } else if (!rest && !strcmp(name, "sys/vm/overcommit_memory")) {
    if (OPEN()) fputs("1\n", f);
  } else if (!rest && !strcmp(name, "sys/net/core/somaxconn")) {
    if (OPEN()) fputs("4096\n", f);
  }
  #undef OPEN
  if (!f) return -2;
  fclose(f);
  return 0;
}

// A bind mount or volume: the guest path G is the host path S (a directory or a single file). Paths
// resolve inside root until they reach root+G, and continue in S from there.
