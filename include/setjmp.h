#ifndef _CC98_SETJMP_H
#define _CC98_SETJMP_H

/* glibc: struct __jmp_buf_tag is 200 bytes */
typedef long jmp_buf[25];
int setjmp(jmp_buf env);
int _setjmp(jmp_buf env);
void longjmp(jmp_buf env, int val);
void _longjmp(jmp_buf env, int val);

#endif
