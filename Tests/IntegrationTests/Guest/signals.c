#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <ucontext.h>
#include <sys/time.h>
#include <setjmp.h>
#include <errno.h>
#include <sys/sysmacros.h>
#include <sys/socket.h>
#include <sys/stat.h>
static volatile int hits; static volatile unsigned long seen_pc;
static void h(int s, siginfo_t *si, void *u){ ucontext_t *uc=u; seen_pc=uc->uc_mcontext.pc; hits++; }
static sigjmp_buf jb; static void hj(int s){ siglongjmp(jb,1); }
int main(){
  struct sigaction sa={0}; sa.sa_sigaction=h; sa.sa_flags=SA_SIGINFO|SA_RESTART; sigaction(SIGUSR1,&sa,0);
  double d=1.5; raise(SIGUSR1); d*=2; printf("siginfo handler hits=%d pc_nonzero=%d fp_ok=%d\n",hits,seen_pc!=0,d==3.0);
  sigset_t m; sigemptyset(&m); sigaddset(&m,SIGTERM); sigprocmask(SIG_BLOCK,&m,0); raise(SIGTERM); printf("blocked SIGTERM survived\n");
  sigset_t p; sigpending(&p); printf("SIGTERM pending=%d\n", sigismember(&p,SIGTERM));
  signal(SIGTERM, SIG_IGN); sigprocmask(SIG_UNBLOCK,&m,0); printf("unblocked with SIG_IGN, alive\n");
  signal(SIGALRM,hj); struct itimerval it={{0,0},{0,50000}}; if(!sigsetjmp(jb,1)){ setitimer(ITIMER_REAL,&it,0); for(;;) pause(); } printf("alarm + siglongjmp ok\n");
  int sv[2]; socketpair(AF_UNIX,SOCK_STREAM,0,sv); char b[8]; ssize_t n=recv(sv[0],b,8,MSG_DONTWAIT); printf("recv MSG_DONTWAIT -> %zd errno=%d (want -1/11)\n",n,errno);
  struct stat st; stat("/dev/null",&st); printf("/dev/null major=%u minor=%u\n",major(st.st_rdev),minor(st.st_rdev));
  return 3;
}
