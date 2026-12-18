#include "common/secure_zero.h"

void secure_zero(void *data, size_t size) {
    if (data == NULL || size == 0) {
        return;
    }
    volatile unsigned char *bytes = data;
    for (size_t i = 0; i < size; ++i) {
        bytes[i] = 0;
    }
}
