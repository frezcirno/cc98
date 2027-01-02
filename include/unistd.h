#ifndef _CC98_UNISTD_H
#define _CC98_UNISTD_H

#include <stddef.h>
#include <sys/types.h>

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4

#define _SC_PAGESIZE 30
#define _SC_PAGE_SIZE _SC_PAGESIZE

int isatty(int fd);
int close(int fd);
long read(int fd, void *buf, size_t n);
long write(int fd, const void *buf, size_t n);
long pread(int fd, void *buf, size_t n, off_t offset);
long pwrite(int fd, const void *buf, size_t n, off_t offset);
off_t lseek(int fd, off_t offset, int whence);
int ftruncate(int fd, off_t length);
int fsync(int fd);
int fdatasync(int fd);
int access(const char *pathname, int mode);
int unlink(const char *pathname);
int rmdir(const char *pathname);
char *getcwd(char *buf, size_t size);
int chdir(const char *path);
int fchown(int fd, unsigned int owner, unsigned int group);
unsigned int geteuid(void);
int getpid(void);
pid_t fork(void);
int execvp(const char *file, char *const argv[]);
int execv(const char *pathname, char *const argv[]);
unsigned int sleep(unsigned int seconds);
int usleep(unsigned int usec);
long sysconf(int name);
long readlink(const char *pathname, char *buf, size_t bufsiz);

#endif
