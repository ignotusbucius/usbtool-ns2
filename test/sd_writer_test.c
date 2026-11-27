// Real copy engine, fake independent USB/SD handles. Rendezvous proves overlap without a speed threshold.
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "copy.h"

static const char *src, *dir, *part, *dst; // one job at a time, fixed before a worker starts
enum Handle { IN, OUT, CHECK };
enum Case { NORMAL, FOREIGN_WITH_FINAL, FOREIGN_WITHOUT_FINAL, SHORT_IO, SMALL, START_FAIL, ALLOC_FAIL,
            STOP_DRAIN, STOP_CLOSE, OPEN_FAIL, IN_CLOSE_FAIL, SIZE_SHORT, SIZE_LONG, IN_OVERSIZE,
            FOREIGN_AFTER_STOP, SKIP_WRITE, SKIP_CHECK,
            SKIP_THEN_STOP, LATE_STOP, LATE_SKIP_STOP, IN_FAIL, OUT_FAIL, OUT_FAIL_STOP, PERIODIC_FAIL, FINAL_SYNC_FAIL,
            OUT_CLOSE_FAIL, CREATE_RACE, DEST_RACE, CORRUPT, MOVE_TRIES_SKIP,
            MOVE_DEFER_OK, MOVE_DEFER_IO, MOVE_DEFER_NO_SYNC, MOVE_DEFER_CORRUPT, MOVE_DEFER_STOP, CASE_COUNT };
static int deferred_case(enum Case c) { return c >= MOVE_DEFER_OK && c < CASE_COUNT; }
static int move_case(enum Case c) { return c == MOVE_TRIES_SKIP || deferred_case(c); }
typedef struct {
    enum Case mode;
    pthread_t owner, sd_worker;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    int reverse, thread_started, thread_joined, try_thread, alloc_chunks, worker, gated;
    int write_entered, read_entered, close_entered, release, stop_polls;
    int handles[3], opened[3], closed[3];
    int have_part, have_final, removed, deleted, syncs, verified_reads, skip_sent, final_rechecked;
    int deferred, plan_flush, end_flush, committed;
    size_t size, actual_size, in, out, check;
    uint8_t* data;
} Fake;

static Fake* active;
void* __real_malloc(size_t);
void* __wrap_malloc(size_t n) {
    Fake* f = active;
    if (f && n == COPY_CHUNK && ++f->alloc_chunks == 2 && f->mode == ALLOC_FAIL) return NULL;
    return __real_malloc(n);
}
int __real_pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
int __wrap_pthread_create(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* p) {
    Fake* f = active;
    ++f->try_thread;
    if (f->mode == START_FAIL) return EAGAIN;
    // Mark before creating so the worker can check ownership even if it runs first.
    f->thread_started = 1;
    const int rc = __real_pthread_create(t, attr, fn, p);
    assert(rc == 0);
    return rc;
}
int __real_pthread_join(pthread_t, void**);
int __wrap_pthread_join(pthread_t t, void** p) {
    const int rc = __real_pthread_join(t, p);
    if (!rc) ++active->thread_joined;
    return rc;
}

static void owner(Fake* f) { assert(pthread_equal(pthread_self(), f->owner)); }
static void sd(Fake* f, int first) {
    if (first) {
        assert((!pthread_equal(pthread_self(), f->owner)) == f->worker);
        f->sd_worker = pthread_self();
    }
    if (f->worker) assert(pthread_equal(pthread_self(), f->sd_worker));
    else owner(f);
}
static void input(Fake* f, int first) { if (f->reverse) sd(f, first); else owner(f); }
static void output(Fake* f, int first) { if (f->reverse) owner(f); else sd(f, first); }
static void drained(Fake* f) { owner(f); assert(f->thread_joined == f->thread_started); }
static uint64_t now_(void* ctx) {
    (void)ctx;
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
static int stat_(void* ctx, const char* p, int* d, uint64_t* sz) {
    Fake* f = ctx;
    owner(f);
    *d = !strcmp(p, dir);
    *sz = 0;
    if (*d) return 0;
    if (!strcmp(p, src) && !f->deleted) { *sz = f->size; return 0; }
    if (!strcmp(p, part) && f->have_part) { *sz = f->out; return 0; }
    if (!strcmp(p, dst)) {
        if (f->closed[OUT]) f->final_rechecked = 1;
        if (f->mode == DEST_RACE && f->closed[CHECK]) { *sz = 123; return 0; }
        if (f->have_final) { *sz = f->out; return 0; }
    }
    return -ENOENT;
}
static int space_(void* ctx, const char* p, uint64_t* b, uint32_t* c) {
    owner(ctx);
    assert(!strcmp(p, dir));
    *b = UINT64_C(1) << 40;
    *c = 4096;
    return 0;
}
static uint64_t max_(void* ctx, const char* p) { owner(ctx); (void)p; return UINT64_MAX; }
static int path_ok(void* ctx, const char* p) { owner(ctx); (void)p; return 0; }
static void defer_(void* ctx, const char* p, int on) {
    Fake* f = ctx;
    owner(f);
    assert(!strcmp(p, dir) && f->deferred != on && f->plan_flush == 1);
    if (on) assert(!f->opened[IN] && !f->end_flush);
    else assert(f->end_flush == 1);
    f->deferred = on;
}
static int flush_(void* ctx, const char* p) {
    Fake* f = ctx;
    drained(f);
    assert(!strcmp(p, dir));
    if (!f->deferred) {
        assert(!f->opened[IN] && !f->opened[OUT] && !f->plan_flush++);
        return 0;
    }
    assert(f->plan_flush == 1 && !f->end_flush++ && !f->deleted && f->closed[IN] && f->closed[OUT]);
    if (f->mode == MOVE_DEFER_STOP || f->mode == MOVE_DEFER_CORRUPT) {
        assert(!f->have_final && !f->have_part && f->removed == 1);
        return 0;
    }
    assert(f->have_final && f->closed[CHECK] && f->check == f->size);
    if (f->mode == MOVE_DEFER_IO) return -EIO;
    if (f->mode == MOVE_DEFER_NO_SYNC) return -EOPNOTSUPP;
    f->committed = 1;
    return 0;
}
static int open_(void* ctx, const char* p, void** h) {
    Fake* f = ctx;
    const enum Handle k = !strcmp(p, src) ? IN : CHECK;
    if (k == IN) {
        input(f, 1);
        if (f->mode == OPEN_FAIL) return -EACCES;
    } else {
        drained(f);
        assert(!strcmp(p, part) && f->have_part && f->closed[IN] && f->closed[OUT] && f->syncs);
    }
    assert(!f->opened[k]++);
    *h = f->handles + k;
    return 0;
}
static int create_(void* ctx, const char* p, void** h) {
    Fake* f = ctx;
    output(f, 1);
    assert(f->opened[IN] == 1);
    assert(!strcmp(p, part) && !f->have_part);
    f->have_part = 1;
    if (f->mode == CREATE_RACE) return -EEXIST;
    assert(!f->opened[OUT]++);
    *h = f->handles + OUT;
    return 0;
}
static uint8_t pattern(size_t off) { return (uint8_t)(off / 3079u + off % 251u); }
static long long read_(void* ctx, void* h, void* buf, size_t n) {
    Fake* f = ctx;
    if (h == f->handles + CHECK) {
        drained(f);
        if (!n || f->check == f->out) return 0;
        if (n > f->out - f->check) n = f->out - f->check;
        memcpy(buf, f->data + f->check, n);
        if ((f->mode == CORRUPT || f->mode == MOVE_DEFER_CORRUPT) && f->check == 0) ((uint8_t*)buf)[0] ^= 1;
        f->check += n;
        ++f->verified_reads;
        return (long long)n;
    }
    input(f, 0);
    assert(h == f->handles + IN && f->opened[OUT]);
    if (f->gated && f->in == COPY_CHUNK) {
        pthread_mutex_lock(&f->lock);
        f->read_entered = 1;
        pthread_cond_broadcast(&f->wake);
        while (!f->write_entered || (f->reverse && (f->mode == STOP_DRAIN || f->mode == OUT_FAIL_STOP) && !f->release))
            pthread_cond_wait(&f->wake, &f->lock);
        pthread_mutex_unlock(&f->lock);
        if (f->mode == IN_FAIL) return -EIO;
    }
    if (f->mode == IN_OVERSIZE && f->in) return (long long)n + 1;
    if (n > f->actual_size - f->in) n = f->actual_size - f->in;
    if (f->mode == SHORT_IO && n > 10) n -= 7;
    for (size_t i = 0; i < n; ++i) ((uint8_t*)buf)[i] = pattern(f->in + i);
    f->in += n;
    return (long long)n;
}
static long long write_(void* ctx, void* h, const void* buf, size_t n) {
    Fake* f = ctx;
    output(f, 0);
    assert(h == f->handles + OUT);
    if (f->gated && !f->out) {
        pthread_mutex_lock(&f->lock);
        f->write_entered = 1;
        pthread_cond_broadcast(&f->wake);
        while (!f->read_entered || (!f->reverse && f->mode == STOP_DRAIN && !f->release))
            pthread_cond_wait(&f->wake, &f->lock);
        pthread_mutex_unlock(&f->lock);
    }
    if (f->mode == OUT_FAIL || f->mode == OUT_FAIL_STOP) return -ENOSPC;
    if (f->mode == SHORT_IO && n > 16) n /= 2;
    assert(n <= f->actual_size - f->out);
    memcpy(f->data + f->out, buf, n);
    f->out += n;
    return (long long)n;
}
static int sync_(void* ctx, void* h) {
    Fake* f = ctx;
    output(f, 0);
    assert(h == f->handles + OUT && !f->closed[OUT]);
    ++f->syncs;
    if (f->mode == PERIODIC_FAIL && f->syncs == 1) return -EIO;
    if (f->mode == FINAL_SYNC_FAIL && f->syncs == 2) return -EIO;
    return 0;
}
static int close_(void* ctx, void* h) {
    Fake* f = ctx;
    const enum Handle k = (int*)h - f->handles;
    assert(k >= IN && k <= CHECK);
    if (k == IN) input(f, 0);
    else if (k == OUT) output(f, 0);
    else drained(f);
    if (k == IN && f->mode == STOP_CLOSE) {
        pthread_mutex_lock(&f->lock);
        f->close_entered = 1;
        pthread_cond_broadcast(&f->wake);
        while (!f->release) pthread_cond_wait(&f->wake, &f->lock);
        pthread_mutex_unlock(&f->lock);
    }
    if (k == OUT && f->reverse) drained(f);
    assert(f->opened[k] && !f->closed[k]++);
    return ((k == OUT && f->mode == OUT_CLOSE_FAIL) || (k == IN && f->mode == IN_CLOSE_FAIL)) ? -EIO : 0;
}
static int publish_(void* ctx, const char* a, const char* b) {
    Fake* f = ctx;
    drained(f);
    assert(!strcmp(a, part) && !strcmp(b, dst) && f->have_part && !f->have_final);
    assert(f->closed[IN] && f->closed[OUT] && f->syncs && f->out == f->size);
    f->have_part = 0;
    f->have_final = 1;
    return 0;
}
static int remove_(void* ctx, const char* p) {
    Fake* f = ctx;
    drained(f);
    if (!strcmp(p, part)) {
        assert(f->have_part && !f->have_final && f->closed[OUT] && !f->removed);
        f->have_part = 0;
        ++f->removed;
    } else {
        assert(!strcmp(p, src) && move_case(f->mode) && f->have_final && f->closed[CHECK] && f->check == f->size);
        if (deferred_case(f->mode)) assert(f->committed);
        ++f->deleted;
    }
    return 0;
}
static int progress_(void* ctx, const CopyProgress* p) {
    Fake* f = ctx;
    owner(f);
    if (p->verifying) drained(f);
    if (f->mode == STOP_DRAIN || f->mode == STOP_CLOSE || f->mode == OUT_FAIL_STOP) {
        int stop = 0;
        pthread_mutex_lock(&f->lock);
        if (!f->release && (f->mode == STOP_CLOSE ? f->close_entered : f->read_entered)) {
            assert(!p->verifying);
            if (f->mode == STOP_DRAIN) assert(p->file_done == (f->reverse ? COPY_CHUNK : 0u));
            else if (f->mode == OUT_FAIL_STOP) assert(!p->file_done && !f->syncs);
            else assert(p->file_done == f->size && f->syncs == 1);
            // For reverse drain, one call may be the completed first write; require two more.
            stop = ++f->stop_polls == (f->mode == STOP_DRAIN && f->reverse ? 3 : 2);
            if (stop) {
                f->release = 1;
                pthread_cond_broadcast(&f->wake);
            }
        }
        pthread_mutex_unlock(&f->lock);
        if (stop) return COPY_STOP;
    }
    if ((f->mode == LATE_STOP || f->mode == LATE_SKIP_STOP) && f->final_rechecked) return COPY_STOP;
    if (f->mode == SKIP_THEN_STOP && p->skip_pending && p->file_done) return COPY_STOP;
    if (!f->skip_sent && p->skip_allowed &&
        (((f->mode == SKIP_WRITE || f->mode == SKIP_THEN_STOP || f->mode == LATE_SKIP_STOP) && !p->verifying) ||
         (f->mode == SKIP_CHECK && p->verifying && p->file_done > 0))) {
        ++f->skip_sent;
        return COPY_SKIP_CHECK;
    }
    if (move_case(f->mode)) assert(!p->skip_allowed && !p->skip_pending);
    if (f->mode == MOVE_DEFER_STOP && p->verifying) return COPY_STOP;
    return 0;
}

static void run(enum Case c, int reverse) {
    src = reverse ? "sdmc:/test/file.bin" : "ums0:/test/file.bin";
    dir = reverse ? "ums0:/scratch" : "sdmc:/scratch";
    part = reverse ? "ums0:/scratch/file.bin.ucpart" : "sdmc:/scratch/file.bin.ucpart";
    dst = reverse ? "ums0:/scratch/file.bin" : "sdmc:/scratch/file.bin";
    const int foreign = c == FOREIGN_WITH_FINAL || c == FOREIGN_WITHOUT_FINAL || c == FOREIGN_AFTER_STOP;
    const size_t cutoff = reverse ? COPY_SD_READER_MIN : COPY_SD_WRITER_MIN;
#if defined(COPY_FORCE_SERIAL)
    const int eligible = 0;
#else
    const int eligible = !foreign && c != SMALL && (reverse || c != OPEN_FAIL);
#endif
    const int worker = eligible && c != START_FAIL && c != ALLOC_FAIL;
    Fake f = {.mode = c, .owner = pthread_self(), .reverse = reverse, .worker = worker,
              .size = c == SMALL ? cutoff - 1 : (c == NORMAL ? cutoff : cutoff + COPY_CHUNK + 37),
              .gated = worker && (c == NORMAL || c == STOP_DRAIN || c == IN_FAIL || (reverse && (c == OUT_FAIL || c == OUT_FAIL_STOP))),
              .have_final = c == FOREIGN_WITH_FINAL, .have_part = foreign};
    f.actual_size = c == SIZE_SHORT ? f.size - 1 : c == SIZE_LONG ? f.size + 1 : f.size;
    assert(!pthread_mutex_init(&f.lock, NULL) && !pthread_cond_init(&f.wake, NULL));
    assert((f.data = malloc(f.actual_size)));
    const FsOps fs = {.stat = stat_, .unlink = remove_, .rename = publish_, .open_read = open_, .create_excl = create_,
                      .read = read_, .write = write_, .fsync = sync_, .close = close_, .space = space_, .max_file = max_,
                      .drive_ok = path_ok, .flush = deferred_case(c) ? flush_ : path_ok,
                      .defer_sync = deferred_case(c) ? defer_ : NULL, .now_ns = now_, .ctx = &f};
    const char* inputs[] = {src};
    CopyResult r;
    char err[256];
    fprintf(stderr, "sd_writer_test: %s case %d\n", reverse ? "SD->USB" : "USB->SD", c);
    active = &f;
    int rc = (move_case(c) ? move_run : copy_run)(&fs, inputs, 1, dir, progress_, &f, NULL, NULL, &r, err, sizeof(err));
    active = NULL;
    drained(&f);
    assert(f.try_thread == (eligible && c != ALLOC_FAIL) && f.thread_started == worker);
    assert(r.overlap_files == (unsigned)(worker && !reverse) && r.sd_reader_files == (unsigned)(worker && reverse));
    if (c == ALLOC_FAIL && eligible) assert(f.alloc_chunks == 2);
    assert(f.closed[IN] == f.opened[IN] && f.closed[OUT] == f.opened[OUT] && f.closed[CHECK] == f.opened[CHECK]);
    if (foreign) {
        assert(rc == 0 && f.have_part && !f.removed && !f.opened[OUT] && !r.files);
        assert(f.have_final ? r.skip_files == 1 : r.skip_parts == 1);
        goto done;
    }
    if (f.gated) assert(f.read_entered && f.write_entered);
    if (deferred_case(c)) {
        assert(f.plan_flush == 1 && f.end_flush == 1 && !f.deferred);
        assert(f.deleted == (c == MOVE_DEFER_OK) && r.moved == (unsigned)f.deleted);
        assert(r.src_no_flush == (unsigned)(c == MOVE_DEFER_NO_SYNC));
        if (c == MOVE_DEFER_STOP || c == MOVE_DEFER_CORRUPT) {
            assert(rc == (c == MOVE_DEFER_STOP ? COPY_STOP : -EIO));
            assert(!f.have_final && f.removed == 1 && !r.verified);
        } else {
            assert(rc == (c == MOVE_DEFER_IO ? -EIO : 0));
            assert(f.have_final && !f.removed && r.verified == 1);
            for (size_t i = 0; i < f.size; ++i) assert(f.data[i] == pattern(i));
        }
        goto done;
    }
    switch (c) {
    case STOP_DRAIN: case STOP_CLOSE: case SKIP_THEN_STOP: case LATE_STOP: case LATE_SKIP_STOP:
        assert(rc == COPY_STOP && r.cancelled && !f.have_part && !f.have_final && f.removed == 1);
        if (c == STOP_DRAIN) {
            assert(f.stop_polls == (reverse ? 3 : 2) && f.release && !f.opened[CHECK] && f.out == COPY_CHUNK);
            assert(r.b_src_read == 2 * COPY_CHUNK && r.b_hash == (reverse ? COPY_CHUNK : 2 * COPY_CHUNK));
        }
        if (c == STOP_CLOSE) assert(f.stop_polls == 2 && f.release && !f.opened[CHECK] && f.syncs == 1);
        if (c == SKIP_THEN_STOP || c == LATE_SKIP_STOP) assert(f.skip_sent && !f.opened[CHECK]);
        if (c == LATE_STOP) assert(f.verified_reads && f.final_rechecked);
        if (c == LATE_SKIP_STOP) assert(f.final_rechecked && f.out == f.size);
        break;
    case OPEN_FAIL:
        assert(rc == -EACCES && !f.have_part && !f.have_final && !f.opened[OUT] && !f.removed);
        break;
    case IN_FAIL: case IN_CLOSE_FAIL: case SIZE_SHORT: case SIZE_LONG: case IN_OVERSIZE:
    case OUT_FAIL: case OUT_FAIL_STOP: case PERIODIC_FAIL: case FINAL_SYNC_FAIL: case OUT_CLOSE_FAIL: case CORRUPT:
        assert(rc == (c == OUT_FAIL || c == OUT_FAIL_STOP ? -ENOSPC : -EIO) && !f.have_part && !f.have_final && f.removed == 1);
        if (c == OUT_FAIL_STOP) assert(f.release && f.stop_polls == 2 && !r.cancelled && !f.syncs);
        assert(f.opened[CHECK] == (c == CORRUPT));
        if (c == IN_CLOSE_FAIL || c == SIZE_SHORT || c == SIZE_LONG) assert(f.syncs == 1);
        if (c == OUT_FAIL && reverse && worker) assert(r.b_src_read == 2 * COPY_CHUNK && r.b_dst_write == 0);
        if (c == SIZE_LONG && reverse && worker) assert(f.out < f.actual_size);
        break;
    case CREATE_RACE:
        assert(!f.opened[OUT] && !f.have_final && f.have_part && !f.removed);
        assert((rc == 0 && r.skip_parts == 1) || rc == -EEXIST);
        break;
    case DEST_RACE:
        assert(rc == -EEXIST && f.check == f.size && !f.have_final && !f.have_part && f.removed == 1);
        break;
    default: {
        const int skip = c == SKIP_WRITE || c == SKIP_CHECK;
        assert(rc == 0 && f.have_final && !f.have_part && !f.removed && r.bytes == f.size && r.b_dst_write == f.size);
        assert(r.verified == (unsigned)!skip && r.unverified == (unsigned)skip && f.skip_sent == skip);
        assert(r.ns_copy_wall > 0 && r.b_src_read == f.size);
        assert(f.verified_reads > 0 || c == SKIP_WRITE);
        assert(skip ? f.check < f.size : f.check == f.size && r.b_verify_read == f.size && r.ns_verify_wall > 0);
        assert(f.deleted == (c == MOVE_TRIES_SKIP));
        for (size_t i = 0; i < f.size; ++i) assert(f.data[i] == pattern(i));
    }
    }
done:
    free(f.data);
    assert(!pthread_cond_destroy(&f.wake) && !pthread_mutex_destroy(&f.lock));
}

int main(void) {
    int ran = 0;
    for (int reverse = 0; reverse <= 1; ++reverse) {
        for (enum Case c = NORMAL; c < CASE_COUNT; ++c) {
            if (!reverse && (c == STOP_CLOSE || c == OUT_FAIL_STOP || deferred_case(c))) continue;
#if defined(COPY_FORCE_SERIAL)
            if (c == START_FAIL || c == ALLOC_FAIL || c == STOP_DRAIN || c == STOP_CLOSE || c == OUT_FAIL_STOP || c == IN_FAIL) continue;
#endif
            run(c, reverse);
            ++ran;
        }
    }
    printf("sd_writer_test: PASS %d cases\n", ran);
    return 0;
}
