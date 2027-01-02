#ifndef _CC98_SYS_TIME_H
#define _CC98_SYS_TIME_H

#include <sys/types.h>
#include <time.h>

struct timeval {
  time_t tv_sec;
  long tv_usec;
};

int gettimeofday(struct timeval *tv, void *tz);
int utimes(const char *filename, const struct timeval times[2]);

#endif
