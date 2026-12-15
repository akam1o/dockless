// One private tree for this engine, including the card's discovery files.
#include "snd.h"
#include <removefile.h>

const char *const snd_paths[] = {NULL, "/dev/snd/controlC0", "/dev/snd/pcmC0D0p", "/dev/snd/pcmC0D0c"};
static const int minors[] = {-1, 0, 16, 24};
struct stat snd_nodes[4];
static char dir[512];

void snd_cleanup(void) {
  if (*dir) removefile(dir, NULL, REMOVEFILE_RECURSIVE);
  *dir = 0;
}

static int entry(const char *suffix, const char *text, struct stat *st) {
  char path[768];
  snprintf(path, sizeof path, "%s%s", dir, suffix);
  for (char *p = path + strlen(dir) + 1; *p; p++) if (*p == '/') {
    *p = 0;
    if (mkdir(path, 0755) && errno != EEXIST) return 0;
    *p = '/';
  }
  FILE *f = fopen(path, "wx");
  if (!f) return 0;
  int ok = fputs(text, f) >= 0 && (!st || !fstat(fileno(f), st));
  return !fclose(f) && ok;
}

int snd_tree(int cleanup) {
  const char *priv = sys_private_dir();
  if (!priv) return 0;
  snprintf(dir, sizeof dir, "%s/snd-XXXXXX", priv);
  if (!mkdtemp(dir)) { *dir = 0; return 0; }
  if (cleanup) atexit(snd_cleanup);
  if (!entry("/proc/asound/cards", " 0 [Dockless       ]: Dockless - Dockless\n                      Dockless CoreAudio\n", NULL) ||
      !entry("/proc/asound/card0/id", "Dockless\n", NULL) ||
      !entry("/proc/asound/devices", "  0: [ 0]   : control\n 16: [ 0- 0]: digital audio playback\n 24: [ 0- 0]: digital audio capture\n", NULL) ||
      !entry("/proc/asound/modules", " 0 snd_dockless\n", NULL) ||
      !entry("/proc/asound/version", "Advanced Linux Sound Architecture Driver Version k6.1.0.\n", NULL) ||
      !entry("/sys/class/sound/card0/id", "Dockless\n", NULL) ||
      !entry("/sys/class/sound/card0/number", "0\n", NULL)) return 0;
  char path[128], value[256];
  snprintf(value, sizeof value, "00-00: Dockless : CoreAudio : playback %d : capture %d\n", SUBSTREAMS, SUBSTREAMS);
  if (!entry("/proc/asound/pcm", value, NULL)) return 0;
  for (int k = SND_CTL; k <= SND_REC; k++) {
    if (!entry(snd_paths[k], "", &snd_nodes[k])) return 0;
    snprintf(path, sizeof path, "/sys/class/sound/%s/dev", snd_paths[k] + 9);
    snprintf(value, sizeof value, "116:%d\n", minors[k]);
    if (!entry(path, value, NULL)) return 0;
    snprintf(path, sizeof path, "/sys/class/sound/%s/uevent", snd_paths[k] + 9);
    snprintf(value, sizeof value, "MAJOR=116\nMINOR=%d\nDEVNAME=%s\n", minors[k], snd_paths[k] + 5);
    if (!entry(path, value, NULL)) return 0;
    if (k == SND_CTL) continue;
    snprintf(path, sizeof path, "/proc/asound/card0/pcm0%c/info", k == SND_REC ? 'c' : 'p');
    snprintf(value, sizeof value, "card: 0\ndevice: 0\nsubdevice: 0\nstream: %s\nid: Dockless\nname: CoreAudio\nsubdevices_count: %d\n",
             k == SND_REC ? "CAPTURE" : "PLAYBACK", SUBSTREAMS);
    if (!entry(path, value, NULL)) return 0;
  }
  return 1;
}

static int below(const char *g, const char *prefix) {
  size_t n = strlen(prefix);
  return !strncmp(g, prefix, n) && (!g[n] || g[n] == '/');
}
int snd_path(const char *g, char *out) {
  if (!*dir || (!below(g, "/dev/snd") && !below(g, "/proc/asound") &&
      !below(g, "/sys/class/sound") && strcmp(g, "/sys/class"))) return 0;
  if (out) snprintf(out, 4096, "%s%s", dir, g);
  return 1;
}
const char *snd_guest(const char *host) {
  size_t n = strlen(dir);
  return n && !strncmp(host, dir, n) && snd_path(host + n, NULL) ? host + n : NULL;
}
int snd_minor(dev_t dev, uint64_t ino) {
  if (*dir) for (int k = SND_CTL; k <= SND_REC; k++)
    if (dev == snd_nodes[k].st_dev && ino == snd_nodes[k].st_ino) return minors[k];
  return -1;
}
int snd_node(const char *host) {
  const char *g = snd_guest(host);
  if (g) for (int k = SND_CTL; k <= SND_REC; k++) if (!strcmp(g, snd_paths[k])) return k;
  return 0;
}
