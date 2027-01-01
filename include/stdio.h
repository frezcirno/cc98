#ifndef _CC98_STDIO_H
#define _CC98_STDIO_H

#include <stddef.h>

typedef struct _IO_FILE FILE;
extern FILE *stdin;
extern FILE *stdout;
extern FILE *stderr;

int printf(const char *fmt, ...);
int fprintf(FILE *stream, const char *fmt, ...);
int sprintf(char *buf, const char *fmt, ...);
int snprintf(char *buf, size_t n, const char *fmt, ...);
int puts(const char *s);
int putchar(int c);
int fputs(const char *s, FILE *stream);
FILE *fopen(const char *path, const char *mode);
int fclose(FILE *stream);
char *fgets(char *s, int size, FILE *stream);

#define EOF (-1)

#endif
