// This helper has no observable memory access, but need not terminate.
int count(int n) {
    if (n < 0) for (;;) {}
    int sum = 0;
    for (int i=0; i<n; i++) sum += i;
    return sum;
}
int guarded_count(int n, int arg) {
    int sum = 0;
    for (int i=0; i<n; i++) sum += count(arg);
    return sum;
}
int main(void) {
    int sum = 0;
    for (int j=0; j<5; ++j) sum += count(10);
    if (guarded_count(0,-1) != 0) return 1;
    return sum != 225;
}
