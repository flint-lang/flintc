#include <stddef.h>
#include <stdio.h>

void print(char *text) {
    size_t len = *(size_t *)(text - sizeof(size_t));
    printf("len = %lu\n", len);
    printf("%s\n", text);
}
