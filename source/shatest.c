// usbcopy shatest (see shatest.h). Pure.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "shatest.h"

#define PATTERN_BYTES (1u << 20)

// pattern byte i = (i * 2654435761) >> 24 (low 8 bits); its sha256 computed with Python's hashlib
static const char kEmpty[] = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
static const char kAbc[] = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
static const char kFips56[] = "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1";
static const char kPattern[] = "ca6073392ee71dbd1a2d356c3caa233f8f828ae17f8f8ba8570ee3491be128ab";

static int one(const ShaImpl* m, void* ctx, const uint8_t* p, size_t n, const size_t* pieces, const char* want) {
    char got[65] = {0};
    m->init(ctx);
    size_t off = 0;
    for (const size_t* k = pieces; *k && off < n; k++) {
        const size_t take = *k > n - off ? n - off : *k;
        m->update(ctx, p + off, take);
        off += take;
    }
    if (off < n) m->update(ctx, p + off, n - off);
    m->hex(ctx, got);
    return strcmp(got, want) == 0;
}

int sha_selftest(const ShaImpl* m) {
    if (!m || !m->init || !m->update || !m->hex || !m->ctx_size) return -1;
    void* ctx = calloc(1, m->ctx_size);
    uint8_t* pat = malloc(PATTERN_BYTES);
    if (!ctx || !pat) {
        free(ctx);
        free(pat);
        return -1;
    }
    for (uint32_t i = 0; i < PATTERN_BYTES; i++) pat[i] = (uint8_t)(((uint64_t)i * 2654435761u) >> 24);
    static const size_t whole[] = {0};
    static const size_t pieces[] = {1, 63, 64, 65, 4096, 0};
    static const char fips[] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    int bad = 0;
    if (!one(m, ctx, (const uint8_t*)"", 0, whole, kEmpty)) bad = 1;
    else if (!one(m, ctx, (const uint8_t*)"abc", 3, whole, kAbc)) bad = 2;
    else if (!one(m, ctx, (const uint8_t*)fips, 56, whole, kFips56)) bad = 3;
    else if (!one(m, ctx, pat, PATTERN_BYTES, pieces, kPattern)) bad = 4;
    free(pat);
    free(ctx);
    return bad;
}
