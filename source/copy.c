// usbcopy copy engine (see copy.h). Pure: every file system access goes through the FsOps table, and every op through
// one of the g_* gates below (reads: path_allowed; creates / writes / renames / deletes: path_writable).
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "copy.h"
#include "paths.h"
#include "sha256.h"

// Both platforms use the same bounded SD mailboxes. Plain host builds (e.g. the UI stub) stay serial.
#if !defined(COPY_FORCE_SERIAL) && (defined(__SWITCH__) || defined(USBCOPY_HOST_SD_WRITER))
#define COPY_SD_WORKER 1
#ifdef __SWITCH__
#include <switch.h>
#else
#include <pthread.h>
#include <time.h>
#endif
#endif

static void msg(char* err, size_t n, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
static void msg(char* err, size_t n, const char* fmt, ...) {
    if (!err || !n) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

static const char* estr(int rc) {
    switch (-rc) {
    case ENOENT: return "not found";
    case EEXIST: return "already exists";
    case ENOSPC: return "no space left";
    case EIO: return "I/O error (drive failed or unplugged?)";
    case ENODEV: return "device not mounted (drive gone?)";
    case EROFS: return "drive refuses writes after an earlier write error";
    case EACCES: return "access denied (read-only entry)";
    case EPERM: return "refused by usbcopy's path policy";
    case ENOTEMPTY: return "folder not empty";
    case EFBIG: return "file too large for the destination filesystem";
    case ENAMETOOLONG: return "path too long";
    case EBUSY: return "busy (open)";
    case ENOMEM: return "out of memory";
    case EINVAL: return "invalid argument";
    default: return "error";
    }
}

// ---- the gates: the only callers of the FsOps functions ----
static int g_stat(const FsOps* fs, const char* p, int* d, uint64_t* s) {
    if (!path_allowed(p)) return -EPERM;
    return fs->stat(fs->ctx, p, d, s);
}
static int g_mkdir(const FsOps* fs, const char* p) {
    if (!path_writable(p)) return -EPERM;
    return fs->mkdir(fs->ctx, p);
}
static int g_unlink(const FsOps* fs, const char* p) {
    if (!path_writable(p)) return -EPERM;
    return fs->unlink(fs->ctx, p);
}
static int g_rmdir(const FsOps* fs, const char* p) {
    if (!path_writable(p)) return -EPERM;
    return fs->rmdir(fs->ctx, p);
}
static int g_rename(const FsOps* fs, const char* a, const char* b) {
    if (!path_writable(a) || !path_writable(b) || path_root(a) != path_root(b)) return -EPERM;
    return fs->rename(fs->ctx, a, b);
}
static int g_open_read(const FsOps* fs, const char* p, void** h) {
    if (!path_allowed(p)) return -EPERM;
    return fs->open_read(fs->ctx, p, h);
}
static int g_create(const FsOps* fs, const char* p, void** h) {
    if (!path_writable(p)) return -EPERM;
    return fs->create_excl(fs->ctx, p, h);
}
static int g_opendir(const FsOps* fs, const char* p, void** d) {
    if (!path_allowed(p)) return -EPERM;
    return fs->opendir(fs->ctx, p, d);
}
static int g_resolve_twin(const FsOps* fs, const char* keep, const char* part) {
    if (!path_writable(keep) || !path_writable(part) || path_root(keep) != path_root(part)) return -EPERM;
    return fs->resolve_twin ? fs->resolve_twin(fs->ctx, keep, part) : -ENOSYS;
}
static int g_space(const FsOps* fs, const char* p, uint64_t* f, uint32_t* c) {
    if (!path_allowed(p)) return -EPERM;
    return fs->space(fs->ctx, p, f, c);
}

// ---- directory listings: read whole, closed before anything recurses (no directory stays open across a copy) ----
typedef struct {
    char** name;
    int n, cap;
} Names;

static void names_free(Names* l) {
    for (int i = 0; i < l->n; i++) free(l->name[i]);
    free(l->name);
    l->name = NULL;
    l->n = l->cap = 0;
}

static int list_dir(const FsOps* fs, const char* path, Names* out) {
    memset(out, 0, sizeof(*out));
    void* d = NULL;
    int rc = g_opendir(fs, path, &d);
    if (rc) return rc;
    char name[NAME_LIMIT + 2];
    while ((rc = fs->readdir(fs->ctx, d, name, sizeof(name))) == 0) {
        if (out->n >= 65536) {
            rc = -E2BIG;
            break;
        }
        if (out->n == out->cap) {
            const int cap = out->cap ? out->cap * 2 : 64;
            char** p = realloc(out->name, (size_t)cap * sizeof(char*));
            if (!p) {
                rc = -ENOMEM;
                break;
            }
            out->name = p, out->cap = cap;
        }
        if (!(out->name[out->n] = strdup(name))) {
            rc = -ENOMEM;
            break;
        }
        out->n++;
    }
    fs->closedir(fs->ctx, d);
    if (rc < 0) {
        names_free(out);
        return rc;
    }
    return 0;
}

static uint64_t round_up(uint64_t v, uint32_t a) { return a ? (v + a - 1) / a * a : v; }

uint32_t copy_alloc_unit(int root, uint64_t unit) {
    if (root == ROOT_SD) return 0x20000u;
    return unit && unit <= 0x2000000u ? (uint32_t)unit : 0x8000u;
}

// Stage names this process still owns from a successful exclusive create. Forget names on successful cleanup or
// publication. Uncertain leftovers can be reused in this session; their names are not proof of identity if another
// process changes them.
static char** g_parts;
static int g_nparts, g_cparts;

static void parts_add(const char* p) {
    if (g_nparts == g_cparts) {
        const int c = g_cparts ? g_cparts * 2 : 64;
        char** n = realloc(g_parts, (size_t)c * sizeof(char*));
        if (!n) return;
        g_parts = n, g_cparts = c;
    }
    if ((g_parts[g_nparts] = strdup(p))) g_nparts++;
}

static int parts_known(const char* p) {
    for (int i = 0; i < g_nparts; i++)
        if (!strcmp(g_parts[i], p)) return 1;
    return 0;
}

static void parts_forget(const char* p) {
    for (int i = 0; i < g_nparts;) {
        if (strcmp(g_parts[i], p)) { ++i; continue; }
        free(g_parts[i]);
        g_parts[i] = g_parts[--g_nparts];
    }
}

void copy_forget_parts(void) {
    for (int i = 0; i < g_nparts; i++) free(g_parts[i]);
    free(g_parts);
    g_parts = NULL;
    g_nparts = g_cparts = 0;
}

static int is_part_name(const char* p) {
    const size_t n = strlen(p), k = sizeof(COPY_PART_SUFFIX) - 1;
    return n > k && !strcmp(p + n - k, COPY_PART_SUFFIX);
}

// 1 when p and its twin ("<name>" <-> "<name>.ucpart") both exist and share their data (same first cluster); the two
// names go to keep / part.
static int twin_shares(const FsOps* fs, const char* p, char* keep, char* part, size_t n) {
    if (!fs->same_data || !path_allowed(p)) return 0;
    const size_t len = strlen(p), k = sizeof(COPY_PART_SUFFIX) - 1;
    if (is_part_name(p)) snprintf(keep, n, "%.*s", (int)(len - k), p), snprintf(part, n, "%s", p);
    else if ((size_t)snprintf(part, n, "%s%s", p, COPY_PART_SUFFIX) >= n) return 0;
    else snprintf(keep, n, "%s", p);
    return path_allowed(keep) && path_allowed(part) && fs->same_data(fs->ctx, keep, part) == 1;
}

// ---- plan ----
typedef struct {
    const FsOps* fs;
    CopyPlan* plan;
    uint64_t max_file;
    char* err;
    size_t errsz;
} PlanCtx;

static int plan_entry(PlanCtx* c, const char* src, const char* dst, int depth) {
    int is_dir = 0, d_is_dir = 0;
    uint64_t size = 0, d_size = 0;
    int rc = g_stat(c->fs, src, &is_dir, &size);
    if (rc) return msg(c->err, c->errsz, "cannot read %s: %s", src, estr(rc)), rc;
    if (!is_dir && is_part_name(src)) return 0;    // a partial file of an interrupted copy: never copied
    const char* base = path_base(dst);
    if (!name_ok(base)) return msg(c->err, c->errsz, "name not valid on FAT/exFAT: %s", src), -EINVAL;
    if (strlen(dst) + sizeof(COPY_PART_SUFFIX) > PATH_LIMIT || strlen(base) + sizeof(COPY_PART_SUFFIX) - 1 > NAME_LIMIT)
        return msg(c->err, c->errsz, "path or name too long at the destination: %s", dst), -ENAMETOOLONG;
    if (!path_writable(dst)) return msg(c->err, c->errsz, "destination is protected: %s", dst), -EPERM;
    const int drc = g_stat(c->fs, dst, &d_is_dir, &d_size);
    if (drc && drc != -ENOENT) return msg(c->err, c->errsz, "cannot check %s: %s", dst, estr(drc)), drc;
    if (drc == 0 && d_is_dir != is_dir)
        return msg(c->err, c->errsz, "%s exists at the destination as a %s", dst, d_is_dir ? "folder" : "file"), -EEXIST;
    if (!is_dir) {
        if (drc == 0) {
            c->plan->skip_files++;
            return 0;
        }
        if (size > c->max_file)
            return msg(c->err, c->errsz, "%s is too large for the destination (FAT: 4 GiB - 1 per file)", src), -EFBIG;
        c->plan->files++;
        c->plan->bytes += size;
        c->plan->need_bytes += round_up(size, c->plan->dst_cluster);
        return 0;
    }
    if (depth >= COPY_MAX_DEPTH) return msg(c->err, c->errsz, "folders nested too deep: %s", src), -ENAMETOOLONG;
    if (drc != 0) {
        c->plan->dirs++;
        c->plan->need_bytes += c->plan->dst_cluster;
    }
    Names l;
    rc = list_dir(c->fs, src, &l);
    if (rc) return msg(c->err, c->errsz, "cannot list %s: %s", src, estr(rc)), rc;
    for (int i = 0; i < l.n && rc == 0; i++) {
        char s2[PATH_LIMIT], d2[PATH_LIMIT];
        if (path_join(s2, sizeof(s2), src, l.name[i]) || path_join(d2, sizeof(d2), dst, l.name[i])) {
            msg(c->err, c->errsz, "path too long or name not usable: %s/%s", src, l.name[i]);
            rc = -ENAMETOOLONG;
            break;
        }
        rc = plan_entry(c, s2, d2, depth + 1);
    }
    names_free(&l);
    return rc;
}

static int check_sources(const FsOps* fs, const char* const* srcs, int nsrc, const char* dst_dir, char* err, size_t errsz) {
    if (nsrc < 1 || nsrc > COPY_MAX_SOURCES) return msg(err, errsz, "nothing selected"), -EINVAL;
    if (!path_allowed(dst_dir)) return msg(err, errsz, "destination not allowed: %s", dst_dir), -EPERM;
    if (!path_is_root(dst_dir) && !path_writable(dst_dir)) return msg(err, errsz, "destination is protected: %s", dst_dir), -EPERM;
    int is_dir = 0;
    uint64_t sz = 0;
    int rc = g_stat(fs, dst_dir, &is_dir, &sz);
    if (rc || !is_dir) return msg(err, errsz, "destination folder not usable: %s", dst_dir), rc ? rc : -ENOTDIR;
    for (int i = 0; i < nsrc; i++) {
        char parent[PATH_LIMIT];
        if (!path_allowed(srcs[i]) || path_is_root(srcs[i])) return msg(err, errsz, "source not allowed: %s", srcs[i]), -EPERM;
        if (path_parent(parent, sizeof(parent), srcs[i]) || !strcmp(parent, dst_dir))
            return msg(err, errsz, "source and destination are the same folder"), -EINVAL;
        if (path_within(srcs[i], dst_dir)) return msg(err, errsz, "cannot copy a folder into itself"), -EINVAL;
    }
    return 0;
}

int copy_plan(const FsOps* fs, const char* const* srcs, int nsrc, const char* dst_dir, CopyPlan* plan, char* err,
              size_t errsz) {
    memset(plan, 0, sizeof(*plan));
    if (err && errsz) err[0] = 0;
    int rc = check_sources(fs, srcs, nsrc, dst_dir, err, errsz);
    if (rc) return rc;
    rc = g_space(fs, dst_dir, &plan->free_bytes, &plan->dst_cluster);
    if (rc) return msg(err, errsz, "cannot read the free space of %s: %s", dst_dir, estr(rc)), rc;
    PlanCtx c = {.fs = fs, .plan = plan, .max_file = fs->max_file(fs->ctx, dst_dir), .err = err, .errsz = errsz};
    for (int i = 0; i < nsrc; i++) {
        char dst[PATH_LIMIT];
        if (path_join(dst, sizeof(dst), dst_dir, path_base(srcs[i])))
            return msg(err, errsz, "destination path too long for %s", srcs[i]), -ENAMETOOLONG;
        if ((rc = plan_entry(&c, srcs[i], dst, 0))) return rc;
    }
    // margin: 1 MiB + 1/64 for directory growth and FAT / bitmap rounding
    const uint64_t need = plan->need_bytes + (1u << 20) + plan->need_bytes / 64;
    if (need > plan->free_bytes)
        return msg(err, errsz, "not enough free space: needs %.1f MiB, %.1f MiB free", need / 1048576.0,
                   plan->free_bytes / 1048576.0), -ENOSPC;
    return 0;
}

// ---- run ----
typedef struct {
    const FsOps* fs;
    int move;                        // 1: delete each source file after its verified rename (move_run)
    int deferred;                    // 4.2.0: the destination flushes per folder / job (defer_sync), not per file
    const char* dst_root;            // the job's destination folder (what the folder flushes flush)
    char** pend;                     // move + deferred: verified sources waiting for their folder's flush
    int npend, cpend;
    CopyProgressFn progress;
    void* pctx;
    CopyLogFn log;
    void* lctx;
    CopyResult* res;
    CopyProgress pr;
    uint8_t* buf;
    char* err;
    size_t errsz;
} RunCtx;

static uint64_t fs_now(const FsOps* fs) { return fs->now_ns ? fs->now_ns(fs->ctx) : 0; }
static uint64_t now_(const RunCtx* r) { return fs_now(r->fs); }
// add the time since *t to *acc and restart *t
static void lap(const RunCtx* r, uint64_t* t, uint64_t* acc) {
    const uint64_t n = now_(r);
    *acc += n - *t;
    *t = n;
}

static void logf_(RunCtx* r, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void logf_(RunCtx* r, const char* fmt, ...) {
    if (!r->log) return;
    char line[PATH_LIMIT * 2 + 128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    r->log(r->lctx, line);
}

static int write_all(const FsOps* fs, void* h, const uint8_t* p, size_t n) {
    while (n) {
        const long long w = fs->write(fs->ctx, h, p, n);
        if (w < 0) return (int)w;
        if (w == 0) return -ENOSPC;
        if ((uint64_t)w > n) return -EIO;
        p += w, n -= (size_t)w;
    }
    return 0;
}

typedef struct {
    size_t bytes;
    uint64_t ns_write, ns_sync;
    int write_rc, sync_rc;
} Chunk;

static Chunk write_chunk(const FsOps* fs, void* h, const uint8_t* p, size_t n, uint64_t* since_sync) {
    Chunk c = {0};
    const uint64_t t = fs_now(fs);
    c.write_rc = write_all(fs, h, p, n);
    const uint64_t written = fs_now(fs);
    c.ns_write = written - t;
    if (c.write_rc) return c;
    c.bytes = n;
    *since_sync += n;
    if (*since_sync >= COPY_SYNC_EVERY) {
        *since_sync = 0;
        c.sync_rc = fs->fsync(fs->ctx, h);
        c.ns_sync = fs_now(fs) - written;
    }
    return c;
}

static int close_stage(const FsOps* fs, void* out, int sync, uint64_t* ns_commit) {
    const uint64_t t = fs_now(fs);
    const int frc = sync ? fs->fsync(fs->ctx, out) : 0;
    const int crc = fs->close(fs->ctx, out);
    *ns_commit += fs_now(fs) - t;
    return frc ? frc : crc;
}

static void copy_poll(RunCtx* r, uint64_t start, int* cancelled) {
    r->pr.copy_ns = r->res->ns_copy_wall + now_(r) - start;
    if (*cancelled || !r->progress) return;
    const int action = r->progress(r->pctx, &r->pr);
    if (action == COPY_SKIP_CHECK && r->pr.skip_allowed && !r->move) r->pr.skip_pending = 1;
    else if (action) *cancelled = 1;
}

static int record_chunk(RunCtx* r, const Chunk* c, const char* part) {
    r->res->ns_dst_write += c->ns_write;
    r->res->ns_commit += c->ns_sync;
    r->res->b_dst_write += c->bytes;
    r->pr.copy_bytes = r->res->b_dst_write;
    r->pr.file_done += c->bytes;
    r->pr.done_bytes += c->bytes;
    if (c->write_rc) return msg(r->err, r->errsz, "write error in %s: %s", part, estr(c->write_rc)), c->write_rc;
    if (c->sync_rc) return msg(r->err, r->errsz, "flush error in %s: %s", part, estr(c->sync_rc)), c->sync_rc;
    return 0;
}

#ifdef COPY_SD_WORKER
// One SD handle and one mailbox per file. While busy, only the worker may touch the submitted buffer.
#define WORKER_POLL_NS 25000000L

typedef struct {
#ifdef __SWITCH__
    Thread thread;
    Mutex lock;
    CondVar event;
#else
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t event;
#endif
    int busy, finish;
} SdWorker;

#ifdef __SWITCH__
typedef void (*SdWorkerFn)(void*);
#else
typedef void* (*SdWorkerFn)(void*);
#endif

#ifdef __SWITCH__
static void worker_lock(SdWorker* w) { mutexLock(&w->lock); }
static void worker_unlock(SdWorker* w) { mutexUnlock(&w->lock); }
static void worker_wake(SdWorker* w) { condvarWakeOne(&w->event); }
static void worker_wait_event(SdWorker* w) { condvarWait(&w->event, &w->lock); }
static void worker_wait_tick(SdWorker* w) { (void)condvarWaitTimeout(&w->event, &w->lock, WORKER_POLL_NS); }
#else
static void worker_lock(SdWorker* w) { if (pthread_mutex_lock(&w->lock)) abort(); }
static void worker_unlock(SdWorker* w) { if (pthread_mutex_unlock(&w->lock)) abort(); }
static void worker_wake(SdWorker* w) { if (pthread_cond_signal(&w->event)) abort(); }
static void worker_wait_event(SdWorker* w) { if (pthread_cond_wait(&w->event, &w->lock)) abort(); }
static void worker_wait_tick(SdWorker* w) {
    struct timespec until;
    if (clock_gettime(CLOCK_MONOTONIC, &until)) abort();
    until.tv_nsec += WORKER_POLL_NS;
    if (until.tv_nsec >= 1000000000L) { until.tv_nsec -= 1000000000L; until.tv_sec++; }
    const int rc = pthread_cond_timedwait(&w->event, &w->lock, &until);
    if (rc && rc != ETIMEDOUT) abort();
}
#endif

// False means no worker ran and no I/O was attempted: serial fallback is safe.
static int worker_start(SdWorker* w, SdWorkerFn fn, void* arg) {
    w->busy = 1;
#ifdef __SWITCH__
    mutexInit(&w->lock);
    condvarInit(&w->event);
    if (R_FAILED(threadCreate(&w->thread, fn, arg, NULL, 0x8000, 0x2c, -2))) return 0;
    if (R_SUCCEEDED(threadStart(&w->thread))) return 1;
    if (R_FAILED(threadClose(&w->thread))) abort();
#else
    if (pthread_mutex_init(&w->lock, NULL)) return 0;
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr)) goto destroy_lock;
    int rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!rc) rc = pthread_cond_init(&w->event, &attr);
    pthread_condattr_destroy(&attr);
    if (rc) goto destroy_lock;
    if (!pthread_create(&w->thread, NULL, fn, arg)) return 1;
    pthread_cond_destroy(&w->event);
 destroy_lock:
    pthread_mutex_destroy(&w->lock);
#endif
    return 0;
}

static void worker_wait(SdWorker* w, RunCtx* r, uint64_t start, int* cancelled) {
    worker_lock(w);
    while (w->busy) {
        worker_wait_tick(w);
        worker_unlock(w);
        copy_poll(r, start, cancelled);
        worker_lock(w);
    }
    worker_unlock(w);
}

// Call only after reaping any outstanding command. Keep polling during SD close, even though
// neither an in-flight read nor close can be interrupted here.
static void worker_finish(SdWorker* w, RunCtx* r, uint64_t start, int* cancelled) {
    worker_lock(w);
    w->finish = 1;
    w->busy = 1;
    worker_wake(w);
    worker_unlock(w);
    worker_wait(w, r, start, cancelled);
    // These waits must not be bypassed even on Stop, a source failure, or a destination failure.
#ifdef __SWITCH__
    if (R_FAILED(threadWaitForExit(&w->thread)) || R_FAILED(threadClose(&w->thread))) abort();
#else
    if (pthread_join(w->thread, NULL)) abort();
    pthread_cond_destroy(&w->event);
    pthread_mutex_destroy(&w->lock);
#endif
    copy_poll(r, start, cancelled);    // also catch Stop if the final close beat the first timed wait
}

typedef struct {
    SdWorker io;
    const FsOps* fs;
    const char* part;
    int sync;
    const uint8_t* data;
    size_t size;
    Chunk chunk;
    int open_rc, close_rc;
    uint64_t close_ns;
} SdWriter;

#ifdef __SWITCH__
static void writer_main(void* arg) {
#else
static void* writer_main(void* arg) {
#endif
    SdWriter* w = arg;
    void* out = NULL;
    uint64_t since_sync = 0;
    const int open_rc = g_create(w->fs, w->part, &out);
    worker_lock(&w->io);
    w->open_rc = open_rc;
    w->io.busy = 0;
    worker_wake(&w->io);
    for (;;) {
        while (!w->io.busy) worker_wait_event(&w->io);
        if (w->io.finish) break;
        const uint8_t* data = w->data;
        const size_t size = w->size;
        worker_unlock(&w->io);
        const Chunk c = write_chunk(w->fs, out, data, size, &since_sync);
        worker_lock(&w->io);
        w->chunk = c;
        w->io.busy = 0;
        worker_wake(&w->io);
    }
    const int sync = w->sync;
    worker_unlock(&w->io);
    if (!open_rc) w->close_rc = close_stage(w->fs, out, sync, &w->close_ns);
    worker_lock(&w->io);
    w->io.busy = 0;
    worker_wake(&w->io);
    worker_unlock(&w->io);
#ifndef __SWITCH__
    return NULL;
#endif
}

static int writer_start(SdWriter* w, const FsOps* fs, const char* part) {
    w->fs = fs;
    w->part = part;
    return worker_start(&w->io, writer_main, w);
}

static void writer_wait(SdWriter* w, RunCtx* r, uint64_t start, int* cancelled) {
    worker_wait(&w->io, r, start, cancelled);
}

static void writer_submit(SdWriter* w, const uint8_t* data, size_t size) {
    worker_lock(&w->io);
    w->data = data;
    w->size = size;
    w->io.busy = 1;
    worker_wake(&w->io);
    worker_unlock(&w->io);
}

static void writer_finish(SdWriter* w, RunCtx* r, uint64_t start, int sync, int* cancelled) {
    w->sync = sync; // worker observes this only after the finish command
    worker_finish(&w->io, r, start, cancelled);
}

// The opposite direction owns only SD input. No USB op, hash or UI call runs here.
typedef struct {
    SdWorker io;
    const FsOps* fs;
    const char* src;
    uint8_t* data;
    long long n;
    int open_rc, close_rc;
    uint64_t read_ns, close_ns;
} SdReader;

#ifdef __SWITCH__
static void reader_main(void* arg) {
#else
static void* reader_main(void* arg) {
#endif
    SdReader* a = arg;
    SdWorker* w = &a->io;
    void* in = NULL;
    const int open_rc = g_open_read(a->fs, a->src, &in);
    worker_lock(w);
    a->open_rc = open_rc;
    w->busy = 0;
    worker_wake(w);
    for (;;) {
        while (!w->busy) worker_wait_event(w);
        if (w->finish) break;
        uint8_t* data = a->data;
        worker_unlock(w);
        const uint64_t t = fs_now(a->fs);
        a->n = a->fs->read(a->fs->ctx, in, data, COPY_CHUNK);
        a->read_ns = fs_now(a->fs) - t;
        worker_lock(w);
        w->busy = 0;
        worker_wake(w);
    }
    worker_unlock(w);
    if (!open_rc) {
        const uint64_t t = fs_now(a->fs);
        a->close_rc = a->fs->close(a->fs->ctx, in);
        a->close_ns = fs_now(a->fs) - t;
    }
    worker_lock(w);
    w->busy = 0;
    worker_wake(w);
    worker_unlock(w);
#ifndef __SWITCH__
    return NULL;
#endif
}

static void reader_submit(SdReader* a, uint8_t* data) {
    worker_lock(&a->io);
    a->data = data;
    a->io.busy = 1;
    worker_wake(&a->io);
    worker_unlock(&a->io);
}

static long long reader_reap(SdReader* a, RunCtx* r, uint64_t start, int* cancelled) {
    worker_wait(&a->io, r, start, cancelled);
    r->res->ns_src_read += a->read_ns;
    if (a->n > 0 && a->n <= COPY_CHUNK) r->res->b_src_read += (uint64_t)a->n;
    return a->n;
}
#endif

// sha256 (hex) and size of a file read back from the device.
static int hash_file(RunCtx* r, const char* path, char hex[65], uint64_t* size) {
    const uint64_t start = now_(r);
    void* h = NULL;
    int rc = g_open_read(r->fs, path, &h);
    if (rc) {
        r->res->ns_verify_wall += now_(r) - start;
        return rc;
    }
    Sha256 s;
    sha256_init(&s);
    *size = 0;
    for (;;) {
        uint64_t t = now_(r);
        const long long n = r->fs->read(r->fs->ctx, h, r->buf, COPY_CHUNK);
        lap(r, &t, &r->res->ns_verify_read);
        if (n < 0 || n > COPY_CHUNK) {
            rc = n < 0 ? (int)n : -EIO;
            break;
        }
        if (n == 0) break;
        r->res->b_verify_read += (uint64_t)n;
        r->pr.verify_bytes = r->res->b_verify_read;
        t = now_(r);
        sha256_update(&s, r->buf, (size_t)n);
        r->res->b_hash += (uint64_t)n;
        lap(r, &t, &r->res->ns_hash);
        *size += (uint64_t)n;
        r->pr.file_done = *size;
        r->pr.verify_ns = r->res->ns_verify_wall + now_(r) - start;
        const int action = r->progress ? r->progress(r->pctx, &r->pr) : 0;
        if (action == COPY_SKIP_CHECK && r->pr.skip_allowed && !r->move) {
            // When all bytes were already read, finish the comparison normally.
            if (*size >= r->pr.file_size) continue;
            rc = COPY_SKIP_CHECK;
            break;
        }
        if (action) {
            rc = COPY_STOP;
            break;
        }
    }
    const int crc = r->fs->close(r->fs->ctx, h);
    if (crc && (!rc || rc == COPY_SKIP_CHECK)) rc = crc;
    sha256_hex(&s, hex);
    r->res->ns_verify_wall += now_(r) - start;
    r->pr.verify_ns = r->res->ns_verify_wall;
    return rc;
}

// Move: does the existing destination file hold the source's bytes? Both read back (the USB cache dropped first) and
// compared by size + sha256. 0 (*same set), 1 when cancelled, -errno.
static int same_content(RunCtx* r, const char* src, const char* dst, uint64_t size, int* same) {
    char a[65], b[65];
    uint64_t na = 0, nb = 0;
    *same = 0;
    r->pr.src = src;
    r->pr.file_size = size;
    r->pr.verifying = 1;
    r->pr.file_done = 0;
    int rc = hash_file(r, src, a, &na);
    if (!rc) {
        if (r->fs->drop_cache) r->fs->drop_cache(r->fs->ctx, dst);
        r->pr.file_done = 0;
        rc = hash_file(r, dst, b, &nb);
    }
    r->pr.verifying = 0;
    if (rc == 1) {
        r->res->cancelled = 1;
        return 1;
    }
    if (rc) return msg(r->err, r->errsz, "cannot compare %s with %s: %s", src, dst, estr(rc)), rc;
    *same = na == size && nb == size && !strcmp(a, b);
    return 0;
}

// A partial / unverified .ucpart is removed, unless its device is gone or refuses writes: then nothing more is sent.
static void drop_part(RunCtx* r, const char* part) {
    if (r->fs->drive_ok(r->fs->ctx, part) != 0) {
        logf_(r, "partial file left (its drive failed; nothing more is sent to it): %s", part);
        return;
    }
    const int rc = g_unlink(r->fs, part);
    if (!rc || rc == -ENOENT) parts_forget(part);
    logf_(r, "removed partial file %s (%s)", part, rc ? estr(rc) : "ok");
}

#ifdef COPY_SD_WORKER
// Reader is already started. Keep the USB stage and all job/UI state exclusively on the caller.
static int copy_stage_sd_reader(RunCtx* r, SdReader* a, const char* part, uint64_t size, Sha256* hash,
                                uint8_t* spare, int* created, uint64_t start) {
    const char* src = a->src;
    void* out = NULL;
    int cancelled = 0, pending = 0;
    uint8_t* data = r->buf;
    uint64_t since_sync = 0;
    r->res->sd_reader_files++;
    worker_wait(&a->io, r, start, &cancelled);
    int rc = a->open_rc;
    if (rc) msg(r->err, r->errsz, "cannot open %s: %s", src, estr(rc));
    if (!rc && !cancelled) {
        copy_poll(r, start, &cancelled);
        if (!cancelled) {
            rc = g_create(r->fs, part, &out);
            if (rc) msg(r->err, r->errsz, "cannot create %s: %s", part, estr(rc));
            else {
                *created = 1;
                parts_add(part);
                r->pr.file_epoch++;
                r->pr.skip_allowed = !r->move;
                r->pr.skip_pending = 0;
            }
        }
    }
    while (!rc && !cancelled) {
        if (!pending) reader_submit(a, data);
        const long long n = reader_reap(a, r, start, &cancelled);
        pending = 0;
        if (cancelled) break;
        if (n < 0 || n > COPY_CHUNK) {
            rc = n < 0 ? (int)n : -EIO;
            msg(r->err, r->errsz, "read error in %s: %s", src, estr(rc));
            break;
        }
        const uint64_t remaining = size - r->pr.file_done;
        if ((uint64_t)n > remaining || (!n && remaining)) {
            rc = -EIO;
            msg(r->err, r->errsz, "%s changed size while copying (%llu of %llu bytes)", src,
                (unsigned long long)(r->pr.file_done + (uint64_t)n), (unsigned long long)size);
            break;
        }
        if (!n) break; // require EOF, including after the last planned byte
        uint8_t* next = data == r->buf ? spare : r->buf;
        // At most one extra read can be outstanding on Stop or USB failure. Avoid even that at a
        // periodic sync boundary and after the last expected bytes; read again after the write instead.
        if ((uint64_t)n < remaining && since_sync + (uint64_t)n < COPY_SYNC_EVERY) {
            reader_submit(a, next);
            pending = 1;
        }
        uint64_t t = now_(r);
        sha256_update(hash, data, (size_t)n);
        lap(r, &t, &r->res->ns_hash);
        r->res->b_hash += (uint64_t)n;
        const Chunk c = write_chunk(r->fs, out, data, (size_t)n, &since_sync);
        rc = record_chunk(r, &c, part);
        data = next;
        if (!rc) copy_poll(r, start, &cancelled);
    }
    if (pending) (void)reader_reap(a, r, start, &cancelled);
    worker_finish(&a->io, r, start, &cancelled);
    r->res->ns_commit += a->close_ns;
    if (!rc && !cancelled && a->close_rc) {
        rc = a->close_rc;
        msg(r->err, r->errsz, "read error in %s: %s", src, estr(rc));
    }
    if (*created) {
        const int crc_out = close_stage(r->fs, out, !rc && !cancelled, &r->res->ns_commit);
        if (!rc && !cancelled && crc_out) {
            rc = crc_out;
            msg(r->err, r->errsz, "cannot flush %s: %s", part, estr(rc));
        }
        if (!rc) copy_poll(r, start, &cancelled);
    }
    r->res->ns_copy_wall += now_(r) - start;
    r->pr.copy_ns = r->res->ns_copy_wall;
    // A Stop arriving during drain must not hide a preceding USB write error.
    return rc ? rc : (cancelled ? COPY_STOP : 0);
}
#endif

// Transfer only. On return no worker or stage handle is live, even on failure. `created` tells the caller
// whether it owns the stage name (a failed O_EXCL must never cause another owner's file to be removed).
static int copy_stage(RunCtx* r, const char* src, const char* part, uint64_t size, Sha256* hash, int* created) {
    const uint64_t start = now_(r);
    void *in = NULL, *out = NULL;
    int cancelled = 0;
    *created = 0;
#ifdef COPY_SD_WORKER
    const int dst_root = path_root(part);
    if (size >= COPY_SD_READER_MIN && path_root(src) == ROOT_SD && dst_root >= 0 && dst_root <= 7) {
        uint8_t* extra = malloc(COPY_CHUNK);
        SdReader a = {.fs = r->fs, .src = src};
        if (extra && worker_start(&a.io, reader_main, &a)) {
            const int rc = copy_stage_sd_reader(r, &a, part, size, hash, extra, created, start);
            free(extra);
            return rc;
        }
        free(extra); // before source open or the exclusive stage create; only startup falls back
    }
#endif
    int rc = g_open_read(r->fs, src, &in);
    if (rc) return msg(r->err, r->errsz, "cannot open %s: %s", src, estr(rc)), rc;

    uint8_t* data = r->buf;
    uint64_t since_sync = 0;
#ifdef COPY_SD_WORKER
    uint8_t* spare = NULL;
    const int root = path_root(src);
    if (size >= COPY_SD_WRITER_MIN && root >= 0 && root <= 7 && path_root(part) == ROOT_SD) spare = malloc(COPY_CHUNK);
    SdWriter w = {0};
    const int threaded = spare && writer_start(&w, r->fs, part);
    int pending = 0;
    if (threaded) {
        r->res->overlap_files++;
        writer_wait(&w, r, start, &cancelled);
        rc = w.open_rc;
    } else
#endif
    {
        rc = g_create(r->fs, part, &out);
    }
    if (rc) {
        msg(r->err, r->errsz, "cannot create %s: %s", part, estr(rc));
    } else {
        *created = 1;
        parts_add(part);
        r->pr.file_epoch++;
        r->pr.skip_allowed = !r->move;
        r->pr.skip_pending = 0;
    }

    while (!rc && !cancelled) {
        uint64_t t = now_(r);
        const long long n = r->fs->read(r->fs->ctx, in, data, COPY_CHUNK);
        lap(r, &t, &r->res->ns_src_read);
        if (n > 0 && n <= COPY_CHUNK) {
            r->res->b_src_read += (uint64_t)n;
            t = now_(r);
            sha256_update(hash, data, (size_t)n);
            lap(r, &t, &r->res->ns_hash);
            r->res->b_hash += (uint64_t)n;
        }
#ifdef COPY_SD_WORKER
        if (pending) {
            writer_wait(&w, r, start, &cancelled);
            rc = record_chunk(r, &w.chunk, part);
            pending = 0;
            copy_poll(r, start, &cancelled);
            if (rc || cancelled) break;
        }
#endif
        if (n < 0 || n > COPY_CHUNK) {
            rc = n < 0 ? (int)n : -EIO;
            msg(r->err, r->errsz, "read error in %s: %s", src, estr(rc));
            break;
        }
        if (!n) break;
#ifdef COPY_SD_WORKER
        if (threaded) {
            writer_submit(&w, data, (size_t)n);
            pending = 1;
            data = data == r->buf ? spare : r->buf;
            continue;
        }
#endif
        const Chunk c = write_chunk(r->fs, out, data, (size_t)n, &since_sync);
        rc = record_chunk(r, &c, part);
        if (!rc) copy_poll(r, start, &cancelled);
    }

    // The pending slot is reaped at EOF or any source failure before the loop can exit. The source handle
    // closes before final sync, so a source close failure cannot take the success path.
    uint64_t t = now_(r);
    const int crc_in = r->fs->close(r->fs->ctx, in);
    lap(r, &t, &r->res->ns_commit);
    if (!rc && !cancelled && r->pr.file_done != size) {
        rc = -EIO;
        msg(r->err, r->errsz, "%s changed size while copying (%llu of %llu bytes)", src,
            (unsigned long long)r->pr.file_done, (unsigned long long)size);
    }
    if (!rc && !cancelled && crc_in) {
        rc = crc_in;
        msg(r->err, r->errsz, "read error in %s: %s", src, estr(rc));
    }
    int crc_out = 0;
#ifdef COPY_SD_WORKER
    if (threaded) {
        if (*created && !rc) copy_poll(r, start, &cancelled);
        writer_finish(&w, r, start, !rc && !cancelled, &cancelled);
        crc_out = w.close_rc;
        r->res->ns_commit += w.close_ns;
    } else
#endif
    if (*created) crc_out = close_stage(r->fs, out, !rc && !cancelled, &r->res->ns_commit);
#ifdef COPY_SD_WORKER
    free(spare);
#endif
    if (!rc && !cancelled && crc_out) {
        rc = crc_out;
        msg(r->err, r->errsz, "cannot flush %s: %s", part, estr(rc));
    }
    r->res->ns_copy_wall += now_(r) - start;
    r->pr.copy_ns = r->res->ns_copy_wall;
    return cancelled ? COPY_STOP : rc;
}

// *made = 1 only when this call wrote the file, verified it and gave it its final name (a move may then delete src).
static int copy_file(RunCtx* r, const char* src, const char* dst, uint64_t size, int* made) {
    *made = 0;
    int d_is_dir = 0;
    uint64_t d_size = 0;
    int rc = g_stat(r->fs, dst, &d_is_dir, &d_size);
    if (rc == 0) {
        r->res->skip_files++;
        if (d_is_dir || d_size != size) r->res->skip_differs++;
        logf_(r, "skip (exists at the destination%s): %s", d_is_dir || d_size != size ? ", DIFFERENT SIZE" : "", dst);
        char keep[PATH_LIMIT], tw[PATH_LIMIT];
        if (twin_shares(r->fs, dst, keep, tw, sizeof(keep))) {
            // the earlier copy was verified, then cut inside its rename: both names on the verified clusters
            if ((rc = g_resolve_twin(r->fs, keep, tw)))
                return msg(r->err, r->errsz, "%s shares its data with %s and could not be repaired (%s)", tw, keep,
                           estr(rc)), rc;
            parts_forget(tw);
            r->res->shared_twins++;
            logf_(r, "repaired: %s shared its clusters with %s (an earlier copy was cut inside its final rename); the "
                  "duplicate entry was detached and removed", tw, keep);
        } else if (!d_is_dir) {
            // "<name>.ucpart" made by THIS session next to "<name>", sharing no clusters (e.g. an empty file cut inside
            // its rename): a stale leftover of ours; removing it frees only its own clusters
            char part[PATH_LIMIT];
            int p_dir = 0;
            uint64_t p_size = 0;
            if ((size_t)snprintf(part, sizeof(part), "%s%s", dst, COPY_PART_SUFFIX) < sizeof(part) && parts_known(part) &&
                g_stat(r->fs, part, &p_dir, &p_size) == 0 && !p_dir && !(r->fs->same_data && r->fs->same_data(r->fs->ctx, dst, part) == 1)) {
                rc = g_unlink(r->fs, part);
                if (!rc || rc == -ENOENT) parts_forget(part);
                logf_(r, "removed a stale partial file of this session next to its final name: %s (%s)", part, rc ? estr(rc) : "ok");
                if (rc) return msg(r->err, r->errsz, "cannot remove stale %s: %s", part, estr(rc)), rc;
            }
        }
        if (r->move && !d_is_dir && d_size == size) {    // a move: delete the source only if both hold the same bytes
            int same = 0;
            if ((rc = same_content(r, src, dst, size, &same))) return rc;
            if (same) {
                *made = 1;
                r->res->same_existing++;
                logf_(r, "already at the destination with the same size and sha256: %s", dst);
            }
        }
        return 0;
    }
    if (rc != -ENOENT) return msg(r->err, r->errsz, "cannot check %s: %s", dst, estr(rc)), rc;
    char part[PATH_LIMIT];
    if ((size_t)snprintf(part, sizeof(part), "%s%s", dst, COPY_PART_SUFFIX) >= sizeof(part) || !path_writable(part))
        return msg(r->err, r->errsz, "destination path too long: %s", dst), -ENAMETOOLONG;
    if (g_stat(r->fs, part, &d_is_dir, &d_size) == 0) {
        if (d_is_dir) return msg(r->err, r->errsz, "a folder is in the way: %s", part), -EEXIST;
        if (!parts_known(part)) {    // not ours (or from an earlier session): never deleted, the file is skipped
            r->res->skip_parts++;
            logf_(r, "WARNING: %s exists and was not made by this USB Copy session; %s NOT copied (delete or rename "
                  "that file to copy it)", part, src);
            return 0;
        }
        rc = g_unlink(r->fs, part);
        if (!rc || rc == -ENOENT) parts_forget(part);
        logf_(r, "removed a stale partial file from an earlier run: %s (%s)", part, rc ? estr(rc) : "ok");
        if (rc) return msg(r->err, r->errsz, "cannot remove stale %s: %s", part, estr(rc)), rc;
    }
    r->pr.src = src;
    r->pr.file_done = 0;
    r->pr.file_size = size;
    r->pr.verifying = 0;
    Sha256 hs;
    sha256_init(&hs);
    int created = 0;
    rc = copy_stage(r, src, part, size, &hs, &created);
    if (rc) {
        if (created) drop_part(r, part);
        if (rc == COPY_STOP) r->res->cancelled = 1;
        return rc;
    }
    char want[65], got[65] = {0};
    sha256_hex(&hs, want);
    if (r->fs->drop_cache) r->fs->drop_cache(r->fs->ctx, part);
    r->pr.verifying = 1;
    r->pr.file_done = 0;
    uint64_t vsize = 0;
    const int queued = r->pr.skip_pending && r->pr.skip_allowed && !r->move;
    if (queued) {
        const int action = r->progress ? r->progress(r->pctx, &r->pr) : 0;
        rc = (action && action != COPY_SKIP_CHECK) ? COPY_STOP : COPY_SKIP_CHECK;
    } else {
        rc = hash_file(r, part, got, &vsize);
    }
    const int skipped = rc == COPY_SKIP_CHECK && r->pr.skip_allowed && !r->move;
    r->pr.verifying = 0;
    r->pr.skip_allowed = r->pr.skip_pending = 0;
    if (rc == COPY_STOP) {
        drop_part(r, part);
        r->res->cancelled = 1;
        return 1;
    }
    if (!skipped && (rc || vsize != size || strcmp(want, got))) {
        if (!rc) rc = -EIO;
        msg(r->err, r->errsz, "VERIFY FAILED for %s (%llu bytes read back, sha256 %.16s.. want %.16s..)", dst,
            (unsigned long long)vsize, got, want);
        logf_(r, "%s", r->err);
        drop_part(r, part);
        return rc;
    }
    if (skipped) {
        int part_is_dir = 0;
        uint64_t part_size = 0;
        rc = g_stat(r->fs, part, &part_is_dir, &part_size);
        if (rc || part_is_dir || part_size != size) {
            msg(r->err, r->errsz, "cannot keep the unchecked copy: destination does not match the expected size");
            drop_part(r, part);
            return rc ? rc : -EIO;
        }
    }
    // Recheck either path to publication. This detects an observed collision; it is not an atomic no-replace rename.
    rc = g_stat(r->fs, dst, &d_is_dir, &d_size);
    if (rc != -ENOENT) {
        msg(r->err, r->errsz, "cannot keep the %s copy: destination appeared or could not be checked",
            skipped ? "unchecked" : "verified");
        drop_part(r, part);
        return rc ? rc : -EEXIST;
    }
    // Closing the read-back handle or checking the names may have taken time. Stop still wins.
    if (r->progress && r->progress(r->pctx, &r->pr)) {
        drop_part(r, part);
        r->res->cancelled = 1;
        return COPY_STOP;
    }
    uint64_t t = now_(r);
    rc = g_rename(r->fs, part, dst);
    lap(r, &t, &r->res->ns_commit);
    if (rc) {
        msg(r->err, r->errsz, "%s copy %s could not be renamed: %s (left as is)", skipped ? "unchecked" : "verified", part, estr(rc));
        return rc;
    }
    parts_forget(part);
    r->res->files++;
    if (skipped) {
        r->res->unverified++;
        r->pr.verify_skipped_bytes += size - vsize;
    } else {
        r->res->verified++;
    }
    r->res->bytes += size;
    r->pr.files_done++;
    *made = !skipped; // moves may act only on a positively verified copy
    if (skipped) logf_(r, "copied NOT VERIFIED (user skipped read-back) %s -> %s (%llu bytes)",
                      src, dst, (unsigned long long)size);
    else logf_(r, "copied + verified %s -> %s (%llu bytes, sha256 %s)", src, dst, (unsigned long long)size, want);
    return 0;
}

// Move: delete the source file whose verified copy just got its final name. Never a protected path or a parent of one,
// never on a drive that failed, never a name that shares its clusters with its ".ucpart" twin (resolved first).
static int drop_verified(RunCtx* r, const char* src);
static int drop_source(RunCtx* r, const char* src, const char* dst) {
    if (!path_deletable(src)) return msg(r->err, r->errsz, "%s is protected: not deleted (its copy stays)", src), -EPERM;
    int rc = r->fs->drive_ok(r->fs->ctx, src);
    if (rc) return msg(r->err, r->errsz, "copied + verified, but the source drive failed: %s NOT deleted", src), rc;
    // the verified copy must be on the destination's medium, not only in its drive cache
    uint64_t t = now_(r);
    rc = r->fs->flush ? r->fs->flush(r->fs->ctx, dst) : -EOPNOTSUPP;
    lap(r, &t, &r->res->ns_commit);
    r->res->flushes++;
    if (rc == -EOPNOTSUPP) {
        r->res->src_kept++;
        r->res->src_no_flush++;
        logf_(r, "kept at the source: the destination drive cannot flush its cache (no SYNCHRONIZE CACHE), %s", src);
        return 0;
    }
    if (rc) return msg(r->err, r->errsz, "the destination drive could not flush its cache: %s kept (%s)", src, estr(rc)), rc;
    return drop_verified(r, src);
}

// Delete a source whose verified copy is on the destination's medium (its flush returned 0).
static int drop_verified(RunCtx* r, const char* src) {
    if (!path_deletable(src)) return msg(r->err, r->errsz, "%s is protected: not deleted (its copy stays)", src), -EPERM;
    int rc = r->fs->drive_ok(r->fs->ctx, src);
    if (rc) return msg(r->err, r->errsz, "copied + verified, but the source drive failed: %s NOT deleted", src), rc;
    char keep[PATH_LIMIT], tw[PATH_LIMIT];
    if (twin_shares(r->fs, src, keep, tw, sizeof(keep))) {
        if ((rc = g_resolve_twin(r->fs, keep, tw)))
            return msg(r->err, r->errsz, "%s shares its data with %s and could not be repaired: not deleted (%s)", tw, keep,
                       estr(rc)), -EBUSY;
        r->res->shared_twins++;
    }
    if ((rc = g_unlink(r->fs, src)))
        return msg(r->err, r->errsz, "copied + verified, but %s could not be deleted: %s (both copies exist)", src,
                   estr(rc)), rc;
    r->res->moved++;
    logf_(r, "moved: source %s deleted after its verified copy", src);
    return 0;
}

// 4.2.0 deferred flush: a verified source waits in r->pend until its folder's one flush.
static int pend_add(RunCtx* r, const char* src) {
    if (r->npend == r->cpend) {
        const int c = r->cpend ? r->cpend * 2 : 64;
        char** n = realloc(r->pend, (size_t)c * sizeof(char*));
        if (!n) return -ENOMEM;
        r->pend = n, r->cpend = c;
    }
    if (!(r->pend[r->npend] = strdup(src))) return -ENOMEM;
    r->npend++;
    return 0;
}

static void pend_drop_from(RunCtx* r, int from) {
    for (int i = from; i < r->npend; i++) free(r->pend[i]);
    r->npend = from;
}

// One flush of the destination; then (move) the sources verified since `from` are deleted, only if it returned 0.
static int commit(RunCtx* r, int from) {
    uint64_t t = now_(r);
    int rc = r->fs->flush ? r->fs->flush(r->fs->ctx, r->dst_root) : -EOPNOTSUPP;
    lap(r, &t, &r->res->ns_commit);
    r->res->flushes++;
    if (rc == -EOPNOTSUPP) {    // the drive cannot confirm: every waiting source stays
        for (int i = from; i < r->npend; i++) {
            r->res->src_kept++;
            r->res->src_no_flush++;
            logf_(r, "kept at the source: the destination drive cannot flush its cache (no SYNCHRONIZE CACHE), %s", r->pend[i]);
        }
        pend_drop_from(r, from);
        return 0;
    }
    if (rc) {
        msg(r->err, r->errsz, "the destination drive could not flush its cache: %d verified source(s) kept (%s)",
            r->npend - from, estr(rc));
        pend_drop_from(r, from);
        return rc;
    }
    for (int i = from; i < r->npend && rc == 0; i++) rc = drop_verified(r, r->pend[i]);
    pend_drop_from(r, from);
    return rc;
}

// Move: remove a source folder once its files moved, only when it is empty now.
static int drop_source_dir(RunCtx* r, const char* src) {
    Names l;
    int rc = list_dir(r->fs, src, &l);
    if (rc) return msg(r->err, r->errsz, "cannot list %s: %s", src, estr(rc)), rc;
    const int empty = l.n == 0;
    names_free(&l);
    if (!empty) {
        r->res->src_dirs_kept++;
        logf_(r, "source folder kept (not empty): %s", src);
        return 0;
    }
    if (!path_deletable(src)) return msg(r->err, r->errsz, "%s is protected: not removed", src), -EPERM;
    if ((rc = r->fs->drive_ok(r->fs->ctx, src))) return msg(r->err, r->errsz, "the source drive failed: %s kept", src), rc;
    if ((rc = g_rmdir(r->fs, src))) return msg(r->err, r->errsz, "cannot remove the emptied folder %s: %s", src, estr(rc)), rc;
    r->res->src_dirs_removed++;
    logf_(r, "moved: emptied source folder %s removed", src);
    return 0;
}

static int run_entry(RunCtx* r, const char* src, const char* dst, int depth) {
    int is_dir = 0, d_is_dir = 0;
    uint64_t size = 0, d_size = 0;
    // 5.3.0: one poll per entry (file or folder), before anything of it is touched, so a cancel also stops a walk of
    // empty or tiny files (the chunk loops poll only after data moved; 2000 empty files gave 0 polls). Nothing is open
    // and no .ucpart exists here: the cancel needs no cleanup; a move keeps this and every later source.
    r->pr.src = src;
    r->pr.skip_allowed = r->pr.skip_pending = 0;
    if (r->progress && r->progress(r->pctx, &r->pr)) return r->res->cancelled = 1, 1;
    int rc = g_stat(r->fs, src, &is_dir, &size);
    if (rc) return msg(r->err, r->errsz, "cannot read %s: %s", src, estr(rc)), rc;
    if (!is_dir && is_part_name(src)) {
        logf_(r, "not copied (a partial file of an interrupted copy): %s", src);
        if (r->move) r->res->src_kept++;
        return 0;
    }
    if (!is_dir) {
        int made = 0;
        rc = copy_file(r, src, dst, size, &made);
        if (rc || !r->move) return rc;
        if (!made) {
            r->res->src_kept++;
            logf_(r, "kept at the source (not copied by this move): %s", src);
            return 0;
        }
        if (r->deferred) return pend_add(r, src);    // deleted after this folder's flush
        return drop_source(r, src, dst);
    }
    if (depth >= COPY_MAX_DEPTH) return msg(r->err, r->errsz, "folders nested too deep: %s", src), -ENAMETOOLONG;
    rc = g_stat(r->fs, dst, &d_is_dir, &d_size);
    if (rc == -ENOENT) {
        if ((rc = g_mkdir(r->fs, dst))) return msg(r->err, r->errsz, "cannot create folder %s: %s", dst, estr(rc)), rc;
        r->res->dirs++;
        logf_(r, "created folder %s", dst);
    } else if (rc) {
        return msg(r->err, r->errsz, "cannot check %s: %s", dst, estr(rc)), rc;
    } else if (!d_is_dir) {
        return msg(r->err, r->errsz, "%s exists at the destination as a file", dst), -EEXIST;
    }
    Names l;
    if ((rc = list_dir(r->fs, src, &l))) return msg(r->err, r->errsz, "cannot list %s: %s", src, estr(rc)), rc;
    const int from = r->npend;
    for (int i = 0; i < l.n && rc == 0; i++) {
        char s2[PATH_LIMIT], d2[PATH_LIMIT];
        if (path_join(s2, sizeof(s2), src, l.name[i]) || path_join(d2, sizeof(d2), dst, l.name[i])) {
            msg(r->err, r->errsz, "path too long: %s/%s", src, l.name[i]);
            rc = -ENAMETOOLONG;
            break;
        }
        rc = run_entry(r, s2, d2, depth + 1);
    }
    names_free(&l);
    if (rc) return pend_drop_from(r, from), rc;    // an error: the waiting sources of this folder stay
    if (r->deferred && (rc = commit(r, from))) return rc;    // the folder's one flush (move: then its sources)
    if (!r->move) return 0;
    return drop_source_dir(r, src);
}

// ---- move rules: the whole source walk deletable, before anything is copied ----
static int move_check(const FsOps* fs, const char* p, int depth, char* err, size_t errsz) {
    int is_dir = 0;
    uint64_t size = 0;
    int rc = g_stat(fs, p, &is_dir, &size);
    if (rc) return msg(err, errsz, "cannot read %s: %s", p, estr(rc)), rc;
    if (!path_deletable(p)) return msg(err, errsz, "protected (or holds a protected path), cannot be moved: %s", p), -EPERM;
    if (!is_dir) return 0;
    if (depth >= COPY_MAX_DEPTH) return msg(err, errsz, "folders nested too deep: %s", p), -ENAMETOOLONG;
    Names l;
    if ((rc = list_dir(fs, p, &l))) return msg(err, errsz, "cannot list %s: %s", p, estr(rc)), rc;
    for (int i = 0; i < l.n && rc == 0; i++) {
        char s2[PATH_LIMIT];
        if (path_join(s2, sizeof(s2), p, l.name[i])) {
            msg(err, errsz, "path too long: %s/%s", p, l.name[i]);
            rc = -ENAMETOOLONG;
            break;
        }
        rc = move_check(fs, s2, depth + 1, err, errsz);
    }
    names_free(&l);
    return rc;
}

int move_plan(const FsOps* fs, const char* const* srcs, int nsrc, const char* dst_dir, CopyPlan* plan, char* err,
              size_t errsz) {
    int rc = copy_plan(fs, srcs, nsrc, dst_dir, plan, err, errsz);
    if (rc) return rc;
    // one flush of the destination now: a drive without SYNCHRONIZE CACHE is known before the confirm screen
    plan->dst_no_flush = (fs->flush ? fs->flush(fs->ctx, dst_dir) : -EOPNOTSUPP) == -EOPNOTSUPP;
    for (int i = 0; i < nsrc; i++) {
        if ((rc = fs->drive_ok(fs->ctx, srcs[i])))
            return msg(err, errsz, "the source drive refuses writes (an earlier error): nothing can be moved"), rc;
        if ((rc = move_check(fs, srcs[i], 0, err, errsz))) return rc;
    }
    return 0;
}

static double mib_s(uint64_t b, uint64_t ns) { return ns ? (double)b / 1048576.0 / ((double)ns / 1e9) : 0; }

void copy_breakdown_text(const CopyResult* x, char* out, size_t n) {
    const uint64_t phases = x->ns_copy_wall + x->ns_verify_wall;
    const uint64_t other = x->ns_total > phases ? x->ns_total - phases : 0;
    snprintf(out, n,
             "breakdown: total %.2f s wall | copy %.2f s wall | verify %.2f s wall | other %.2f s wall | "
             "SD writer files %llu | SD reader files %llu | service times%s: source read %.1f MiB %.2f s (%.1f MiB/s) | "
             "destination write %.1f MiB %.2f s (%.1f MiB/s) | fsync+close+rename+flush %.2f s | "
             "read-back %.1f MiB %.2f s (%.1f MiB/s) | sha256 %.1f MiB %.2f s (%.0f MiB/s)",
             x->ns_total / 1e9, x->ns_copy_wall / 1e9, x->ns_verify_wall / 1e9, other / 1e9,
             (unsigned long long)x->overlap_files, (unsigned long long)x->sd_reader_files,
             x->overlap_files || x->sd_reader_files ? " (may overlap)" : "",
             x->b_src_read / 1048576.0, x->ns_src_read / 1e9, mib_s(x->b_src_read, x->ns_src_read),
             x->b_dst_write / 1048576.0, x->ns_dst_write / 1e9, mib_s(x->b_dst_write, x->ns_dst_write), x->ns_commit / 1e9,
             x->b_verify_read / 1048576.0, x->ns_verify_read / 1e9, mib_s(x->b_verify_read, x->ns_verify_read),
             x->b_hash / 1048576.0, x->ns_hash / 1e9, mib_s(x->b_hash, x->ns_hash));
}

static void copy_breakdown(const CopyResult* x, void* lctx, CopyLogFn log) {
    if (!log) return;
    char line[600];
    copy_breakdown_text(x, line, sizeof(line));
    log(lctx, line);
}

static int run_job(const FsOps* fs, int move, const char* const* srcs, int nsrc, const char* dst_dir,
                   CopyProgressFn progress, void* pctx, CopyLogFn log, void* lctx, CopyResult* res, char* err, size_t errsz) {
    memset(res, 0, sizeof(*res));
    CopyPlan plan;
    int rc = move ? move_plan(fs, srcs, nsrc, dst_dir, &plan, err, errsz) : copy_plan(fs, srcs, nsrc, dst_dir, &plan, err, errsz);
    if (rc) return rc;
    RunCtx r = {.fs = fs, .move = move, .progress = progress, .pctx = pctx, .log = log, .lctx = lctx, .res = res,
                .err = err, .errsz = errsz, .dst_root = dst_dir};
    // 4.2.0: to a USB drive, flush once per folder and at the end instead of after every file operation
    r.deferred = fs->defer_sync && path_root(dst_dir) >= 0 && path_root(dst_dir) <= 7;
    r.pr.total_bytes = plan.bytes;
    r.pr.files_total = plan.files;
    if (!(r.buf = malloc(COPY_CHUNK))) return msg(err, errsz, "out of memory"), -ENOMEM;
    if (r.deferred) fs->defer_sync(fs->ctx, dst_dir, 1);    // after the malloc: no early return leaves deferral on
    const uint64_t t0 = now_(&r);
    logf_(&r, "%s: %d item(s) -> %s: %llu files, %llu folders, %llu bytes, %llu existing files skipped; free %llu",
          move ? "move job" : "job", nsrc, dst_dir, (unsigned long long)plan.files, (unsigned long long)plan.dirs, (unsigned long long)plan.bytes,
          (unsigned long long)plan.skip_files, (unsigned long long)plan.free_bytes);
    for (int i = 0; i < nsrc && rc == 0; i++) {
        char dst[PATH_LIMIT];
        if (path_join(dst, sizeof(dst), dst_dir, path_base(srcs[i]))) {
            rc = -ENAMETOOLONG;
            msg(err, errsz, "destination path too long for %s", srcs[i]);
            break;
        }
        rc = run_entry(&r, srcs[i], dst, 0);
    }
    if (r.deferred) {    // the job's last flush (move: the top-level sources), then per-operation flushes back on
        if (rc == 0) rc = commit(&r, 0);
        else {                // stopped or cancelled: keep every pending source, but flush what was already copied
            pend_drop_from(&r, 0);
            (void)fs->flush(fs->ctx, dst_dir);
        }
        fs->defer_sync(fs->ctx, dst_dir, 0);
    }
    free(r.pend);
    free(r.buf);
    res->ns_total = now_(&r) - t0;
    copy_breakdown(res, r.lctx, log);
    if (rc == 1) logf_(&r, "job cancelled after %llu files", (unsigned long long)res->files);
    else if (rc) logf_(&r, "job STOPPED: %s", err);
    else logf_(&r, "job done: %llu files (%llu bytes), %llu verified, %llu NOT VERIFIED, %llu folders created, %llu skipped",
               (unsigned long long)res->files, (unsigned long long)res->bytes, (unsigned long long)res->verified,
               (unsigned long long)res->unverified, (unsigned long long)res->dirs, (unsigned long long)res->skip_files);
    if (move)
        logf_(&r, "move: %llu source files deleted, %llu kept, %llu source folders removed, %llu kept",
              (unsigned long long)res->moved, (unsigned long long)res->src_kept, (unsigned long long)res->src_dirs_removed,
              (unsigned long long)res->src_dirs_kept);
    return rc;
}

int copy_run(const FsOps* fs, const char* const* srcs, int nsrc, const char* dst_dir, CopyProgressFn progress, void* pctx,
             CopyLogFn log, void* lctx, CopyResult* res, char* err, size_t errsz) {
    return run_job(fs, 0, srcs, nsrc, dst_dir, progress, pctx, log, lctx, res, err, errsz);
}

int move_run(const FsOps* fs, const char* const* srcs, int nsrc, const char* dst_dir, CopyProgressFn progress, void* pctx,
             CopyLogFn log, void* lctx, CopyResult* res, char* err, size_t errsz) {
    return run_job(fs, 1, srcs, nsrc, dst_dir, progress, pctx, log, lctx, res, err, errsz);
}

// ---- delete ----
typedef struct {
    const FsOps* fs;
    uint64_t files, dirs, bytes;
    int remove;
    CopyLogFn log;
    void* lctx;
    char* err;
    size_t errsz;
} DelCtx;

static int del_entry(DelCtx* c, const char* p, int depth) {
    int is_dir = 0;
    uint64_t size = 0;
    int rc = g_stat(c->fs, p, &is_dir, &size);
    if (rc) return msg(c->err, c->errsz, "cannot read %s: %s", p, estr(rc)), rc;
    if (!path_writable(p)) return msg(c->err, c->errsz, "protected, not deleted: %s", p), -EPERM;
    if (!is_dir) {
        char keep[PATH_LIMIT], tw[PATH_LIMIT];
        if (c->remove && twin_shares(c->fs, p, keep, tw, sizeof(keep))) {    // never unlink a name sharing clusters
            if ((rc = g_resolve_twin(c->fs, keep, tw)))
                return msg(c->err, c->errsz, "%s shares its data with %s and could not be repaired: not deleted (%s)",
                           tw, keep, estr(rc)), -EBUSY;
            if (c->log) {
                char line[PATH_LIMIT * 2 + 64];
                snprintf(line, sizeof(line), "repaired before deleting: %s shared its clusters with %s", tw, keep);
                c->log(c->lctx, line);
            }
            if (!strcmp(p, tw)) {    // the duplicate itself is gone now
                c->files++;
                return 0;
            }
        }
        if (c->remove && (rc = g_unlink(c->fs, p))) return msg(c->err, c->errsz, "cannot delete %s: %s", p, estr(rc)), rc;
        c->files++;
        c->bytes += size;
        return 0;
    }
    if (depth >= COPY_MAX_DEPTH) return msg(c->err, c->errsz, "folders nested too deep: %s", p), -ENAMETOOLONG;
    Names l;
    if ((rc = list_dir(c->fs, p, &l))) return msg(c->err, c->errsz, "cannot list %s: %s", p, estr(rc)), rc;
    for (int i = 0; i < l.n && rc == 0; i++) {
        char s2[PATH_LIMIT];
        if (path_join(s2, sizeof(s2), p, l.name[i])) {
            msg(c->err, c->errsz, "path too long: %s/%s", p, l.name[i]);
            rc = -ENAMETOOLONG;
            break;
        }
        rc = del_entry(c, s2, depth + 1);
    }
    names_free(&l);
    if (rc) return rc;
    if (c->remove && (rc = g_rmdir(c->fs, p))) return msg(c->err, c->errsz, "cannot delete folder %s: %s", p, estr(rc)), rc;
    c->dirs++;
    return 0;
}

static int del_all(DelCtx* c, const char* const* paths, int n) {
    if (n < 1 || n > COPY_MAX_SOURCES) return msg(c->err, c->errsz, "nothing selected"), -EINVAL;
    for (int i = 0; i < n; i++)
        if (!path_writable(paths[i])) return msg(c->err, c->errsz, "protected or not allowed: %s", paths[i]), -EPERM;
    for (int i = 0; i < n; i++) {
        const int rc = del_entry(c, paths[i], 0);
        if (rc) return rc;
        if (c->remove && c->log) {
            char line[PATH_LIMIT + 32];
            snprintf(line, sizeof(line), "deleted %s", paths[i]);
            c->log(c->lctx, line);
        }
    }
    return 0;
}

int delete_plan(const FsOps* fs, const char* const* paths, int n, uint64_t* files, uint64_t* dirs, uint64_t* bytes,
                char* err, size_t errsz) {
    DelCtx c = {.fs = fs, .err = err, .errsz = errsz};
    const int rc = del_all(&c, paths, n);
    *files = c.files, *dirs = c.dirs, *bytes = c.bytes;
    return rc;
}

int delete_tree(const FsOps* fs, const char* const* paths, int n, CopyLogFn log, void* lctx, char* err, size_t errsz) {
    DelCtx p = {.fs = fs, .err = err, .errsz = errsz};
    const int rc = del_all(&p, paths, n);    // the whole walk first: a protected entry anywhere -> nothing is deleted
    if (rc) return rc;
    DelCtx c = {.fs = fs, .remove = 1, .log = log, .lctx = lctx, .err = err, .errsz = errsz};
    return del_all(&c, paths, n);
}

// ---- mkdir ----
// 5.4.0: the first free "New folder" / "New folder (2)" .. "(99)" name in dir (the keyboard's suggestion). 0 or -errno.
int folder_suggest(const FsOps* fs, const char* dir, char* name, size_t namesz) {
    for (int i = 1; i <= 99; i++) {
        char n[32], p[PATH_LIMIT];
        if (i == 1) snprintf(n, sizeof(n), "New folder");
        else snprintf(n, sizeof(n), "New folder (%d)", i);
        if (path_join(p, sizeof(p), dir, n)) return -ENAMETOOLONG;
        int is_dir = 0;
        uint64_t sz = 0;
        const int s = g_stat(fs, p, &is_dir, &sz);
        if (s == 0) continue;
        if (s != -ENOENT) return s;
        snprintf(name, namesz, "%s", n);
        return 0;
    }
    snprintf(name, namesz, "New folder");
    return 0;
}

// 1 when a and b differ only in ASCII letter case (FAT and exFAT treat them as the same name).
static int same_but_case(const char* a, const char* b) {
    for (;; a++, b++) {
        const int x = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a, y = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (x != y) return 0;
        if (!*a) return 1;
    }
}

// 5.4.0: creates the folder <name> in dir. Never over an existing entry. 0 with the path in made, or -errno.
int make_folder_named(const FsOps* fs, const char* dir, const char* name, char* made, size_t madesz, char* err,
                      size_t errsz) {
    if (!path_allowed(dir) || (!path_is_root(dir) && !path_writable(dir)))
        return msg(err, errsz, "cannot create a folder in %s (protected or not allowed)", dir), -EPERM;
    if (!name_ok(name) || is_part_name(name)) return msg(err, errsz, "\"%s\": name not valid on FAT/exFAT", name), -EINVAL;
    char p[PATH_LIMIT];
    if (path_join(p, sizeof(p), dir, name)) return msg(err, errsz, "path too long"), -ENAMETOOLONG;
    if (!path_writable(p)) return msg(err, errsz, "%s is protected", p), -EPERM;
    int is_dir = 0;
    uint64_t sz = 0;
    const int s = g_stat(fs, p, &is_dir, &sz);
    if (s == 0) return msg(err, errsz, "%s already exists as %s", name, is_dir ? "a folder" : "a file"), -EEXIST;
    if (s != -ENOENT) return msg(err, errsz, "cannot check %s: %s", p, estr(s)), s;
    const int rc = g_mkdir(fs, p);
    if (rc) return msg(err, errsz, "cannot create %s: %s", p, estr(rc)), rc;
    snprintf(made, madesz, "%s", p);
    return 0;
}

// 5.4.0: renames the file or folder src to <name> in the same folder. src must be path_deletable (not protected, and
// holding nothing protected); a half-finished copy (.ucpart) is neither renamed nor made; never over an existing entry
// (a change of letter case only is passed to the filesystem). 0 with the new path in out (src itself when the name is
// unchanged), or -errno.
int rename_entry(const FsOps* fs, const char* src, const char* name, char* out, size_t outsz, char* err, size_t errsz) {
    if (!path_deletable(src)) return msg(err, errsz, "%s is protected", src), -EPERM;
    if (is_part_name(src)) return msg(err, errsz, "%s is a half-finished copy (delete it instead)", path_base(src)), -EPERM;
    if (!name_ok(name) || is_part_name(name)) return msg(err, errsz, "\"%s\": name not valid on FAT/exFAT", name), -EINVAL;
    char dir[PATH_LIMIT], dst[PATH_LIMIT];
    if (path_parent(dir, sizeof(dir), src) || path_join(dst, sizeof(dst), dir, name))
        return msg(err, errsz, "path too long"), -ENAMETOOLONG;
    if (!strcmp(src, dst)) return snprintf(out, outsz, "%s", src), 0;
    if (!path_writable(dst)) return msg(err, errsz, "%s is protected", dst), -EPERM;
    int rc = fs->drive_ok ? fs->drive_ok(fs->ctx, src) : 0;
    if (rc) return msg(err, errsz, "the drive of %s is not usable: %s", src, estr(rc)), rc;
    if (!same_but_case(path_base(src), name)) {
        int is_dir = 0;
        uint64_t sz = 0;
        const int s = g_stat(fs, dst, &is_dir, &sz);
        if (s == 0) return msg(err, errsz, "%s already exists as %s", name, is_dir ? "a folder" : "a file"), -EEXIST;
        if (s != -ENOENT) return msg(err, errsz, "cannot check %s: %s", dst, estr(s)), s;
    }
    rc = g_rename(fs, src, dst);
    if (rc) return msg(err, errsz, "cannot rename %s: %s", src, estr(rc)), rc;
    if (fs->flush) (void)fs->flush(fs->ctx, dst);    // USB: the new name reaches the drive now, not at exit
    snprintf(out, outsz, "%s", dst);
    return 0;
}

// 5.4.0: moves files and folders into another folder of the same volume by renaming them: no copy, so nothing is ever
// half-written or in two places. Every source is checked before anything moves: path_deletable, not a .ucpart, on
// dst_dir's volume, not already in dst_dir, not dst_dir or a folder holding it, no two sources with one name, and no
// entry of that name in dst_dir (never overwritten). Then each is renamed in turn; the first error stops the rest.
// 0 with *moved = n, or -errno with *moved = how many moved before it.
int move_within(const FsOps* fs, const char* const* srcs, int n, const char* dst_dir, int* moved, char* err,
                size_t errsz) {
    *moved = 0;
    if (!path_allowed(dst_dir) || (!path_is_root(dst_dir) && !path_writable(dst_dir)))
        return msg(err, errsz, "%s is protected or not allowed", dst_dir), -EPERM;
    int is_dir = 0;
    uint64_t sz = 0;
    int rc = g_stat(fs, dst_dir, &is_dir, &sz);
    if (rc) return msg(err, errsz, "cannot open %s: %s", dst_dir, estr(rc)), rc;
    if (!is_dir) return msg(err, errsz, "%s is not a folder", dst_dir), -ENOTDIR;
    char dst[PATH_LIMIT], par[PATH_LIMIT];
    for (int i = 0; i < n; i++) {
        const char* s = srcs[i];
        if (!path_deletable(s)) return msg(err, errsz, "%s is protected", s), -EPERM;
        if (is_part_name(s)) return msg(err, errsz, "%s is a half-finished copy (delete it instead)", path_base(s)), -EPERM;
        if (path_root(s) != path_root(dst_dir)) return msg(err, errsz, "%s is on another drive", s), -EXDEV;
        if (path_parent(par, sizeof(par), s) || path_join(dst, sizeof(dst), dst_dir, path_base(s)))
            return msg(err, errsz, "%s: path too long", s), -ENAMETOOLONG;
        if (!strcmp(par, dst_dir)) return msg(err, errsz, "%s is already in that folder (same folder)", path_base(s)), -EINVAL;
        if (path_within(s, dst_dir)) return msg(err, errsz, "%s can't go inside itself (folder into itself)", path_base(s)), -EINVAL;
        if (!path_writable(dst)) return msg(err, errsz, "%s is protected", dst), -EPERM;
        for (int j = 0; j < i; j++)
            if (same_but_case(path_base(srcs[j]), path_base(s)))
                return msg(err, errsz, "%s already exists as another selected item", path_base(s)), -EEXIST;
        rc = g_stat(fs, s, &is_dir, &sz);
        if (rc) return msg(err, errsz, "cannot check %s: %s", s, estr(rc)), rc;
        rc = g_stat(fs, dst, &is_dir, &sz);
        if (rc == 0) return msg(err, errsz, "%s already exists as %s", path_base(s), is_dir ? "a folder" : "a file"), -EEXIST;
        if (rc != -ENOENT) return msg(err, errsz, "cannot check %s: %s", dst, estr(rc)), rc;
    }
    rc = fs->drive_ok ? fs->drive_ok(fs->ctx, dst_dir) : 0;
    if (rc) return msg(err, errsz, "the drive of %s is not usable: %s", dst_dir, estr(rc)), rc;
    for (int i = 0; i < n; i++) {
        if (path_join(dst, sizeof(dst), dst_dir, path_base(srcs[i]))) {
            rc = -ENAMETOOLONG;
            msg(err, errsz, "%s: path too long", srcs[i]);
            break;
        }
        rc = g_rename(fs, srcs[i], dst);
        if (rc) {
            msg(err, errsz, "cannot move %s: %s", srcs[i], estr(rc));
            break;
        }
        (*moved)++;
    }
    if (fs->flush) (void)fs->flush(fs->ctx, dst_dir);    // USB: the moves reach the drive now, not at exit
    return rc;
}

int make_folder(const FsOps* fs, const char* dir, char* made, size_t madesz, char* err, size_t errsz) {
    if (!path_allowed(dir) || (!path_is_root(dir) && !path_writable(dir)))
        return msg(err, errsz, "cannot create a folder in %s (protected or not allowed)", dir), -EPERM;
    for (int i = 1; i <= 99; i++) {
        char name[32], p[PATH_LIMIT];
        if (i == 1) snprintf(name, sizeof(name), "New folder");
        else snprintf(name, sizeof(name), "New folder (%d)", i);
        if (path_join(p, sizeof(p), dir, name)) return msg(err, errsz, "path too long"), -ENAMETOOLONG;
        int is_dir = 0;
        uint64_t sz = 0;
        const int s = g_stat(fs, p, &is_dir, &sz);
        if (s == 0) continue;
        if (s != -ENOENT) return msg(err, errsz, "cannot check %s: %s", p, estr(s)), s;
        const int rc = g_mkdir(fs, p);
        if (rc) return msg(err, errsz, "cannot create %s: %s", p, estr(rc)), rc;
        snprintf(made, madesz, "%s", p);
        return 0;
    }
    return msg(err, errsz, "\"New folder\" .. \"New folder (99)\" all exist"), -EEXIST;
}
