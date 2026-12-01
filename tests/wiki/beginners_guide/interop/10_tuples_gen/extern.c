#include <stdio.h>

void print_struct(struct {
    int a;
    float b;
} s) {
    printf("s.(a, b) = (%i, %f)\n", s.a, s.b);
}
