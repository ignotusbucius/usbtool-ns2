// usbcopy shatest: the startup SHA-256 self-test (4.1.1). copy and verify hash with the same function, so a fault that
// made different data hash equal would pass a corrupt copy (and let a move delete its source): before the first job,
// main() runs both implementations (the hardware one copy.c uses on the console, and the software one) over fixed
// vectors and refuses every copy and move when either fails. Pure (no libnx): host-tested with faulty implementations.
#pragma once
#include <stddef.h>

typedef struct {
    size_t ctx_size;                                       // bytes of the implementation's context
    void (*init)(void* ctx);
    void (*update)(void* ctx, const void* data, size_t n);
    void (*hex)(void* ctx, char out[65]);                  // finish: lowercase hex of the digest
} ShaImpl;

// 0 when `impl` gives the expected digest of "", "abc", the 56-byte FIPS 180-2 vector and a 1 MiB pattern fed in
// pieces of 1, 63, 64, 65, 4096 bytes and the rest; else the number of the first failing vector (1..4), or -1 when no
// memory for the context / pattern.
int sha_selftest(const ShaImpl* impl);
