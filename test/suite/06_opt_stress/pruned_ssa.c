int dead(int c) {
    int x=0;
    if (c) x=1; else x=2;
    x=9; return x;
}
int needed(int c) {
    int x=0;
    if (c) x=1; else x=2;
    return x;
}
int update(int n) {
    int x=7;
    for (int i=0;i<n;i++) x=x+2;
    return x;
}
int through(int n) {
    int x=5;
    for(int i=0;i<n;i++) {
        if (i%3 == 0) continue;
        if (i%2) x+=i;
        else x-=i;
    }
    return x;
}
int main(void) {
    return !(dead(1)==9 && dead(0)==9 && needed(0)==2 && needed(1)==1 &&
        update(4)==15 && update(0)==7 && through(6)==5);
}
