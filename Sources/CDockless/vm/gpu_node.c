// The render node's /dev and /sys tree and its path and stat hooks.
#include "vm.h"
#include "gpu.h"
#include <removefile.h>

static const char subsystem[] = "/sys/dev/char/226:128/device/subsystem";
static char gpu_dir[1024];  // the node's tree: dev/dri, sys/dev/char/226:128, sys/bus/platform
static struct stat node_st, dri_st;

static void gpu_cleanup(void) { removefile(gpu_dir, NULL, REMOVEFILE_RECURSIVE); }
static int mkfile(const char *rel, const char *text) {
  char p[1200];
  snprintf(p, sizeof p, "%s/%s", gpu_dir, rel);
  FILE *f = fopen(p, "w");
  if (!f) return -1;
  fputs(text, f);
  fclose(f);
  return 0;
}
static void mkdirs(const char *rel) {
  char p[1200];
  snprintf(p, sizeof p, "%s/%s", gpu_dir, rel);
  for (char *s = p + strlen(gpu_dir) + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
  mkdir(p, 0755);
}

int gpu_make_tree(const char *priv, int cleanup) {
  int ok = 1;
  snprintf(gpu_dir, sizeof gpu_dir, "%s/gpu-XXXXXX", priv);
  if (!mkdtemp(gpu_dir)) return 0;
  if (cleanup) atexit(gpu_cleanup);
  mkdirs("dev/dri");
  mkdirs("sys/dev/char/226:128/device/drm/renderD128");
  mkdirs("sys/bus/platform");
  char sub[1200];
  snprintf(sub, sizeof sub, "%s%s", gpu_dir, subsystem);
  if (symlink("../../../../bus/platform", sub)) ok = 0;
  // libdrm's platform device: its OF_FULLNAME and compatible strings (drmParseOFBusInfo, drmParseOFDeviceInfo)
  if (mkfile("sys/dev/char/226:128/device/uevent", "DRIVER=virtio_gpu\nOF_NAME=gpu\nOF_FULLNAME=/dockless/gpu\nOF_COMPATIBLE_0=virtio,gpu\nOF_COMPATIBLE_N=1\n") ||
      mkfile("sys/dev/char/226:128/dev", "226:128\n") || mkfile("sys/dev/char/226:128/device/drm/renderD128/dev", "226:128\n") ||
      mkfile(&GPU_NODE_PATH[1], "")) ok = 0;
  char node[1200];
  snprintf(node, sizeof node, "%s/dev/dri", gpu_dir);
  if (stat(node, &dri_st)) ok = 0;
  snprintf(node, sizeof node, "%s%s", gpu_dir, GPU_NODE_PATH);
  if (stat(node, &node_st)) ok = 0;
  if (!ok) fprintf(stderr, "[dockless gpu] no node in %s: %s\n", gpu_dir, strerror(errno));
  return ok;
}

static int gpu_tree(const char *g) {
  static const char *roots[] = {"/dev/dri", "/sys/dev/char/226:128", "/sys/bus/platform"};
  if (*g != '/') return 0;
  for (int i = 0; i < 3; i++) {
    size_t n = strlen(roots[i]);
    if (!strncmp(g, roots[i], n) && (!g[n] || g[n] == '/')) return 1;
  }
  return 0;
}
// A .. leaving the tree goes back through the guest's lookup (e.g. /dev/dri/../null).
int gpu_clean(const char *guest, char *buf, int follow) {
  if (strncmp(guest, "/dev/", 5) && strncmp(guest, "/sys/", 5)) return 0;
  if ((!strstr(guest, "/.") && !strstr(guest, "//") && !strstr(guest, "/subsystem")) || strlen(guest) >= 4096) return 0;
  const char *g = guest;
  char *w = buf;
  while (*g) {
    g += strspn(g, "/");
    size_t n = strcspn(g, "/");
    if (!n) break;
    if ((n == 2 && !strncmp(g, "..", 2)) || (n == 1 && *g == '.')) {
      *w = 0;
      if (gpu_tree(buf) && gpu_on()) {
        char host[4096];
        struct stat st;
        if (snprintf(host, sizeof host, "%s%s", gpu_dir, buf) >= (int)sizeof host) return -36;
        if (stat(host, &st)) return -sys_lerr(errno);
        if (!S_ISDIR(st.st_mode)) return -20;
      }
      if (n == 2) while (w > buf && *--w != '/') {}
    } else {
      *w++ = '/';
      memcpy(w, g, n);
      w += n;
      // Follow the tree's one link before any .. in the rest of the path.
      if ((follow > 0 || g[n]) && w - buf == sizeof subsystem - 1 && !memcmp(buf, subsystem, sizeof subsystem - 1) && gpu_on())
        w = buf + strlcpy(buf, "/sys/bus/platform", 4096);
    }
    g += n;
  }
  if (w == buf || g[-1] == '/') *w++ = '/';
  *w = 0;
  return (gpu_tree(guest) || gpu_tree(buf)) && gpu_on();
}
// sys/: the node's tree in place of the image's (out NULL: only whether)
int gpu_path(const char *g, char *out) {
  if (!gpu_tree(g) || !gpu_on() || strlen(g) >= 4096) return 0;
  if (out) snprintf(out, 4096, "%s%s", gpu_dir, g);
  return 1;
}
const char *gpu_guest(const char *host) {
  if (gpu_state_load() <= 0) return NULL;
  size_t n = strlen(gpu_dir);
  return !strncmp(host, gpu_dir, n) && gpu_tree(host + n) ? host + n : NULL;
}
// sys/: whether a host file is the node (open makes one, stat says a character device 226:128)
uint64_t gpu_node_ino(dev_t dev, uint64_t dir) {
  return gpu_state_load() > 0 && dev == dri_st.st_dev && dir == dri_st.st_ino ? node_st.st_ino : 0;
}
int gpu_node_st(const struct stat *s) { return gpu_state_load() > 0 && s->st_dev == node_st.st_dev && s->st_ino == node_st.st_ino; }
int gpu_node(const char *host) {
  struct stat st;
  return gpu_state_load() > 0 && !stat(host, &st) && gpu_node_st(&st);
}
// A node's pipe, including the dup behind /proc/self/fd/N: stat the node itself.
int gpu_pipe_st(struct stat *s) {
  if (!S_ISFIFO(s->st_mode) || gpu_state_load() <= 0) return 0;
  if (!gpu_is_pipe(s->st_dev, s->st_ino)) return 0;
  *s = node_st;
  return 1;
}

void gpu_node_reset(void) {
  if (*gpu_dir) gpu_cleanup();
  *gpu_dir = 0;
  node_st = dri_st = (struct stat){0};
}
