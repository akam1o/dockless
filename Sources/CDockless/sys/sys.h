// The system call layer of libdockless: Linux calls answered with macOS ones (paths inside the
// container's root, files, sockets, events). What the files of sys/ share; the rest stays static.
#pragma once
#include "../internal.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <signal.h>
#include <poll.h>
#include <sched.h>
#include <time.h>
#include <termios.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/un.h>
#include <netinet/tcp.h>
#include <sys/file.h>
#include <sys/xattr.h>
#include <sys/mount.h>
#include <sys/event.h>
#include <sys/shm.h>
#include <pthread.h>
#include <os/lock.h>
#include <os/os_sync_wait_on_address.h>
#include <mach/mach_time.h>
#include <mach/mach.h>
#include <libproc.h>
#include <dispatch/dispatch.h>
#include <mach/mach_vm.h>
#define R(x) ({ int64_t _v = (int64_t)(x); _v < 0 ? -(int64_t)lerr(errno) : _v; })
#define HOST_GATEWAY 0x0A59FFFEu  // 10.89.255.254: the Mac itself
#define IDS (dkl_ids_cur ? dkl_ids_cur : &ids_global)
#define ruid (IDS->r_uid)
#define euid (IDS->e_uid)
#define suid (IDS->s_uid)
#define rgid (IDS->r_gid)
#define egid (IDS->e_gid)
#define sgid (IDS->s_gid)
#define MAXMNT 32
#define DC_SIZE 8192
#define dc_gen (*dcg)
#define NFA AT_SYMLINK_NOFOLLOW_ANY

struct lstat {
  uint64_t dev, ino; uint32_t mode, nlink, uid, gid; uint64_t rdev, pad1; int64_t size; int32_t blksize, pad2;
  int64_t blocks, atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns; uint32_t unused[2];
};
#define OWNER_XATTR "dev.tnayuki.dockless.owner"
#define XC_SIZE 16384
#define MODE_XATTR "dev.tnayuki.dockless.mode"
#define MAXEFD 64

struct lutsname { char s[6][65]; };

struct lmsghdr { uint64_t name; uint32_t namelen, pad; uint64_t iov, iovlen, control, controllen; int32_t flags; };
#define MAXNL 16
#define EPOLLIN 1u
#define EPOLLPRI 2u
#define EPOLLOUT 4u
#define EPOLLERR 8u
#define EPOLLHUP 0x10u
#define EPOLLRDHUP 0x2000u
#define EPOLLONESHOT (1u << 30)
#define EPOLLET (1u << 31)
struct lepoll_event { uint32_t events; uint32_t pad; uint64_t data; };

// shared between this module's files
extern char root[1024];
extern size_t rootlen;
extern char self_exe[1024];
extern char net_dir[1024];
extern char net_hosts[256];
extern struct dkl_ids ids_global;
extern __thread struct dkl_ids *dkl_ids_cur;
extern char dkl_exe_guest[4096];
extern char proc_dir[256];
extern int (*dkl_proc_hook)(const char *guest, char *out, int follow, const char *dir);
extern int dc_wanted;
extern DIR *dirs[4096];
struct efds_entry {
  int rfd, wfd, sem, nonblock;
  uint64_t count;
  dispatch_source_t timer;  // a timerfd: expirations add to count
  int clock;
  uint64_t next_ns, interval_ns;  // on that clock; next 0: disarmed
};
extern struct efds_entry efds[MAXEFD];
extern int nefd;
extern pthread_mutex_t efd_lock;
struct nls_entry { int fd, peer; };
extern struct nls_entry nls[MAXNL];
extern int nnl;
int lerr(int e);
int net_dest(int fd, struct sockaddr_storage *ss);
int64_t net_bind(int fd, struct sockaddr_storage *ss, socklen_t dl);
void net_view(int fd, struct sockaddr_storage *ss);
const char *sys_private_dir(void);
int proc_dir_ready(void);
int sys_cpu_path(const char *name, char *out);
int resolv_path(char *out);
int adopt(const int *h, int n, int *g);
int host_fd(int fd);
int proc_path(const char *guest, char *out, int follow);
int read_only(const char *host);
void dc_setup(void);
void sys_dc_invalidate(void);
int resolve_at(const char *base_host, const char *guest, char *out, int follow, int depth);
int sys_resolve(const char *guest, char *out, int follow);
int at_path(int dirfd, const char *guest, char *out, int follow);
int parent_fd(const char *path, const char **base);
int top_exists(const char *p);
int mkdir_nfa(const char *p, mode_t m);
int symlink_nfa(const char *t, const char *p);
ssize_t readlink_nfa(const char *p, char *buf, size_t n);
int truncate_nfa(const char *p, off_t len);
int fd_read_only(int fd);
int at_path_w(int dirfd, const char *guest, char *out, int follow);
void host_to_guest(const char *host, char *out, size_t n);
int oflags_l2d(int f);
int oflags_d2l(int d);
uint64_t dev_d2l(dev_t d);
void rdev_d2l(dev_t d, uint32_t *ma, uint32_t *mi);  // a device's number as Linux gives it
uint64_t rdev_d2l64(dev_t d);
void guest_owner(const struct stat *st, const char *path, int fd, uint32_t *u, uint32_t *g);
int set_owner(const char *path, int fd, int64_t u, int64_t g);
void created_set_id(int fd, mode_t m);
void owned_by_creator(const char *path, int fd);
void setid_opened(int fd, int truncated);  // a non-root guest's write takes set-ID bits away (identity.c)
void setid_written(int fd);
void setid_truncated(const char *path);
uint32_t guest_mode(const struct stat *st, const char *path, int fd);
int set_mode(const char *path, int fd, mode_t m);
void stat_d2l(const struct stat *s, struct lstat *l, const char *path, int fd);
int64_t do_getdents64(int fd, char *buf, size_t n);
void fd_closed(int fd);
int efd_index(int fd);
int64_t do_eventfd(unsigned init, int flags);
int64_t eventfd_write(int i, const void *buf, size_t n);
int64_t eventfd_read(int i, void *buf, size_t n);
int64_t do_timerfd_create(int clock, int flags);
int64_t do_timerfd_settime(int fd, int flags, const int64_t *nvp, int64_t *old);
int64_t do_timerfd_gettime(int fd, int64_t *cur);
int64_t do_ioctl(int fd, unsigned long req, uint64_t arg);
int64_t sockaddr_l2d(const void *la, socklen_t len, struct sockaddr_storage *ss, socklen_t *dl);
void sockaddr_d2l(struct sockaddr_storage *ss, socklen_t dl, void *la, uint32_t *llen);
int sockopt_level(int l);
int sockopt_name(int level, int o);
int msgf_l2d(int f);
struct iovec *iov_in(uint64_t p, int n, struct iovec *buf, int cap);
int nl_index(int fd);
void nl_answer(int i, const char *req, size_t n);
int64_t do_msg(int fd, struct lmsghdr *lm, int flags, int send);
int64_t do_epoll_ctl(int ep, int op, int fd, struct lepoll_event *ev);
int64_t do_epoll_wait(int ep, struct lepoll_event *out, int max, int ms);
