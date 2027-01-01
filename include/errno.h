#ifndef _CC98_ERRNO_H
#define _CC98_ERRNO_H

int *__errno_location(void);
#define errno (*__errno_location())
#define EDOM 33
#define ERANGE 34
#define ENOENT 2
#define EINTR 4
#define EINVAL 22

#endif
