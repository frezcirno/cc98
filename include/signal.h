#ifndef _CC98_SIGNAL_H
#define _CC98_SIGNAL_H

typedef int sig_atomic_t;
typedef void (*__sighandler_t)(int);
#define SIG_DFL ((__sighandler_t)0)
#define SIG_IGN ((__sighandler_t)1)
#define SIG_ERR ((__sighandler_t)-1)
#define SIGINT 2
#define SIGABRT 6
#define SIGSEGV 11
#define SIGTERM 15
#define SIGWINCH 28
__sighandler_t signal(int sig, __sighandler_t handler);
int raise(int sig);

#endif
