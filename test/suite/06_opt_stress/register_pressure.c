// Reverse arguments through an indirect call. Keep many values live past it.
typedef long (*Fn)(long, long, long, long, long, long, long, long);
long combine(long a, long b, long c, long d, long e, long f, long g, long h) {
    return a + 3*b + 5*c + 7*d + 11*e + 13*f + 17*g + 19*h;
}
long run(Fn fn, long a, long b, long c, long d, long e, long f, long g, long h) {
    long x = a+b, y = c+d, z = e+f, w = g+h;
    long t = fn(h,g,f,e,d,c,b,a);
    if (t > 10) t += fn(b,a,d,c,f,e,h,g);
    return t + a*b + c*d + e*f + g*h + x*y + z*w + x*z + y*w;
}
int main(void) {
    return run(combine,1,2,3,4,5,6,7,8) % 251;
}
