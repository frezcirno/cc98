typedef struct Vec2 {
  int x;
  int y;
} Vec2;

typedef struct Rect {
  Vec2 origin;
  Vec2 size;
} Rect;

int area(Rect* r) {
  return r->size.x * r->size.y + r->origin.x + r->origin.y;
}

int main() {
  Rect rects[3];
  for (int i = 0; i < 3; i++) {
    rects[i].origin.x = i + 1;
    rects[i].origin.y = i + 2;
    rects[i].size.x = i + 3;
    rects[i].size.y = i + 4;
  }
  int total = 0;
  for (int i = 0; i < 3; i++) {
    total += area(&rects[i]);
  }
  return total & 255;
}
