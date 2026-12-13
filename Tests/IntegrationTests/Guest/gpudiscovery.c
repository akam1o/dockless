// Run manually with DOCKLESS_GPU enabled. Exercise libdrm's Linux discovery without linking libdrm.
#undef NDEBUG
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define NODE "/sys/dev/char/226:128"
static void contains(const char *dir, const char *name, const char *text) {
  char path[PATH_MAX];
  assert(snprintf(path, sizeof path, "%s/%s", dir, name) < (int)sizeof path);
  char buf[512];
  int fd = open(path, O_RDONLY);
  if (fd < 0) perror(path);
  assert(fd >= 0);
  ssize_t n = read(fd, buf, sizeof buf - 1);
  assert(n > 0);
  buf[n] = 0;
  assert(strstr(buf, text));
  close(fd);
}

static void subsystem(const char *path, const char *bus) {
  char buf[PATH_MAX];
  ssize_t n = readlink(path, buf, sizeof buf - 1);
  assert(n > 0);
  buf[n] = 0;
  assert(strrchr(buf, '/') && !strcmp(strrchr(buf, '/') + 1, bus));
}

int main(void) {
  DIR *dir = opendir("/dev/dri");
  assert(dir);
  struct dirent *entry;
  while ((entry = readdir(dir)) && strcmp(entry->d_name, "renderD128")) {}
  assert(entry);
  int fd = openat(dirfd(dir), entry->d_name, O_RDWR);
  struct stat st;
  assert(fd >= 0 && !fstat(fd, &st) && S_ISCHR(st.st_mode));
  assert(major(st.st_rdev) == 226 && minor(st.st_rdev) == 128);
  close(fd);
  closedir(dir);
  assert(!stat(NODE "/device/drm", &st) && S_ISDIR(st.st_mode));
  contains(NODE, "uevent", "DEVNAME=dri/renderD128\n");
  subsystem(NODE "/device/subsystem", "virtio");
  subsystem(NODE "/device/../subsystem", "pci");
  char path[PATH_MAX];
  assert(realpath(NODE "/device", path));
  char *suffix = strrchr(path, '/');
  assert(suffix && !strcmp(suffix, "/virtio0"));
  *suffix = 0;
  contains(path, "uevent", "PCI_SLOT_NAME=0000:00:02.0\n");
  contains(path, "vendor", "0x1af4\n");
  contains(path, "device", "0x1050\n");
  contains(path, "subsystem_vendor", "0x1af4\n");
  contains(path, "subsystem_device", "0x1100\n");
  contains(path, "revision", "0x01\n");
  puts(path);
  return 0;
}
