#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
static double now(void){ struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return t.tv_sec+t.tv_nsec*1e-9; }
static unsigned long long fib(int n){ return n<2?n:fib(n-1)+fib(n-2); }
static void qs(int *a,long n){ if(n<2)return; int p=a[n/2]; long i=0,j=n-1; while(i<=j){ while(a[i]<p)i++; while(a[j]>p)j--; if(i<=j){int t=a[i];a[i]=a[j];a[j]=t;i++;j--;} } qs(a,j+1); qs(a+i,n-i); }
static pthread_mutex_t m=PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cv=PTHREAD_COND_INITIALIZER; static int turn=0, N_PP=50000;
static void *pp(void *x){ for(int i=0;i<N_PP;i++){ pthread_mutex_lock(&m); while(turn!=1) pthread_cond_wait(&cv,&m); turn=0; pthread_cond_signal(&cv); pthread_mutex_unlock(&m);} return 0; }
int main(int argc,char**argv){
  double t; volatile unsigned long long sink=0;
  t=now(); unsigned long long h=1469598103934665603ULL; for(long i=0;i<300000000;i++){ h^=i; h*=1099511628211ULL; } sink=h; printf("loop      %.3f\n",now()-t);
  int n=5000000; int *a=malloc(n*4); srand(1); for(int i=0;i<n;i++)a[i]=rand(); t=now(); qs(a,n); printf("qsort     %.3f\n",now()-t);
  volatile int fn=38; t=now(); sink=fib(fn); printf("fib       %.3f\n",now()-t);
  t=now(); for(int i=0;i<300000;i++) sink+=getppid(); printf("getppid   %.3f\n",now()-t);
  int fd=open("/dev/null",O_WRONLY); t=now(); for(int i=0;i<300000;i++) write(fd,"x",1); printf("write     %.3f\n",now()-t);
  t=now(); for(int i=0;i<2000;i++){ char p[64]; snprintf(p,64,"f%d",i); int f=open(p,O_CREAT|O_WRONLY,0644); write(f,p,8); close(f); struct stat s; stat(p,&s); unlink(p);} printf("files     %.3f\n",now()-t);
  t=now(); for(int i=0;i<20000;i++){ void *p=malloc(1<<20); memset(p,1,4096); free(p);} printf("malloc    %.3f\n",now()-t);
  pthread_t th; pthread_create(&th,0,pp,0); t=now(); for(int i=0;i<N_PP;i++){ pthread_mutex_lock(&m); while(turn!=0) pthread_cond_wait(&cv,&m); turn=1; pthread_cond_signal(&cv); pthread_mutex_unlock(&m);} pthread_join(th,0); printf("pingpong  %.3f\n",now()-t);
  t=now(); for(int i=0;i<100;i++){ pid_t p=fork(); if(!p) _exit(0); waitpid(p,0,0);} printf("fork      %.3f\n",now()-t);
  t=now(); for(int i=0;i<50;i++){ pid_t p=fork(); if(!p){ execl("/bin/true","true",(char*)0); _exit(1);} waitpid(p,0,0);} printf("forkexec  %.3f\n",now()-t);
  return (int)(sink&0);
}
