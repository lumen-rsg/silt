#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

void libressl_arc4random_buf(void* buf, size_t n) {
    uint8_t* p = (uint8_t*)buf;
    while (n > 0) {
        size_t chunk = n > 256U ? 256U : n;
        if (getentropy(p, chunk) != 0) _exit(1);
        p += chunk;
        n -= chunk;
    }
}

uint32_t libressl_arc4random(void) {
    uint32_t v = 0;
    libressl_arc4random_buf(&v, sizeof(v));
    return v;
}
