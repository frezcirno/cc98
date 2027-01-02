// Both the RHS and LHS may die at a two-address x86 operation.
void transform(float *out, const float *a, const float *b, int count) {
    for (int i=0; i<count; ++i) {
        out[i] = (a[i] - b[i] * 0.5f) / (b[i] + 1.0f);
    }
}
void scale(double *out, const double *in, int count) {
    for (int i=0; i<count; ++i) {
        out[i] = 1.0 / (in[i] + 1.0) - out[i];
    }
}
float rounded(float a, float b) {
    return (a + b) - a;
}
int main(void) {
    float a[] = {8.5f, 9.5f, 11.5f};
    float b[] = {1.0f, 3.0f, 7.0f};
    float out[3];
    double x[] = {1.0, 3.0, 7.0};
    double y[] = {1.0, 2.0, 3.0};
    transform(out, a, b, 3);
    scale(y, x, 3);
    if (out[0] != 4 || out[1] != 2 || out[2] != 1) return 1;
    if (y[0] != -0.5 || y[1] != -1.75 || y[2] != -2.875) return 2;
    if (rounded(16777216.0f, 1.0f) != 0.0f) return 3;
    return 0;
}
