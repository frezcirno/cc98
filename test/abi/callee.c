#include <stdarg.h>
int divide(int d) { return 42 / d; }
int guarded(int n, int d) {
    int s = 0;
    for (int i = 0; i < n; ++i) s += divide(d);
    return s;
}
float twice(float a) { return a + a; }
double twice_d(double a) { return a + a; }
double cast32(double x) { return (double)(float)x; }
double u_to_d(unsigned long x) { return x; }
unsigned long d_to_u(double x) { return x; }
int widths(float a) { return sizeof(a + a) + sizeof(1.0f); }
float ninth(float a,float b,float c,float d,float e,float f,float g,float h,float i) {
    return a + i;
}
long variadic(int n, ...) {
    va_list ap, copy;
    va_start(ap,n);
    va_copy(copy,ap);
    long s = va_arg(copy,long);
    va_end(copy);
    for (int i=0; i<n; ++i) s += va_arg(ap,long);
    double x = va_arg(ap,double);
    va_end(ap);
    return s + (long)(2.0*x);
}
double variadic_fp(double first, ...) {
    va_list ap;
    va_start(ap,first);
    double x = va_arg(ap,double);
    va_end(ap);
    return first + x;
}
struct Large { long a, b, c; };
struct Large large(struct Large p) { p.b += p.c; return p; }
struct Pair { double a; long b; };
struct Pair pair(struct Pair p) {
    p.a += 1.0;
    p.b += 2;
    return p;
}
struct FPair { float a; float b; };
struct FPair fpair(struct FPair p) {
    p.a += 1.0f;
    p.b *= 2.0f;
    return p;
}
struct FIPair { float a; int b; };
struct FIPair fipair(struct FIPair p) {
    p.a += 0.5f;
    p.b += 3;
    return p;
}
struct Aligned { char c; _Alignas(16) int i; };
int layout(void) {
    struct Aligned s;
    return _Alignof(struct Aligned)==16 && sizeof(s)==32 &&
           ((unsigned long)&s.i & 15)==0 && (char*)&s.i-(char*)&s==16;
}
void read_twice(volatile int *p) { (void)*p; (void)*p; }
void write_twice(volatile int *p) { *p=1; *p=2; }
void inline_volatile(volatile int *p) { read_twice(p); write_twice(p); }
