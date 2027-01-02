struct Point { int x, y; };
struct Packet {
    int tag;
    union { int a; int b; };
    struct Point p;
};
struct Point *ptr = &(struct Point){.x=3, .y=4};
struct Packet s = {8, 9, {10, 11}};
int main(void) {
    return !(ptr->x==3 && ptr->y==4 && s.b==9 && s.p.x==10 && s.p.y==11);
}
