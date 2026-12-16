// A real ELF32 guest. Check both the values and the sizes written back by
// the i386 ABI, including calls hidden by libc's time64/statx wrappers.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <net/if.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/personality.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

_Static_assert(sizeof(void *) == 4, "test must be built for i386");
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "i386 line %d: %s (errno %d)\n", __LINE__, #x, errno); _exit(1); } } while (0)
static __thread volatile int local = 17;
static volatile sig_atomic_t caught;
static unsigned char stack[32768] __attribute__((aligned(16)));
static atomic_int count;

static void simple(int s) { caught = s; }
static void extended(int s, siginfo_t *si, void *ctx) {
  ucontext_t *uc = ctx;
  uintptr_t here = (uintptr_t)&uc;
  const uint32_t *fp = (const uint32_t *)uc->uc_mcontext.fpregs;
  if (s == SIGUSR2 && si->si_signo == s && si->si_pid == getpid() && uc->uc_mcontext.gregs[REG_EIP] &&
      fp && ((fp[1] >> 11) & 7) == 7 && (fp[27] & 0xffff) == (fp[1] & 0xffff) &&
      uc->uc_stack.ss_sp == stack && here >= (uintptr_t)stack && here < (uintptr_t)stack + sizeof stack) caught = s;
  uc->uc_mcontext.gregs[REG_EAX] = 71;
  __asm__ volatile("fninit; pxor %%xmm1, %%xmm1" : : : "xmm1");
}
static void *worker(void *arg) {
  CHECK(local == 17);
  local = (int)(intptr_t)arg;
  for (int i = 0; i < 20000; ++i) atomic_fetch_add(&count, 1);
  CHECK(local == (int)(intptr_t)arg);
  return arg;
}
static void threads(void) {
  pthread_t threads[3];
  local = 42;
  uint16_t gs;
  __asm__ volatile("mov %%gs,%0" : "=r"(gs));
  uint32_t desc[4] = {gs >> 3};
  CHECK(syscall(244, desc) == 0 && desc[1] && (desc[3] & 1));  // get_thread_area
  for (intptr_t i = 0; i < 3; ++i) CHECK(!pthread_create(threads + i, NULL, worker, (void *)(10 + i)));
  for (intptr_t i = 0; i < 3; ++i) {
    void *result;
    CHECK(!pthread_join(threads[i], &result) && (intptr_t)result == 10 + i);
  }
  CHECK(count == 60000 && local == 42);
  stack_t alt = {.ss_sp = stack, .ss_size = sizeof stack};
  CHECK(sigaltstack(&alt, NULL) == 0);
  struct sigaction sa = {.sa_sigaction = extended, .sa_flags = SA_SIGINFO | SA_ONSTACK};
  CHECK(sigaction(SIGUSR2, &sa, NULL) == 0);
  CHECK(signal(SIGUSR1, simple) != SIG_ERR);
  CHECK(!raise(SIGUSR1) && caught == SIGUSR1);
  // Keep x87 and SSE values live across the syscall. A branch before int
  // would hide an x87 spill emitted after the block's syscall exit.
  int ret = SYS_kill, vector;
  float value;
  __asm__ volatile("fninit; fld1; pcmpeqb %%xmm1, %%xmm1; int $0x80; fstps %1; movd %%xmm1, %2"
                   : "+a"(ret), "=m"(value), "=r"(vector)
                   : "b"(getpid()), "c"(SIGUSR2) : "memory", "xmm1", "st");
  CHECK(ret == 71 && caught == SIGUSR2 && value == 1 && vector == -1 && local == 42);
}
// The same calls see a host directory in the VM test and an image in docker run.
static void directories(void) {
  for (int old = 0; old <= 1; old++) {
    int fd = open("/", O_DIRECTORY | O_RDONLY);
    CHECK(fd >= 0);
    char buf[512];
    int dot = 0, n;
    while ((n = syscall(old ? 141 : 220, fd, buf, sizeof buf)) > 0) {
      for (int at = 0; at < n;) {
        int name = old ? 10 : 19;
        CHECK(n - at >= name + 1);
        uint16_t len;
        memcpy(&len, buf + at + (old ? 8 : 16), 2);
        CHECK(len > name && len <= n - at && !(len % (old ? 4 : 8)));
        CHECK(memchr(buf + at + name, 0, len - name - old));
        if (!strcmp(buf + at + name, ".")) {
          CHECK(buf[at + (old ? len - 1 : 18)] == 4);  // DT_DIR
          dot++;
        }
        at += len;
      }
    }
    CHECK(n == 0 && dot == 1 && !close(fd));
  }
}
static void files(void) {
  int fd = memfd_create("i386", 0);
  CHECK(fd >= 0);
  struct iovec v[] = {{"ab", 2}, {"cd", 2}};
  CHECK(writev(fd, v, 2) == 4);
  uint8_t statbuf[97] = {[96] = 0xa5};
  CHECK(syscall(197, fd, statbuf) == 0 && statbuf[96] == 0xa5);
  int64_t size;
  memcpy(&size, statbuf + 44, 8);
  CHECK(size == 4);
  struct stat st;
  CHECK(fstat(fd, &st) == 0 && st.st_size == 4);
  off_t at = ((off_t)1 << 33) + 3;
  CHECK(lseek(fd, at, SEEK_SET) == at && lseek(fd, 0, SEEK_SET) == 0);
  char out[5] = {0};
  CHECK(pread(fd, out, 4, 0) == 4 && !strcmp(out, "abcd"));
  uint32_t tv[3] = {0, 0, 0x12345678};
  CHECK(syscall(265, 0, tv) == 0 && tv[0] > 1700000000 && tv[2] == 0x12345678);
  CHECK(syscall(265, 0, (void *)0xfffffffc) == -1 && errno == EFAULT);
  struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 3, .l_len = 1};
  CHECK(!fcntl(fd, F_GETLK, &lock) && lock.l_type == F_UNLCK);
  CHECK(!close(fd));
  int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
  CHECK(id >= 0);
  int *page = shmat(id, NULL, 0);
  CHECK(page != (void *)-1);
  *page = 1234;
  struct shmid_ds info;
  CHECK(shmctl(id, IPC_STAT, &info) == 0 && info.shm_segsz == 4096 && info.shm_cpid == getpid() && info.shm_nattch == 1);
  CHECK(!shmctl(id, IPC_RMID, NULL) && *page == 1234 && !shmdt(page));
  id = syscall(395, IPC_PRIVATE, 8192, IPC_CREAT | 0600);
  CHECK(id >= 0);
  page = (int *)syscall(397, id, NULL, 0);
  CHECK(page != (void *)-1);
  uint32_t ds[22] = {[21] = 0xdecafbad};
  CHECK(!syscall(396, id, IPC_STAT, ds) && ds[9] == 8192 && ds[18] == 1 && ds[21] == 0xdecafbad);
  CHECK(!syscall(398, page) && !syscall(396, id, IPC_RMID, NULL));
}
static void sockets(void) {
  int fds[2];
  CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
  int32_t timeout[3] = {1, 0, 0x42424242};
  socklen_t len = sizeof timeout;
  CHECK(!setsockopt(fds[0], SOL_SOCKET, 20, timeout, 8));  // SO_RCVTIMEO_OLD
  timeout[0] = 0;
  CHECK(!getsockopt(fds[0], SOL_SOCKET, 20, timeout, &len));
  CHECK(len == 8 && timeout[0] == 1 && !timeout[1] && timeout[2] == 0x42424242);
  int ep = epoll_create1(0);
  // Only the 12 bytes of an x86 event are accessible at the end of this page.
  char *pages = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(pages != MAP_FAILED && !mprotect(pages + 4096, 4096, PROT_NONE));
  struct epoll_event *event = (void *)(pages + 4096 - sizeof *event);
  *event = (struct epoll_event){.events = EPOLLIN, .data.u64 = 0xabcd1234567890efULL};
  CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fds[0], event));
  CHECK(send(fds[1], "x", 1, 0) == 1);
  event->data.u64 = 0;
  CHECK(epoll_wait(ep, event, 1, 1000) == 1 && event->data.u64 == 0xabcd1234567890efULL);
  CHECK(!munmap(pages, 8192));
  char c;
  CHECK(recv(fds[0], &c, 1, 0) == 1 && c == 'x');
  // Pass an fd with a 12-byte cmsghdr. Mix the old socketcall and the
  // direct syscall, including a buffer just large enough for one fd.
  struct iovec io = {&c, 1};
  union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
  struct msghdr msg = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = control.bytes, .msg_controllen = sizeof control};
  struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
  h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(h), fds + 1, sizeof(int));
  unsigned long params[] = {fds[1], (unsigned long)&msg, 0};
  CHECK(syscall(102, 16, params) == 1);
  memset(&control, 0, sizeof control);
  CHECK(syscall(372, fds[0], &msg, 0) == 1 && !(msg.msg_flags & MSG_CTRUNC));
  CHECK(msg.msg_controllen == sizeof control && h->cmsg_len == CMSG_LEN(sizeof(int)) && h->cmsg_type == SCM_RIGHTS);
  int copy;
  memcpy(&copy, CMSG_DATA(h), sizeof copy);
  CHECK(copy != fds[1] && write(copy, "z", 1) == 1);
  uint32_t set[2] = {1u << fds[0], 0xdecafbad};
  CHECK(syscall(142, fds[0] + 1, set, 0, 0, 0) == 1 && set[1] == 0xdecafbad);
  CHECK(read(fds[0], &c, 1) == 1 && c == 'z');
  struct ifconf ifc = {0};
  CHECK(!ioctl(fds[0], SIOCGIFCONF, &ifc) && ifc.ifc_len > 0 && ifc.ifc_len % sizeof(struct ifreq) == 0);
  close(copy);
  close(ep); close(fds[0]); close(fds[1]);
}
static void filter(void) {
  struct sock_filter code[] = {
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x40000003, 1, 0),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getppid, 0, 1),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | 42),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {sizeof code / sizeof *code, code};
  CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
  CHECK(!syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog));
  CHECK(syscall(SYS_getppid) == -1 && errno == 42);
}
int main(int argc, char **argv) {
  struct utsname u;
  CHECK(!uname(&u) && !strcmp(u.machine, "i686"));
  int saved = personality(PER_LINUX32);
  CHECK(saved >= 0 && personality(0xffffffff) == PER_LINUX32);
  CHECK(!uname(&u) && !strcmp(u.machine, "i686"));
  CHECK(personality(saved) == PER_LINUX32);
  CHECK(getauxval(AT_PHENT) == 32 && getauxval(AT_PAGESZ) == 4096 && !strcmp((char *)getauxval(AT_PLATFORM), "i686"));
  if (argc == 2 && !strcmp(argv[1], "child")) {
    printf("i686 %s\n", argv[0]);
    return 0;
  }
  threads();
  directories();
  files();
  sockets();
  filter();
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    CHECK(local == 42);
    execl("/proc/self/exe", "renamed", "child", NULL);
    _exit(2);
  }
  int status;
  CHECK(waitpid(child, &status, 0) == child && status == 0);
  puts("i386 ok");
  return 0;
}
