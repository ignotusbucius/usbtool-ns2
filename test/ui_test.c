// usbcopy host UI test (ASan + UBSan): the real source/main.c (compiled with -Dmain=app_main against test/stub/switch.h),
// source/fsops.c, copy.c and paths.c, run in a scratch directory holding two host folders named "sdmc:" and "ums0:"
// (so "sdmc:/x" and "ums0:/x" are plain relative paths), with libounce and usbfs2 replaced by recording stubs. Each
// scenario runs main() in a forked child with a scripted pad and ONE exit request (appletMainLoop() returning false
// once, as libounce does on a HOME close) injected at a chosen moment:
//   copy    during a copy (a ".ucpart" exists): the copy is cancelled, the .ucpart removed, main() leaves its loop at
//           once (the latched request), unmounts + flushes the USB drive, closes usb:hs, calls appletUnlockExit, returns
//   delete  while the delete confirm box is open: nothing is deleted, then the same exit sequence
//   idle    in the main loop: the same exit sequence (control)
//   move    ZL during a move (a ".ucpart" exists): cancelled, the .ucpart removed, the SOURCE file kept, the same exit
//   movedone ZL + A, no exit request until the move finished: the source file and its emptied folder gone, the copy at
//           the destination; then the exit sequence
//   hotswap usbfs2_poll() reports the drive removed, then a new drive connected: "USB drive removed" and
//           "USB drive connected: <name>" are shown and logged, the USB pane is reloaded; then the exit sequence
//   (5.0.0) the confirm cards are logged as shown ("card: " lines): the copy card names the item, its size and the
//           destination; the delete card names the item and its counts and needs Y (A, a tap on the card's body and a
//           tap outside the card all cancel; a tap on the card's Y button deletes); the SYNC-less move card says copy
//           only, originals kept; touch: tap a row = select, tap it again = open, tap a footer button = that button,
//           tap a pane = pick it
//   (5.0.0) every frame is drawn by the real ui.c into the stub framebuffer under ASan + UBSan
// Usage: build/host/ui_test <scratch directory>
//        build/host/ui_test <scratch directory> --preview <out directory>   (the ui-preview/ frames, as PPM files)
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/statvfs.h>
#include <switch.h>
#include "ui.h"
#include "usbfs2.h"
#include "fsops.h"
#include "osk.h"
#include <time.h>

int app_main(void);

static int g_cases, g_fail;
#define CHECK(c, ...)                                                                \
    do {                                                                             \
        g_cases++;                                                                   \
        if (!(c)) {                                                                  \
            g_fail++;                                                                \
            printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #c);                     \
            printf(__VA_ARGS__);                                                     \
            printf("\n");                                                            \
        }                                                                            \
    } while (0)

// ---- recording stubs
static FILE* g_ev;
static void ev(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_ev, fmt, ap);
    va_end(ap);
    fputc('\n', g_ev);
    fflush(g_ev);
}

enum { INJ_COPY, INJ_DELETE, INJ_IDLE, INJ_MOVED, INJ_VERIFY_STOP, INJ_SKIP_WRITE, INJ_SKIP_VERIFY, INJ_SKIP_TAP, INJ_SKIP_STOP,
       INJ_SKIP_AT_RENAME_B, INJ_SKIP_AT_RENAME_HOME };
static int g_hotswap, g_polls, g_mounts = 1, g_nosync;
static int g_inject, g_injected, g_verify_sent, g_skip_polls, g_pre_rename;
static const u64* g_script;
static int g_nscript, g_pos, g_after;
static u64 g_tick, g_updates;
static int g_mounted = 1;

// script entries beyond the pad buttons (5.0.0)
#define T_DOWN(x, y) (1ull << 48 | (u64)(x) | (u64)(y) << 16)    // a finger down at (x, y) (stays down)
#define T_UP (1ull << 49)                                       // the finger lifted
#define SHOT(i) (1ull << 50 | (u64)(i))                          // --preview: save the frame on screen as shot i
#define T_FOOT(b) (1ull << 51 | (u64)(b))                         // a finger down on the footer button of b
#define T_CARD(b) (1ull << 52 | (u64)(b))                         // a finger down on the card button of b
// 5.3.0: held buttons and the clock
#define HOLD(b) (1ull << 53 | (u64)(b))                           // b pressed and kept down
#define RELEASE(b) (1ull << 54 | (u64)(b))                        // b let go
#define ADV(ms) (1ull << 55 | (u64)(ms))                          // the clock moves on by ms
#define PROBE_RING (1ull << 56)                                   // event "ring <0..1>": the hold ring last drawn
#define PROBE_FOOT (1ull << 57)                                   // event "foot ...": the footer slots last drawn
#define TICKSTEP(ms) (1ull << 58 | (u64)(ms))                     // each clock read moves it by ms (default 10)
#define PROBE_PROG (1ull << 59)                                   // event "prog <state>": the progress card last drawn
#define SHOT_CUE(i) (1ull << 60 | (u64)(i))                       // --preview: shot i = the hold-completed frame
#define SHOT_STOP(i) (1ull << 61 | (u64)(i))                      // --preview: shot i = the first "Stopping" frame
static u64 g_held, g_tickstep = 19200000ull / 100;
static int g_cue_shot = -1, g_stop_shot = -1;
static int g_touch, g_tx, g_ty;
static int g_preview;
static int g_nofb;    // 5.0.1: framebufferCreate fails (no picture)
static const char* g_shotdir;
static uint16_t g_fbmem[UI_W * UI_H];
static u64 g_frames;
static const char* const kShot[] = {"main", "usb-empty", "copy-confirm", "move-confirm-nosync", "delete-confirm",
                                    "progress", "hotswap-toast", "error", "hold-copy-25", "hold-copy-75",
                                    "hold-copy-retreat", "hold-copy-complete", "hold-delete-25", "hold-delete-75",
                                    "hold-delete-retreat", "hold-delete-complete", "stopping", "main-selected",
                                    "name-menu", "moving", "move-put", "move-card"};

NWindow* nwindowGetDefault(void) { return NULL; }
Result framebufferCreate(Framebuffer* fb, NWindow* win, u32 width, u32 height, u32 format, u32 num_fbs) {
    (void)win, (void)num_fbs;
    if (width != UI_W || height != UI_H || format != PIXEL_FORMAT_RGB_565) return ev("framebufferCreate bad args"), 1;
    if (g_nofb) return 0x1234;
    memset(fb, 0, sizeof(*fb));
    return 0;
}
Result framebufferMakeLinear(Framebuffer* fb) { return fb->has_init = true, 0; }
void framebufferClose(Framebuffer* fb) { fb->has_init = false; }
void* framebufferBegin(Framebuffer* fb, u32* out_stride) {
    if (!fb->has_init) ev("framebufferBegin before framebufferMakeLinear");
    *out_stride = UI_W * 2;
    return g_fbmem;
}
static void shot(int i);
void framebufferEnd(Framebuffer* fb) {
    (void)fb, g_frames++;
    if (g_cue_shot >= 0 && ui_last_card_ring() >= 1) shot(g_cue_shot), g_cue_shot = -1;
    if (g_stop_shot >= 0 && ui_last_progress_state() == 1) shot(g_stop_shot), g_stop_shot = -1;
}
void hidInitializeTouchScreen(void) {}
size_t hidGetTouchScreenStates(HidTouchScreenState* st, size_t count) {
    if (!count) return 0;
    memset(st, 0, sizeof(*st));
    st->count = g_touch ? 1 : 0;
    st->touches[0].x = (u32)g_tx, st->touches[0].y = (u32)g_ty;
    return 1;
}

static void shot(int i) {
    if (!g_preview || i < 0 || i >= (int)(sizeof(kShot) / sizeof(kShot[0]))) return;
    char path[1200];
    snprintf(path, sizeof(path), "%s/%s.ppm", g_shotdir, kShot[i]);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", UI_W, UI_H);
    for (int k = 0; k < UI_W * UI_H; k++) {
        const uint16_t v = g_fbmem[k];
        const int r = v >> 11 & 31, g = v >> 5 & 63, b = v & 31;
        fputc(r << 3 | r >> 2, f), fputc(g << 2 | g >> 4, f), fputc(b << 3 | b >> 2, f);
    }
    fclose(f);
    ev("shot %s after %llu frames", kShot[i], (unsigned long long)g_frames);
}

// A finger on the footer button / card button that stands for b, found through the renderer's own hit tests.
static void touch_target(int card, u64 b) {
    for (int y = card ? 0 : 660; y < (card ? UI_H : UI_H - 4); y += 3)
        for (int x = 0; x < UI_W; x += 3)
            if ((card ? ui_hit_card(x, y) : ui_hit_footer(x, y)) == b) {
                g_touch = 1, g_tx = x + 6, g_ty = y + 6;
                ev("touch %s 0x%llx at %d,%d", card ? "card" : "footer", (unsigned long long)b, g_tx, g_ty);
                return;
            }
    ev("touch target 0x%llx not found", (unsigned long long)b);
}

// Raise Stop at the last name check on the explicit skip path, not during the write.
int __real_stat(const char* p, struct stat* st);
int __wrap_stat(const char* p, struct stat* st) {
    const int rc = __real_stat(p, st);
    if (g_inject >= INJ_SKIP_AT_RENAME_B && g_skip_polls >= 3 && !g_pre_rename &&
        !strcmp(p, "ums0:/Big/big.bin") && rc == -1 && errno == ENOENT) {
        g_pre_rename = 1;
        ev("stop armed at final stat");
        errno = ENOENT;
    }
    return rc;
}

// --preview: a plausible drive and space (statvfs of the host directories otherwise)
int __real_statvfs(const char* p, struct statvfs* s);
int __wrap_statvfs(const char* p, struct statvfs* s) {
    const int rc = __real_statvfs(p, s);
    if (!g_preview || rc) return rc;
    const int usb = !strncmp(p, "ums", 3);
    s->f_bsize = s->f_frsize = usb ? 32768 : 1;
    const uint64_t total = usb ? 61495ull << 20 : 59660ull << 20, avail = usb ? 23382ull << 20 : 42219ull << 20;
    s->f_blocks = total / s->f_frsize, s->f_bavail = s->f_bfree = avail / s->f_frsize;
    return 0;
}

PrintConsole* consoleInit(PrintConsole* c) { return c; }
void consoleClear(void) {}
void consoleExit(PrintConsole* c) { (void)c; }
void consoleUpdate(PrintConsole* c) { (void)c; }
u64 armGetSystemTick(void) { return g_tick += g_tickstep; }    // 10 ms per call (TICKSTEP changes it)
u64 armTicksToNs(u64 t) { return t * 625 / 12; }
void svcSleepThread(s64 ns) { (void)ns; }
void diagAbortWithResult(Result rc) { ev("abort %u", rc), _exit(3); }
Result smInitialize(void) { return 0; }
Result appletInitialize(void) { return 0; }
Result hidInitialize(void) { return 0; }
Result timeInitialize(void) { return 0; }
Result fsInitialize(void) { return 0; }
Result fsdevMountSdmc(void) { return 0; }
u32 __nx_applet_type;
void __libnx_init_time(void) {}
void __libnx_init_cwd(void) {}
Result appletLockExit(void) { return ev("lock"), 0; }
Result appletUnlockExit(void) { return ev("unlock"), 0; }

bool appletMainLoop(void) {
    if (g_injected) return true;    // libounce: false ONCE per exit request, then true again
    int now = 0;
    if (g_inject == INJ_SKIP_AT_RENAME_HOME && g_pre_rename) now = 1;
    else if (g_inject == INJ_COPY) now = access("ums0:/Big/big.bin.ucpart", F_OK) == 0;
    else if (g_inject == INJ_DELETE) now = g_pos >= g_nscript && ++g_after >= 5;    // the confirm box is waiting
    else if (g_inject == INJ_MOVED) now = access("sdmc:/Big", F_OK) != 0 && ++g_after >= 3;    // after the move finished
    else if (g_inject >= INJ_VERIFY_STOP) now = g_pos >= g_nscript && ++g_after >= 30;
    else now = g_pos >= g_nscript && ++g_after >= 3;
    if (!now) return true;
    g_injected = 1;
    ev("exit-request");
    return false;
}

void padConfigureInput(u32 max, u32 styles) { (void)max, (void)styles; }
void padInitializeDefault(PadState* p) { memset(p, 0, sizeof(*p)); }
void padUpdate(PadState* p) {
    if (++g_updates > 200000) ev("STUCK: main() never left its loop"), _exit(4);
    u64 e = g_pos < g_nscript ? g_script[g_pos++] : 0;
    if (!e && g_inject == INJ_VERIFY_STOP && !g_verify_sent && ui_last_progress_state() == 2) {
        e = HidNpadButton_B;
        g_verify_sent = 1;
        ev("injected B during verify");
    }
    if (!e && g_inject >= INJ_SKIP_WRITE && access("ums0:/Big/big.bin.ucpart", F_OK) == 0 &&
        ui_last_progress_state() == (g_inject == INJ_SKIP_VERIFY ? 2 : 0)) {
        switch (++g_skip_polls) {
        case 1: break; // the new file's first progress poll arms the hold
        case 2:
            e = g_inject == INJ_SKIP_TAP ? HidNpadButton_Y : HOLD(HidNpadButton_Y);
            ev("injected Y");
            break;
        case 3: if (g_inject != INJ_SKIP_TAP) e = ADV(2100); break;
        case 4: if (g_inject == INJ_SKIP_STOP) e = HidNpadButton_B; break;
        }
    }
    if (g_inject == INJ_SKIP_AT_RENAME_B && g_pre_rename == 1) {
        e = HidNpadButton_B;
        g_pre_rename = 2;
    }
    u64 held = g_held | (e >> 48 ? 0 : e);    // a plain entry is a tap: down and held for this one frame
    if (e >> 48) {
        const u64 v = e & 0xffffffffull;
        u64 down = 0;
        if (e & 1ull << 48) g_touch = 1, g_tx = (int)(e & 0xffff), g_ty = (int)(e >> 16 & 0xffff);
        if (e & 1ull << 49) g_touch = 0;
        if (e & 1ull << 50) shot((int)(e & 0xff));
        if (e & 1ull << 51) touch_target(0, v);
        if (e & 1ull << 52) touch_target(1, v);
        if (e & 1ull << 53) down = v & ~g_held, g_held |= v;
        if (e & 1ull << 54) g_held &= ~v;
        if (e & 1ull << 55) g_tick += v * 19200ull;
        if (e & 1ull << 56) ev("ring %.3f", ui_last_card_ring());
        if (e & 1ull << 57) {
            int x[16], w[16], px = 0;
            const int n = ui_footer_layout(x, w, &px, 16);
            char l[400];
            size_t o = (size_t)snprintf(l, sizeof(l), "foot px=%d n=%d", px, n);
            for (int i = 0; i < n && o < sizeof(l); i++) o += (size_t)snprintf(l + o, sizeof(l) - o, " %d:%d", x[i], w[i]);
            ev("%s", l);
        }
        if (e & 1ull << 58) g_tickstep = v * 19200ull;
        if (e & 1ull << 59) ev("prog %d", ui_last_progress_state());
        if (e & 1ull << 60) g_cue_shot = (int)v;
        if (e & 1ull << 61) g_stop_shot = (int)v;
        e = down;
        held = g_held;
    }
    p->down = e;
    p->held = held;
}
u64 padGetButtonsDown(const PadState* p) { return p->down; }
u64 padGetButtons(const PadState* p) { return p->held; }

int usbfs2_init(Usbfs2LogFn log, int verbosity) { (void)log, (void)verbosity; return 0; }
void usbfs2_set_verbosity(int v) { (void)v; }
int usbfs2_mount(void) { return g_mounted ? 1 : -1; }
int usbfs2_volume_count(void) { return g_mounted; }
int usbfs2_volume(int i, Usbfs2Volume* o) {
    if (!g_mounted || i) return -1;
    memset(o, 0, sizeof(*o));
    snprintf(o->device, sizeof(o->device), "ums0");
    snprintf(o->root, sizeof(o->root), "ums0:/");
    o->fstype = USBFS2_FS_EXFAT, o->fs_name = "exFAT", o->scheme = "MBR", o->block_size = 512, o->block_count = 1 << 20;
    if (g_preview) o->block_count = 61495ull << 11;
    return 0;
}
int usbfs2_drive(Usbfs2Drive* o) {
    memset(o, 0, sizeof(*o));
    o->attached = g_mounted;
    o->sync_unsupported = g_nosync;
    o->mounts = (uint32_t)g_mounts;
    o->attaches = (uint32_t)g_mounts;
    snprintf(o->vendor, sizeof(o->vendor), "HOST");
    if (g_preview) snprintf(o->vendor, sizeof(o->vendor), "Demo    "), snprintf(o->product, sizeof(o->product), "USB drive       ");
    return 0;
}
int usbfs2_poll(void) {
    if (!g_hotswap) return 0;
    g_polls++;
    if (g_hotswap == 2) return g_polls == 3 ? (ev("poll: drive connected"), g_mounted = 1, g_mounts = 1, 1) : 0;
    if (g_hotswap == 3) return g_polls == 1 ? (ev("poll: drive connected"), g_mounted = 1, g_mounts = 1, 1) : 0;
    if (g_polls == 2) return ev("poll: drive removed"), g_mounted = 0, 1;
    if (g_polls == 4) return ev("poll: drive connected"), g_mounted = 1, g_mounts = 2, 1;
    return 0;
}
int usbfs2_sync(void) { return 0; }
void usbfs2_defer_sync(int on) { (void)on; }
void usbfs2_drop_cache(void) {}
int usbfs2_first_cluster(const char* p, uint64_t* c) { (void)p, *c = 0; return -1; }
int usbfs2_resolve_twin(const char* a, const char* b) { (void)a, (void)b; return -1; }
int usbfs2_unmount(void) {
    ev("unmount (flush) ucpart=%d", access("ums0:/Big/big.bin.ucpart", F_OK) == 0);
    g_mounted = 0;
    return 0;
}
void usbfs2_exit(void) { ev("usbfs2_exit"); }

// ---- the system keyboard (5.4.0): g_osk is what it answers; OSK_OK types g_osk_text (NULL: accepts the text it was
// given). The last call's header and initial text are kept for the checks.
static int g_osk = OSK_OK, g_osk_calls;
static const char* g_osk_text;
int osk_text(const char* header, const char* guide, const char* initial, const char* ok, char* out, size_t n,
             uint32_t* rc) {
    (void)guide, (void)ok;
    g_osk_calls++;
    ev("osk %s [%s]", header, initial);
    *rc = g_osk == OSK_UNAVAILABLE ? 0x2a7cu : 0;
    if (n) out[0] = 0;
    if (g_osk != OSK_OK) return g_osk;
    snprintf(out, n, "%s", g_osk_text ? g_osk_text : initial);
    return OSK_OK;
}

// ---- scenarios
static int run(const char* name, int inject, const u64* script, int n, char* events, size_t evsz);
static void read_log(char* lg, size_t n) {
    FILE* lf = fopen("sdmc:/switch/usbtool/usbtool.log", "r");
    size_t k = lf ? fread(lg, 1, n - 1, lf) : 0;
    lg[k] = 0;
    if (lf) fclose(lf);
}
static int run(const char* name, int inject, const u64* script, int n, char* events, size_t evsz) {
    char evp[64];
    snprintf(evp, sizeof(evp), "events-%s.txt", name);
    unlink(evp);
    const pid_t pid = fork();
    if (pid == 0) {
        g_ev = fopen(evp, "w");
        g_inject = inject, g_script = script, g_nscript = n;
        const int dn = open("/dev/null", O_WRONLY);
        dup2(dn, 1);
        const int rc = app_main();
        ev("main returned %d", rc);
        fclose(g_ev);
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    FILE* f = fopen(evp, "r");
    size_t k = f ? fread(events, 1, evsz - 1, f) : 0;
    events[k] = 0;
    if (f) fclose(f);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int in_order(const char* s, const char* const* want, int n) {
    for (int i = 0; i < n; i++) {
        const char* p = strstr(s, want[i]);
        if (!p) return 0;
        s = p + strlen(want[i]);
    }
    return 1;
}

static void big_file(void) {
    FILE* f = fopen("sdmc:/Big/big.bin", "wb");
    for (int i = 0; i < (3 << 20); i++) fputc(i * 7 & 0xff, f);
    fclose(f);
}

typedef struct {
    uint64_t calls, last_bytes, max_bytes, cancel_at, cancel_after_files, after_cancel;
    double last_t, max_gap;
} Lat;
static double wall(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static int lat_cb(void* ctx, const CopyProgress* p) {
    Lat* l = ctx;
    const uint64_t b = p->copy_bytes + p->verify_bytes;
    const double t = wall();
    if (l->calls && b - l->last_bytes > l->max_bytes) l->max_bytes = b - l->last_bytes;
    if (l->calls && t - l->last_t > l->max_gap) l->max_gap = t - l->last_t;
    l->last_bytes = b, l->last_t = t;
    l->calls++;
    if ((l->cancel_at && l->calls >= l->cancel_at) ||
        (l->cancel_after_files && p->files_done >= l->cancel_after_files)) return l->after_cancel++, 1;
    return 0;
}
static void lat_log(void* c, const char* line) { (void)c, (void)line; }
static int preview(const char* work, const char* out);
static int latency(const char* work);
static void real_file_lat(const char* p, int mib) {
    FILE* f = fopen(p, "wb");
    if (!f) return;
    static char buf[1 << 20];
    for (int i = 0; i < (int)sizeof(buf); i++) buf[i] = (char)(i * 13);
    for (int i = 0; i < mib; i++) fwrite(buf, 1, sizeof(buf), f);
    fclose(f);
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const char* work = argc > 1 ? argv[1] : "build/host/ui";
    if (argc > 3 && !strcmp(argv[2], "--preview")) return preview(work, argv[3]);
    if (argc > 2 && !strcmp(argv[2], "--latency")) return latency(work);
    char cmd[1200];
    // 5.4.0: a fresh sandbox every run (a failed run used to leave folders that shifted the rows of the next one)
    snprintf(cmd, sizeof(cmd), "rm -rf '%s/sdmc:' '%s/ums0:' && mkdir -p '%s/sdmc:/Big' '%s/ums0:'", work, work, work, work);
    if (system(cmd) || chdir(work)) return 2;
    unlink("ums0:/Big/big.bin");    // a previous run's results (the scenarios below must create neither)
    unlink("ums0:/Big/big.bin.ucpart");
    unlink("sdmc:/switch/usbtool/usbtool.log");
    big_file();
    char e[8192];
    static const char* const seq[] = {"lock", "exit-request", "unmount (flush) ucpart=0", "usbfs2_exit", "unlock", "main returned 0"};
    // copy: X (copy "Big" to the USB pane), A (confirm); the exit request lands in the copy's progress()
    static const u64 sc[] = {HidNpadButton_X, 0, HOLD(HidNpadButton_A), ADV(2100)};    // 0: the card's pre-arm frame (5.3.1)
    int rc = run("copy", INJ_COPY, sc, 4, e, sizeof(e));
    CHECK(rc == 0 && in_order(e, seq, 6), "copy: exit sequence:\n%s", e);
    CHECK(access("ums0:/Big/big.bin.ucpart", F_OK) != 0 && access("ums0:/Big/big.bin", F_OK) != 0, "copy: cancelled, no partial file");
    FILE* lf = fopen("sdmc:/switch/usbtool/usbtool.log", "r");
    char lg[65536] = "";
    size_t k = lf ? fread(lg, 1, sizeof(lg) - 1, lf) : 0;
    lg[k] = 0;
    if (lf) fclose(lf);
    CHECK(strstr(lg, "copy cancelled") && strstr(lg, "removed partial file ums0:/Big/big.bin.ucpart"), "copy: logged cancel + removal");
    CHECK(strstr(lg, "sha256 self-test: hw ok, sw ok") && !strstr(lg, "copying disabled"), "the sha256 self-test logged, both ok");
    CHECK(strstr(lg, "Copy this item?") && strstr(lg, "to ums0:/") && strstr(lg, "0 files already there are skipped (never overwritten)"),
          "copy: the 4.x confirm lines still logged");
    CHECK(strstr(lg, "card: Copy Big to USB?\n") && strstr(lg, "card:   Into USB drive\n") &&
              strstr(lg, "card:   1 file \xc2\xb7 ") && strstr(lg, " 3.0 MB  (") && strstr(lg, "card: [A Copy] [B Back]") &&
              !strstr(lg, "card: ! "), "copy: the card names the item, its size, the destination, A = Copy:\n%.3000s", lg);
    CHECK(strstr(lg, "display: framebuffer 1280x720 RGB565 rc=0x00000000, font ok"), "copy: framebuffer + font up");
    printf("ui copy: exit request inside a copy -> cancel, .ucpart removed, loop left, flush + unmount, usbfs2_exit, "
           "appletUnlockExit, main returned 0\n");
    // delete: - (delete "Big" in the SD pane); the exit request lands while the confirm box waits
    static const u64 sd[] = {HidNpadButton_Minus};
    rc = run("delete", INJ_DELETE, sd, 1, e, sizeof(e));
    CHECK(rc == 0 && in_order(e, seq, 6), "delete: exit sequence:\n%s", e);
    CHECK(access("sdmc:/Big/big.bin", F_OK) == 0, "delete: nothing deleted");
    read_log(lg, sizeof(lg));
    {
        const char* c = strstr(lg, "card: Delete Big?\n");
        CHECK(c && strstr(c, "card:   1 file, 1 folder \xc2\xb7 3.0 MB\n") && strstr(c, "card:   From microSD\n") &&
                  strstr(c, "card: [Y Delete] [B Keep it]"), "delete: the card names the item, the counts, where, Y = Delete:\n%.3000s", lg);
    }
    printf("ui delete: exit request inside the delete confirm -> nothing deleted, loop left, flush + unmount, "
           "usbfs2_exit, appletUnlockExit, main returned 0\n");
    // idle control
    rc = run("idle", INJ_IDLE, NULL, 0, e, sizeof(e));
    CHECK(rc == 0 && in_order(e, seq, 6), "idle: exit sequence:\n%s", e);
    printf("ui idle: exit request in the main loop -> the same sequence\n");
    // move: ZL (move "Big" to the USB pane), A; the exit request lands in the move's progress()
    static const u64 sm[] = {HidNpadButton_ZL, 0, HOLD(HidNpadButton_A), ADV(2100)};
    unlink("sdmc:/switch/usbtool/usbtool.log");
    rc = run("move", INJ_COPY, sm, 4, e, sizeof(e));
    CHECK(rc == 0 && in_order(e, seq, 6), "move: exit sequence:\n%s", e);
    CHECK(access("sdmc:/Big/big.bin", F_OK) == 0 && access("ums0:/Big/big.bin.ucpart", F_OK) != 0 &&
              access("ums0:/Big/big.bin", F_OK) != 0, "move: cancelled: the source kept, no partial file, no copy");
    char lg2[65536];
    read_log(lg2, sizeof(lg2));
    CHECK(strstr(lg2, "move cancelled") && strstr(lg2, "removed partial file ums0:/Big/big.bin.ucpart") &&
              strstr(lg2, "0 source files deleted"), "move: logged cancel, removal, 0 sources deleted");
    printf("ui move: exit request inside a move -> cancel, .ucpart removed, the source file kept, flush + unmount, "
           "usbfs2_exit, appletUnlockExit, main returned 0\n");
    // movedone: ZL, A; the move completes; then the idle exit
    rmdir("ums0:/Big");
    unlink("sdmc:/switch/usbtool/usbtool.log");
    rc = run("movedone", INJ_MOVED, sm, 4, e, sizeof(e));
    CHECK(rc == 0 && in_order(e, seq, 6), "movedone: exit sequence:\n%s", e);
    struct stat st;
    CHECK(access("sdmc:/Big", F_OK) != 0 && stat("ums0:/Big/big.bin", &st) == 0 && st.st_size == (3 << 20),
          "movedone: the source file and its folder gone, the copy at the destination");
    read_log(lg2, sizeof(lg2));
    CHECK(strstr(lg2, "moved: source sdmc:/Big/big.bin deleted after its verified copy") &&
              strstr(lg2, "moved: emptied source folder sdmc:/Big removed"), "movedone: logged");
    printf("ui movedone: ZL + A moved sdmc:/Big (copied + verified, then the source file and its emptied folder "
           "deleted), then the exit sequence\n");
    // nosync: the drive rejects SYNCHRONIZE CACHE: the move confirm says copy only, nothing already there is deleted
    g_nosync = 1;
    mkdir("sdmc:/Big", 0755);
    big_file();
    unlink("sdmc:/switch/usbtool/usbtool.log");
    static const u64 sn[] = {HidNpadButton_ZL, 0, HidNpadButton_B};
    rc = run("nosync", INJ_IDLE, sn, 2, e, sizeof(e));
    CHECK(rc == 0 && in_order(e, seq, 6), "nosync: exit sequence:\n%s", e);
    read_log(lg2, sizeof(lg2));
    CHECK(strstr(lg2, "drive can't confirm writes: COPY only, originals kept") &&
              strstr(lg2, "already there: kept (drive can't confirm writes)") && !strstr(lg2, "-> source deleted") &&
              strstr(lg2, "move cancelled") && access("sdmc:/Big/big.bin", F_OK) == 0,
          "nosync: confirm lines 2 and 3 say copy only / kept:\n%.3000s", lg2);
    CHECK(strstr(lg2, "card: ! This drive can't confirm writes, so your originals stay on the microSD.") &&
              strstr(lg2, "card: [A Copy only] [Y Another microSD folder] [B Back]") && strstr(lg2, "card:   1 existing file skipped\n") &&
              !strstr(lg2, "count as moved") && !strstr(lg2, "Originals are deleted"),
          "nosync: the move card says copy only, originals kept:\n%.3000s", lg2);
    g_nosync = 0;
    printf("ui nosync: a drive without SYNCHRONIZE CACHE: the move confirm says \"COPY only, originals kept\" and \"already "
           "there: kept\" (no \"source deleted\"); B cancels, nothing changed\n");
    // hotswap: the drive is removed, then a new one is connected, while the main loop runs
    static u64 idle_script[700];
    g_hotswap = 1;
    unlink("sdmc:/switch/usbtool/usbtool.log");
    rc = run("hotswap", INJ_IDLE, idle_script, 700, e, sizeof(e));
    static const char* const hs[] = {"lock", "poll: drive removed", "poll: drive connected", "exit-request",
                                     "unmount (flush) ucpart=0", "usbfs2_exit", "unlock", "main returned 0"};
    CHECK(rc == 0 && in_order(e, hs, 8), "hotswap: sequence:\n%s", e);
    read_log(lg2, sizeof(lg2));
    const char* r1 = strstr(lg2, "USB drive removed");
    const char* r2 = strstr(lg2, "USB drive connected: HOST");
    CHECK(r1 && r2 && r1 < r2, "hotswap: removed, then connected, shown + logged:\n%.2000s", lg2);
    g_hotswap = 0;
    // startempty: no drive at start, one plugged in later
    g_hotswap = 2, g_mounted = 0, g_mounts = 0, g_polls = 0;
    unlink("sdmc:/switch/usbtool/usbtool.log");
    rc = run("startempty", INJ_IDLE, idle_script, 700, e, sizeof(e));
    static const char* const se[] = {"lock", "poll: drive connected", "exit-request", "usbfs2_exit", "unlock", "main returned 0"};
    CHECK(rc == 0 && in_order(e, se, 6), "startempty: sequence:\n%s", e);
    read_log(lg2, sizeof(lg2));
    const char* n1 = strstr(lg2, "USB: no drive. Plug one in now");
    const char* n2 = strstr(lg2, "USB drive connected: HOST");
    CHECK(n1 && n2 && n1 < n2, "startempty: 'no drive' then 'USB drive connected' shown + logged:\n%.2000s", lg2);
    g_hotswap = 0, g_mounted = 1, g_mounts = 1;
    printf("ui startempty: started with no drive (\"USB: no drive. Plug one in now\"), a drive plugged in later: \"USB "
           "drive connected: HOST\"\n");
    printf("ui hotswap: usbfs2_poll() reports removal, then a new drive: \"USB drive removed\" then \"USB drive "
           "connected: HOST\" noted, USB pane reloaded, then the exit sequence\n");
    // movecard: a move with a SYNC-capable drive: the card says each original is deleted only after its check
    {
        static const u64 sv[] = {HidNpadButton_ZL, 0, HidNpadButton_B};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        unlink("ums0:/Big/big.bin");    // (movedone left its copy there)
        rmdir("ums0:/Big");
        rc = run("movecard", INJ_IDLE, sv, 2, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, seq, 6) && strstr(lg2, "card: Move Big to USB?\n") &&
                  strstr(lg2, "card:   Originals are deleted once their copies check out.") &&
                  strstr(lg2, "card:   1 file \xc2\xb7 1 folder \xc2\xb7 3.0 MB  (") && strstr(lg2, "card: [A Move] [Y Another microSD folder] [B Back]") && !strstr(lg2, "card: ! ") && strstr(lg2, "move cancelled") &&
                  access("sdmc:/Big/big.bin", F_OK) == 0, "movecard:\n%.3000s", lg2);
        printf("ui movecard: ZL: \"Move Big to USB?\", \"1 file \u00b7 1 folder \u00b7 3.0 MB\", originals deleted once their copies check out; "
               "B cancels, nothing changed\n");
    }
    // tapcancel: X, A, then a tap on the progress card's Cancel: the copy stops at once (no file at the destination)
    {
        static u64 tc[60] = {HidNpadButton_X, 0, HOLD(HidNpadButton_A), ADV(2100), 0, 0, T_CARD(HidNpadButton_B), 0, T_UP};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        unlink("ums0:/Big/big.bin");
        rmdir("ums0:/Big");
        rc = run("tapcancel", INJ_IDLE, tc, 60, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, seq, 6) && strstr(e, "touch card 0x2 at") && strstr(lg2, "copy cancelled: 0 files done") &&
                  access("ums0:/Big/big.bin", F_OK) != 0 && access("ums0:/Big/big.bin.ucpart", F_OK) != 0 &&
                  access("sdmc:/Big/big.bin", F_OK) == 0, "tapcancel: a tap on Cancel stops the copy:\n%s\n%.3000s", e, lg2);
        rmdir("ums0:/Big");
        printf("ui tapcancel: a tap on the progress card's Cancel: copy cancelled, the partial file removed, nothing at "
               "the destination\n");
    }
    // deletea: - then A: A is not Y, nothing is deleted
    {
        static const u64 sa[] = {HidNpadButton_Minus, 0, HidNpadButton_A};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("deletea", INJ_IDLE, sa, 3, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, seq, 6) && access("sdmc:/Big/big.bin", F_OK) == 0 && strstr(lg2, "delete cancelled") &&
                  !strstr(lg2, "deleted 1 files"), "deletea: A never deletes:\n%s\n%.2000s", e, lg2);
        printf("ui deletea: - then A: the card opens on \"Keep it\", so A keeps it; nothing deleted\n");
    }
    // deletetap: - then a tap on the card's body (nothing), a tap outside the card (= B): nothing is deleted
    {
        // 5.3.0: then Y held 2.1 s: the card must be gone (the tap outside left it at once), so Y is the main view's
        // "new folder" card (5.4.0: A on its highlighted New folder), never the delete
        static const u64 st2[] = {HidNpadButton_Minus, T_DOWN(640, 360), 0, T_UP, 0, 0, T_DOWN(30, 700), 0, T_UP, 0,
                                  HOLD(HidNpadButton_Y), ADV(2100), RELEASE(HidNpadButton_Y), 0, HidNpadButton_A, 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("deletetap", INJ_IDLE, st2, 16, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        const char* c = strstr(lg2, "card: Delete");
        const char* k = strstr(lg2, "delete cancelled");
        const char* nf = strstr(lg2, "created sdmc:/New folder");
        CHECK(rc == 0 && in_order(e, seq, 6) && access("sdmc:/Big/big.bin", F_OK) == 0 && c && k && nf && c < k && k < nf &&
                  !strstr(lg2, "deleted 1 files"), "deletetap: taps on the card body / outside cancel:\n%s\n%.2000s", e, lg2);
        rmdir("sdmc:/New folder");
        printf("ui deletetap: - then a tap on the card body (ignored) and one outside the card (= B, at once: a held Y "
               "afterwards makes a new folder): nothing deleted\n");
    }
    // touch: tap row 1 (select "switch"), tap row 0 (select "Big"), tap it again (open), the footer's X (copy card for
    // big.bin), the card's B (cancel), the USB pane, the footer's Y (new folder on the USB drive)
    {
        static const u64 tt[] = {T_DOWN(300, 248), 0, T_UP, 0, HidNpadButton_X, 0, HidNpadButton_B, 0,
                                 T_DOWN(300, 208), 0, T_UP, 0, T_DOWN(300, 208), 0, T_UP, 0,
                                 T_FOOT(HidNpadButton_X), 0, T_UP, 0, 0, T_CARD(HidNpadButton_B), 0, T_UP, 0,
                                 T_DOWN(900, 400), 0, T_UP, 0, T_FOOT(HidNpadButton_Y), 0, T_UP, 0, 0,
                                 T_CARD(HidNpadButton_Y), 0, T_UP, 0, 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rmdir("ums0:/New folder");
        rc = run("touch", INJ_IDLE, tt, (int)(sizeof(tt) / sizeof(tt[0])), e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        const char* c0 = strstr(lg2, "card: Copy switch to USB?\n");    // the first tap only selected
        const char* c = strstr(lg2, "card: Copy big.bin to USB?\n");
        const char* k = c ? strstr(c, "copy cancelled") : NULL;
        const char* m = strstr(lg2, "created ums0:/New folder");
        CHECK(rc == 0 && in_order(e, seq, 6) && c0 && c && c0 < c && k && m && k < m && access("ums0:/New folder", F_OK) == 0 &&
                  !strstr(e, "not found") && strstr(lg2, "touch: first touch at 300,248"),
              "touch: select, open, X, B, pane, Y:\n%s\n%.3000s", e, lg2);
        rmdir("ums0:/New folder");
        printf("ui touch: tap row 2 = select it (X: the copy card for \"switch\", B), tap row 1, tap again = open (sdmc:/Big), footer X = the copy card for big.bin, its B = "
               "cancel, tap the USB pane, footer Y, the card's New folder = \"created ums0:/New folder\"\n");
    }
    // 5.4.0: new folder / rename. The SD pane opens on "Big" (row 0); "switch" holds USB Tool's own folder (protected).
    {
        static const u64 sn1[] = {HidNpadButton_Y, 0, HidNpadButton_A, 0, 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        g_osk_text = "Photos 2026";
        rc = run("mkdirnamed", INJ_IDLE, sn1, 5, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, seq, 6) && strstr(e, "osk New folder [New folder]") &&
                  strstr(lg2, "card: New folder or rename\n") && strstr(lg2, "card:   New folder in microSD\n") &&
                  strstr(lg2, "card:   Rename Big\n") && strstr(lg2, "card: [Y New folder] [X Rename] [B Cancel]") &&
                  strstr(lg2, "created sdmc:/Photos 2026") && access("sdmc:/Photos 2026", F_OK) == 0,
              "mkdirnamed: Y, Y, typed name:\n%s\n%.3000s", e, lg2);
        // the suggestion moves on when "New folder" is taken
        mkdir("sdmc:/New folder", 0755);
        g_osk_text = NULL;
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("mkdirsuggest", INJ_IDLE, sn1, 5, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(e, "osk New folder [New folder (2)]") && access("sdmc:/New folder (2)", F_OK) == 0,
              "mkdirsuggest: the next free name:\n%s\n%.3000s", e, lg2);
        // a name that is already there, and one FAT can't hold: an error card, nothing made
        static const u64 sn2[] = {HidNpadButton_Y, 0, HidNpadButton_A, 0, HidNpadButton_A, 0, 0};
        g_osk_text = "Photos 2026";
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("mkdirexists", INJ_IDLE, sn2, 7, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "new folder refused: Photos 2026 already exists as a folder") &&
                  strstr(lg2, "card: Can't make that folder\n") &&
                  strstr(lg2, "card:   Something with that name is already in this folder.\n"),
              "mkdirexists:\n%s\n%.3000s", e, lg2);
        g_osk_text = "a:b";
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("mkdirbadname", INJ_IDLE, sn2, 7, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "new folder refused: \"a:b\": name not valid") &&
                  strstr(lg2, "card:   Names can't use") && access("sdmc:/a:b", F_OK) != 0,
              "mkdirbadname:\n%s\n%.3000s", e, lg2);
        g_osk_text = "x.ucpart";
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("mkdirpart", INJ_IDLE, sn2, 7, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "new folder refused: \"x.ucpart\": name not valid") && access("sdmc:/x.ucpart", F_OK) != 0,
              "mkdirpart: a .ucpart name is refused:\n%s\n%.3000s", e, lg2);
        // the keyboard closed: nothing made; the keyboard can't open: the suggested name, as before 5.4.0
        g_osk = OSK_CANCELLED;
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("mkdircancel", INJ_IDLE, sn1, 5, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "new folder: keyboard closed, nothing made") && access("sdmc:/New folder (3)", F_OK) != 0 &&
                  !strstr(lg2, "created "), "mkdircancel:\n%s\n%.3000s", e, lg2);
        g_osk = OSK_UNAVAILABLE;
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("mkdirnokbd", INJ_IDLE, sn1, 5, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "new folder: keyboard unavailable (rc=0x00002a7c)") &&
                  strstr(lg2, "created sdmc:/New folder (3)") && access("sdmc:/New folder (3)", F_OK) == 0,
              "mkdirnokbd: the fallback name:\n%s\n%.3000s", e, lg2);
        g_osk = OSK_OK, g_osk_text = NULL;
        rmdir("sdmc:/New folder"), rmdir("sdmc:/New folder (2)"), rmdir("sdmc:/New folder (3)");
        printf("ui mkdirnamed: Y opens \"New folder or rename\", Y again types a name (\"New folder\", then \"New folder (2)\" "
               "suggested); an existing name, \"a:b\" and \"x.ucpart\" are refused on an error card; keyboard closed = nothing; "
               "no keyboard = the suggested name\n");
    }
    {
        // rename Big -> "Big 2" and back, both from the card's X; then onto "Photos 2026" (taken) and to "a?b" (refused)
        static const u64 sr[] = {HidNpadButton_Y, 0, HidNpadButton_AnyLeft, 0, HidNpadButton_A, 0, HidNpadButton_A, 0, 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        g_osk_text = "Big 2";
        rc = run("rename", INJ_IDLE, sr, 9, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, seq, 6) && strstr(e, "osk Rename [Big]") && strstr(lg2, "renamed sdmc:/Big -> sdmc:/Big 2") &&
                  access("sdmc:/Big 2/big.bin", F_OK) == 0 && access("sdmc:/Big", F_OK) != 0,
              "rename: Big -> Big 2:\n%s\n%.3000s", e, lg2);
        // "Big 2" sorts after "Big"'s place: the pane still opens on row 0 ("Big 2")
        g_osk_text = "big";    // back, in another letter case: not refused as "already there"
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("renamecase", INJ_IDLE, sr, 9, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "renamed sdmc:/Big 2 -> sdmc:/big") && access("sdmc:/big/big.bin", F_OK) == 0,
              "renamecase:\n%s\n%.3000s", e, lg2);
        g_osk_text = "Big";
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("renameback", INJ_IDLE, sr, 9, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "renamed sdmc:/big -> sdmc:/Big") && access("sdmc:/Big/big.bin", F_OK) == 0,
              "renameback:\n%s\n%.3000s", e, lg2);
        g_osk_text = "Photos 2026";
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("renameexists", INJ_IDLE, sr, 9, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "rename refused: Photos 2026 already exists as a folder") &&
                  strstr(lg2, "card: Can't rename that\n") && access("sdmc:/Big/big.bin", F_OK) == 0,
              "renameexists:\n%s\n%.3000s", e, lg2);
        g_osk_text = "a?b";
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("renamebad", INJ_IDLE, sr, 9, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "rename refused: \"a?b\": name not valid") && access("sdmc:/Big/big.bin", F_OK) == 0,
              "renamebad:\n%s\n%.3000s", e, lg2);
        // the keyboard closed: nothing renamed; no keyboard: a card says so, nothing renamed
        g_osk = OSK_CANCELLED;
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("renamecancel", INJ_IDLE, sr, 9, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "rename: keyboard closed, nothing renamed") && access("sdmc:/Big/big.bin", F_OK) == 0,
              "renamecancel:\n%s\n%.3000s", e, lg2);
        g_osk = OSK_UNAVAILABLE;
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("renamenokbd", INJ_IDLE, sr, 9, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "rename: keyboard unavailable (rc=0x00002a7c)") &&
                  strstr(lg2, "card: The keyboard didn't open\n") && access("sdmc:/Big/big.bin", F_OK) == 0,
              "renamenokbd:\n%s\n%.3000s", e, lg2);
        g_osk = OSK_OK;
        // "switch" holds USB Tool's own folder: no Rename on the card, X does nothing there
        static const u64 sp[] = {HidNpadButton_AnyDown, 0, HidNpadButton_AnyDown, 0, HidNpadButton_Y, 0, HidNpadButton_AnyLeft, 0, HidNpadButton_B, 0, 0};
        g_osk_calls = 0;
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("renameprotected", INJ_IDLE, sp, 11, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "card: New folder\n") && strstr(lg2, "card: [Y New folder] [B Cancel]") &&
                  !strstr(lg2, "Rename switch") && !strstr(e, "osk ") && access("sdmc:/switch/usbtool", F_OK) == 0,
              "renameprotected:\n%s\n%.3000s", e, lg2);
        g_osk_text = NULL;
        rmdir("sdmc:/Photos 2026");
        printf("ui rename: Y then X renames the highlighted entry (Big -> \"Big 2\" -> \"big\" -> \"Big\"); a taken name and "
               "\"a?b\" are refused; keyboard closed / missing = nothing renamed; \"switch\" (holds USB Tool) gets no Rename\n");
    }
    // 5.4.0: move within a drive. ZL's card: hold A = to the other pane, Y = another folder on this drive; then browse,
    // ZL = the put card. SD root: Big (holds big.bin), Dest, switch.
    {
        mkdir("sdmc:/Dest", 0755);
        const u64 ZL = HidNpadButton_ZL, D = HidNpadButton_AnyDown, U = HidNpadButton_AnyUp;
        // ZL, Y = pick a folder; Down, A = open Dest; ZL = the put card; ZL = put here
        // (5.4.0 cards: the D-pad moves the highlight, A presses it)
        const u64 LF = HidNpadButton_AnyLeft, A = HidNpadButton_A;
        static u64 sm[15];
        const u64 sm0[] = {ZL, 0, LF, 0, A, 0, D, 0, A, 0, ZL, 0, A, 0, 0};
        memcpy(sm, sm0, sizeof(sm0));
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("movein", INJ_IDLE, sm, 15, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, seq, 6) && strstr(lg2, "card: Move Big to USB?\n") &&
                  strstr(lg2, "card: [A Move] [Y Another microSD folder] [B Back]") &&
                  strstr(lg2, "move within the drive: 1 item(s) picked, first sdmc:/Big") && !strstr(lg2, "move cancelled") &&
                  strstr(lg2, "card: Moving Big\n") && strstr(lg2, "card:   Into microSD") &&
                  strstr(lg2, "card: [ZL Put here] [Y Stop moving] [B Back]") &&
                  strstr(lg2, "move within the drive: 1 item(s) -> sdmc:/Dest") && access("sdmc:/Dest/Big/big.bin", F_OK) == 0 &&
                  access("sdmc:/Big", F_OK) != 0 && access("ums0:/Big", F_OK) != 0,
              "movein: Big -> Dest:\n%s\n%.4000s", e, lg2);
        rename("sdmc:/Dest/Big", "sdmc:/Big");
        // put into the folder it is already in: refused on a card, still moving; then ZL, Y = stop moving
        static u64 ss[19];
        const u64 ss0[] = {ZL, 0, LF, 0, A, 0, ZL, 0, A, 0, A, 0, ZL, 0, LF, 0, A, 0, 0};
        memcpy(ss, ss0, sizeof(ss0));
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("movesame", INJ_IDLE, ss, 19, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        const char* r1 = strstr(lg2, "card: Can't move that here\n");
        const char* r2 = r1 ? strstr(r1, "card: Moving Big\n") : NULL;
        CHECK(rc == 0 && strstr(lg2, "0 of 1 moved, then: Big is already in that folder") && r1 && r2 &&
                  strstr(lg2, "move within the drive: stopped (Stop moving), nothing moved") && access("sdmc:/Big/big.bin", F_OK) == 0,
              "movesame: same folder refused, then stopped:\n%s\n%.4000s", e, lg2);
        // into itself: ZL, Y on Big, A = open Big, ZL, ZL
        static u64 si[15];
        const u64 si0[] = {ZL, 0, LF, 0, A, 0, A, 0, ZL, 0, A, 0, A, 0, 0};
        memcpy(si, si0, sizeof(si0));
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("moveinto", INJ_IDLE, si, 15, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "can't go inside itself") && strstr(lg2, "card: Can't move that here\n") &&
                  access("sdmc:/Big/big.bin", F_OK) == 0, "moveinto:\n%s\n%.4000s", e, lg2);
        // the other drive while moving: the put card has no Put here; B = back, still moving
        static u64 so[13];
        const u64 so0[] = {ZL, 0, LF, 0, A, 0, HidNpadButton_AnyRight, 0, ZL, 0, HidNpadButton_B, 0, 0};
        memcpy(so, so0, sizeof(so0));
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("moveother", INJ_IDLE, so, 13, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "card:   Big is on the microSD. Open a folder there to put it.") &&
                  strstr(lg2, "card: [Y Stop moving] [B Back]") && !strstr(lg2, "move within the drive: 1 item(s) ->") && access("ums0:/Big", F_OK) != 0 &&
                  access("sdmc:/Big/big.bin", F_OK) == 0, "moveother:\n%s\n%.4000s", e, lg2);
        // two selected items (ZR on the folder Big and on the file note.txt): rows Big, Dest, switch, note.txt
        FILE* f = fopen("sdmc:/note.txt", "wb");
        if (f) fputs("hi", f), fclose(f);
        static u64 sk[27];
        const u64 sk0[] = {HidNpadButton_ZR, 0, D, 0, D, 0, D, 0, HidNpadButton_ZR, 0, ZL, 0, LF, 0, A, 0, U, 0, U, 0,
                           A, 0, ZL, 0, A, 0, 0};
        memcpy(sk, sk0, sizeof(sk0));
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("movemarked", INJ_IDLE, sk, 27, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "card: Move 2 items to USB?\n") && strstr(lg2, "card: Moving 2 items\n") &&
                  strstr(lg2, "move within the drive: 2 item(s) -> sdmc:/Dest") && access("sdmc:/Dest/Big/big.bin", F_OK) == 0 &&
                  access("sdmc:/Dest/note.txt", F_OK) == 0 && access("sdmc:/note.txt", F_OK) != 0,
              "movemarked: Big + note.txt -> Dest:\n%s\n%.4000s", e, lg2);
        rename("sdmc:/Dest/Big", "sdmc:/Big"), unlink("sdmc:/Dest/note.txt");
        // no USB drive: ZL's card offers only another folder on the microSD
        g_mounted = 0, g_mounts = 0;
        static u64 sy[13];
        const u64 sy0[] = {ZL, 0, A, 0, D, 0, A, 0, ZL, 0, A, 0, 0};    // the card offers only "Pick another folder"
        memcpy(sy, sy0, sizeof(sy0));
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("moveonly", INJ_IDLE, sy, 13, e, sizeof(e));
        g_mounted = 1, g_mounts = 1;
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && strstr(lg2, "card: Move Big?\n") && strstr(lg2, "card:   No USB drive to move it to.") &&
                  strstr(lg2, "card: [Y Pick another folder] [B Cancel]") &&
                  strstr(lg2, "move within the drive: 1 item(s) -> sdmc:/Dest") && access("sdmc:/Dest/Big/big.bin", F_OK) == 0,
              "moveonly: no drive, moved within the SD:\n%s\n%.4000s", e, lg2);
        rename("sdmc:/Dest/Big", "sdmc:/Big"), rmdir("sdmc:/Dest");
        // "switch" holds USB Tool: ZL's card has no "Another microSD folder"
        static u64 sw[7];
        const u64 sw0[] = {D, 0, ZL, 0, HidNpadButton_B, 0, 0};
        memcpy(sw, sw0, sizeof(sw0));
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("moveprotected", INJ_IDLE, sw, 7, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && !strstr(lg2, "Another microSD folder") && !strstr(lg2, "item(s) picked"),
              "moveprotected:\n%s\n%.4000s", e, lg2);
        printf("ui move: ZL, Left, A (\"Another microSD folder\") picks Big; open Dest, ZL, A puts it there (a rename); same folder and "
               "into itself refused (still moving), Stop moving stops; on the other drive the put card has no Put here; a folder and a file (ZR) move "
               "together; no drive: only another folder offered; \"switch\" not offered\n");
    }
    // nofb (5.0.1): no picture: X + A, ZL + A and - + Y are refused (their cards could not be seen); nothing changes
    {
        static const u64 sf[] = {HidNpadButton_X, HidNpadButton_A, HidNpadButton_B, HidNpadButton_ZL, HidNpadButton_A,
                                 HidNpadButton_B, HidNpadButton_Minus, HidNpadButton_Y};
        g_nofb = 1;
        unlink("sdmc:/switch/usbtool/usbtool.log");
        unlink("ums0:/Big/big.bin");
        rmdir("ums0:/Big");
        rc = run("nofb", INJ_IDLE, sf, 8, e, sizeof(e));
        g_nofb = 0;
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, seq, 6) && strstr(lg2, "display: framebuffer 1280x720 RGB565 rc=0x00001234 (no picture)") &&
                  strstr(lg2, "copy refused: no picture (framebuffer rc=0x00001234)") &&
                  strstr(lg2, "move refused: no picture (framebuffer rc=0x00001234)") &&
                  strstr(lg2, "delete refused: no picture (framebuffer rc=0x00001234)") && !strstr(lg2, "card: ") &&
                  strstr(lg2, "new folder / rename refused: no picture (framebuffer rc=0x00001234)") &&
                  access("sdmc:/Big/big.bin", F_OK) == 0 && access("ums0:/Big", F_OK) != 0,
              "nofb: copy, move and delete refused without a picture:\n%s\n%.3000s", e, lg2);
        printf("ui nofb: framebufferCreate failed: X + A, ZL + A, - + Y and (5.4.0) the Y card all refused (\"no picture\"), no card, nothing changed\n");
    }
    // deletey: -, Right (the highlight from "Keep it" to Delete), A held (the last case: it deletes sdmc:/Big)
    {
        static const u64 sy[] = {HidNpadButton_Minus, 0, HidNpadButton_AnyRight, 0, HOLD(HidNpadButton_A), ADV(2100),
                                 RELEASE(HidNpadButton_A), 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("deletey", INJ_IDLE, sy, 8, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, seq, 6) && access("sdmc:/Big", F_OK) != 0 && strstr(lg2, "deleted 1 files and 1 folders"),
              "deletey: Right, A held deletes:\n%s\n%.2000s", e, lg2);
        printf("ui deletey: -, Right to Delete, A held 2 s: sdmc:/Big deleted (1 file, 1 folder)\n");
        mkdir("sdmc:/Big", 0755);
        big_file();
    }
    // ---- 5.3.0: hold to confirm (HOLD_NS 2.0 s; the ring is ui_last_card_ring(); TICKSTEP(0): only ADV moves the clock)
    static const char* const qseq[] = {"lock", "exit-request", "usbfs2_exit", "unlock", "main returned 0"};
    unlink("ums0:/Big/big.bin");
    rmdir("ums0:/Big");
    {    // holdshort: a tap on A (no hold) does nothing
        static const u64 h1[] = {HidNpadButton_X, 0, HidNpadButton_A, 0, 0, 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("holdshort", INJ_IDLE, h1, 6, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, qseq, 5) && strstr(lg2, "copy cancelled") && !strstr(lg2, "copied + verified") &&
                  access("ums0:/Big/big.bin", F_OK) != 0, "holdshort: a tap never confirms:\n%s\n%.2000s", e, lg2);
        printf("ui holdshort: X, a tap on A: nothing copied (the card only answers a held A)\n");
    }
    {    // holdring: the ring vs time, the retreat after an early release, resume from where it was, completion at 1.0
        static const u64 h2[] = {TICKSTEP(0), HidNpadButton_X, 0, HOLD(HidNpadButton_A), ADV(500), PROBE_RING, ADV(500), PROBE_RING,
                                 RELEASE(HidNpadButton_A), ADV(100), PROBE_RING, ADV(100), PROBE_RING, ADV(100), PROBE_RING,
                                 ADV(100), PROBE_RING, HOLD(HidNpadButton_A), ADV(900), PROBE_RING, RELEASE(HidNpadButton_A),
                                 ADV(150), PROBE_RING, HOLD(HidNpadButton_A), ADV(500), PROBE_RING, ADV(900), PROBE_RING,
                                 ADV(100), 0, 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("holdring", INJ_IDLE, h2, (int)(sizeof(h2) / sizeof(h2[0])), e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        // 0.5 s -> 0.25 (90 deg), 1.0 s -> 0.5 (180 deg); released: 0.370, 0.130, 0, 0 (smoothstep over 0.3 s);
        // held 0.9 s from 0 -> 0.45 (no completion); released 0.15 s -> 0.225; held 0.5 s more -> 0.475, 0.9 s more -> 0.925,
        // 0.1 s more -> 0.975 -> ... (completion at 1.0 only)
        static const double want[] = {0.25, 0.5, 0.370, 0.130, 0, 0, 0.45, 0.225, 0.475, 0.925};
        const char* q = e;
        int ok = 1;
        double got[10] = {0};
        for (int i = 0; i < 10; i++) {
            q = q ? strstr(q, "ring ") : NULL;
            if (!q || sscanf(q, "ring %lf", &got[i]) != 1 || got[i] < want[i] - 0.006 || got[i] > want[i] + 0.006) ok = 0;
            if (q) q += 5;
        }
        CHECK(rc == 0 && ok && in_order(e, qseq, 5) && got[2] > got[3] && got[3] > got[4] && strstr(lg2, "copy cancelled") &&
                  !strstr(lg2, "copied + verified"), "holdring: ring %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f:\n%s",
              got[0], got[1], got[2], got[3], got[4], got[5], got[6], got[7], got[8], got[9], e);
        printf("ui holdring: A held 0.5 s = ring 0.25 (90 deg), 1.0 s = 0.5; let go: 0.37, 0.13, 0 within 0.3 s; held 0.9 s "
               "= 0.45 and released early: nothing; resumed from 0.225 to 0.925: still nothing\n");
    }
    {    // holdfull: from empty, 1.99 s held = no action yet; 2.0 s = the copy runs
        static u64 h3[40] = {TICKSTEP(0), HidNpadButton_X, 0, HOLD(HidNpadButton_A), ADV(1990), PROBE_RING, ADV(10)};    // + 33 polls
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("holdfull", INJ_IDLE, h3, 40, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        double r = 0;
        const char* q = strstr(e, "ring ");
        CHECK(rc == 0 && q && sscanf(q, "ring %lf", &r) == 1 && r > 0.99 && r < 1 && strstr(lg2, "copied + verified 1 files") &&
                  access("ums0:/Big/big.bin", F_OK) == 0, "holdfull: 2.0 s held copies:\n%s\n%.2000s", e, lg2);
        unlink("ums0:/Big/big.bin");
        rmdir("ums0:/Big");
        printf("ui holdfull: A held 1.99 s: ring %.3f, nothing yet; 2.00 s: copied + verified\n", r);
    }
    {    // planhold (5.3.1): A pressed while the plan ran (consumed by the card's pre-arm update) and held 3 s: never
         // counts; released, then a fresh 2 s hold copies
        static u64 h9[48] = {TICKSTEP(0), HidNpadButton_X, HOLD(HidNpadButton_A), ADV(3000), PROBE_RING, ADV(500), PROBE_RING,
                             RELEASE(HidNpadButton_A), 0, HOLD(HidNpadButton_A), ADV(1000), PROBE_RING, ADV(1000)};    // + polls
        unlink("sdmc:/switch/usbtool/usbtool.log");
        unlink("ums0:/Big/big.bin");
        rmdir("ums0:/Big");
        rc = run("planhold", INJ_IDLE, h9, 48, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        const char* z1 = strstr(e, "ring 0.000");
        const char* z2 = z1 ? strstr(z1 + 10, "ring 0.000") : NULL;
        const char* half = z2 ? strstr(z2, "ring 0.500") : NULL;
        CHECK(rc == 0 && in_order(e, qseq, 5) && z1 && z2 && half && strstr(lg2, "copied + verified 1 files") &&
                  access("ums0:/Big/big.bin", F_OK) == 0, "planhold:\n%s\n%.2000s", e, lg2);
        unlink("ums0:/Big/big.bin");
        rmdir("ums0:/Big");
        printf("ui planhold: A down while the plan ran, held 3.5 s: ring 0, nothing; released and held again 2 s (ring 0.5 "
               "at 1 s): copied\n");
    }
    {    // prehold: A already down when the card opens (it opened sdmc:/Big): held 2.5 s, nothing; never armed
        static const u64 h4[] = {TICKSTEP(0), HOLD(HidNpadButton_A), HidNpadButton_X, 0, PROBE_RING, ADV(2500), PROBE_RING,
                                 ADV(500), PROBE_RING, RELEASE(HidNpadButton_A), 0, 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("prehold", INJ_IDLE, h4, 12, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        int zeros = 0;
        for (const char* q = e; (q = strstr(q, "ring 0.000")); q += 10) zeros++;
        CHECK(rc == 0 && in_order(e, qseq, 5) && zeros == 3 && !strstr(lg2, "copied + verified") &&
                  strstr(lg2, "card: Copy big.bin to USB?") && access("ums0:/Big/big.bin", F_OK) != 0,
              "prehold: a button held before the card never confirms:\n%s\n%.2000s", e, lg2);
        printf("ui prehold: A held from before the card (it opened the folder), 3 s more: ring 0, nothing copied\n");
    }
    {    // wrongbutton (5.4.0): Delete highlighted, then Y (the old key) held 2.5 s: never deletes; B leaves
        static const u64 h5[] = {TICKSTEP(0), HidNpadButton_Minus, 0, HidNpadButton_AnyRight, 0, HOLD(HidNpadButton_Y),
                                 ADV(2500), PROBE_RING, RELEASE(HidNpadButton_Y), 0, HidNpadButton_B, 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("wrongbutton", INJ_IDLE, h5, 12, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, qseq, 5) && strstr(e, "ring 0.000") && access("sdmc:/Big/big.bin", F_OK) == 0 &&
                  strstr(lg2, "delete cancelled"), "wrongbutton: Y held on the delete card:\n%s\n%.2000s", e, lg2);
        printf("ui wrongbutton: Delete highlighted, Y held 2.5 s: ring 0, nothing deleted (only a held A)\n");
    }
    {    // touchslide: a finger on Delete for 1 s (ring 0.5), slides off (ring runs back), back on: disarmed until lifted
        static const u64 h6[] = {TICKSTEP(0), HidNpadButton_Minus, 0, T_CARD(HidNpadButton_Y), ADV(1000), PROBE_RING,
                                 T_DOWN(30, 700), ADV(400), PROBE_RING, T_CARD(HidNpadButton_Y), ADV(2500), PROBE_RING, T_UP, 0, 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("touchslide", INJ_IDLE, h6, 15, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        const char* r1 = strstr(e, "ring 0.500");
        CHECK(rc == 0 && in_order(e, qseq, 5) && r1 && strstr(r1, "ring 0.000") && access("sdmc:/Big/big.bin", F_OK) == 0 &&
                  strstr(lg2, "delete cancelled"), "touchslide:\n%s\n%.2000s", e, lg2);
        printf("ui touchslide: finger on Delete 1 s (ring 0.5), slid off (ring back to 0), back on 2.5 s: nothing deleted\n");
    }
    {    // touchhold: a finger held on Delete for 2 s deletes
        static const u64 h7[] = {TICKSTEP(0), HidNpadButton_Minus, 0, T_CARD(HidNpadButton_Y), ADV(1000), PROBE_RING, ADV(1000),
                                 T_UP, 0, 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("touchhold", INJ_IDLE, h7, 10, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, qseq, 5) && strstr(e, "ring 0.500") && access("sdmc:/Big", F_OK) != 0 &&
                  strstr(lg2, "deleted 1 files and 1 folders"), "touchhold:\n%s\n%.2000s", e, lg2);
        mkdir("sdmc:/Big", 0755);
        big_file();
        printf("ui touchhold: finger held on Delete 2 s (ring 0.5 at 1 s): sdmc:/Big deleted\n");
    }
    // ---- 5.3.0: Stop shows on the very next poll
    {
        static const u64 h8[] = {HidNpadButton_X, 0, HOLD(HidNpadButton_A), ADV(2100), RELEASE(HidNpadButton_A), HidNpadButton_B,
                                 PROBE_PROG, 0};
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("stopfeedback", INJ_IDLE, h8, 8, e, sizeof(e));
        read_log(lg2, sizeof(lg2));
        CHECK(rc == 0 && in_order(e, qseq, 5) && strstr(e, "prog 1") && strstr(lg2, "copy cancelled: 0 files done") &&
                  access("ums0:/Big/big.bin", F_OK) != 0, "stopfeedback:\n%s\n%.2000s", e, lg2);
        rmdir("ums0:/Big");
        printf("ui stopfeedback: B in the first polls of a copy: the frame drawn at that poll is \"Stopping\"; copy cancelled\n");
    }
    {    // The existing Stop works during verification in both directions of ownership (copy and move).
        for (int move = 0; move <= 1; ++move) {
            const u64 script[] = {TICKSTEP(60), move ? HidNpadButton_ZL : HidNpadButton_X, 0, HOLD(HidNpadButton_A),
                                  ADV(2100), RELEASE(HidNpadButton_A)};
            unlink("sdmc:/switch/usbtool/usbtool.log");
            rc = run(move ? "verifystopmove" : "verifystopcopy", INJ_VERIFY_STOP, script, (int)(sizeof(script) / sizeof(script[0])), e, sizeof(e));
            read_log(lg2, sizeof(lg2));
            CHECK(rc == 0 && strstr(e, "injected B during verify") &&
                      strstr(lg2, move ? "move cancelled: 0 files done" : "copy cancelled: 0 files done") &&
                      access("sdmc:/Big/big.bin", F_OK) == 0 && access("ums0:/Big/big.bin", F_OK) != 0 &&
                      access("ums0:/Big/big.bin.ucpart", F_OK) != 0, "verifystop: \n%s\n%.2500s", e, lg2);
            rmdir("ums0:/Big");
        }
        printf("ui verifystop: existing B cancels during verification, keeps the source and publishes nothing\n");
    }
    {    // Y hold is per-file, optional and COPY-only. B still wins.
        static const int mode[] = {INJ_SKIP_WRITE, INJ_SKIP_VERIFY, INJ_SKIP_TAP, INJ_SKIP_STOP, INJ_SKIP_WRITE, INJ_SKIP_WRITE,
                                   INJ_SKIP_AT_RENAME_B, INJ_SKIP_AT_RENAME_HOME};
        static const char* const names[] = {"skipwrite", "skipverify", "skiptap", "skipthenstop", "skipmove", "skiponefile",
                                             "lateb", "latehome"};
        for (int i = 0; i < 8; ++i) {
            const u64 script[] = {TICKSTEP(60), i == 4 ? HidNpadButton_ZL : HidNpadButton_X, 0,
                                  HOLD(HidNpadButton_A), ADV(2100), RELEASE(HidNpadButton_A)};
            if (mkdir("sdmc:/Big", 0755) && errno != EEXIST) return 2;
            FILE* f = fopen("sdmc:/Big/big.bin", "wb");
            if (!f) return 2;
            if (ftruncate(fileno(f), 8 << 20)) { fclose(f); return 2; }
            fclose(f);
            if (i == 5) {
                f = fopen("sdmc:/Big/z-next.bin", "wb");
                if (!f) return 2;
                if (ftruncate(fileno(f), 8 << 20)) { fclose(f); return 2; }
                fclose(f);
            }
            unlink("sdmc:/switch/usbtool/usbtool.log");
            rc = run(names[i], mode[i], script, 6, e, sizeof(e));
            read_log(lg2, sizeof(lg2));
            const int kept = access("sdmc:/Big/big.bin", F_OK) == 0;
            const int final = access("ums0:/Big/big.bin", F_OK) == 0;
            const int cancel = i == 3 || i >= 6;
            CHECK(rc == 0 && strstr(e, "injected Y") && (kept == (i != 4)) && (final == !cancel) &&
                      access("ums0:/Big/big.bin.ucpart", F_OK) != 0 &&
                      (i < 2 || i == 5 ? strstr(lg2, "copied NOT VERIFIED") != NULL : strstr(lg2, "copied NOT VERIFIED") == NULL) &&
                      ((i != 2 && i != 4) || strstr(lg2, "copied + verified 1 files")) &&
                      (!cancel || strstr(lg2, "copy cancelled: 0 files done")) &&
                      (i < 6 || strstr(e, "stop armed at final stat")) &&
                      (i != 5 || (strstr(lg2, "copied + verified sdmc:/Big/z-next.bin") &&
                                  strstr(lg2, "copied 2 files; 1 NOT VERIFIED"))),
                  "%s: \n%s\n%.3500s", names[i], e, lg2);
            unlink("sdmc:/Big/z-next.bin");
            unlink("ums0:/Big/z-next.bin");
            unlink("ums0:/Big/big.bin");
            rmdir("ums0:/Big");
        }
        mkdir("sdmc:/Big", 0755);
        big_file();
        printf("ui skipcheck: hold during writing or verification; tap, move, B and HOME controls checked\n");
    }
    // ---- 5.3.0: the footer's slots never move
    {
        static const u64 f1[] = {0, PROBE_FOOT, HidNpadButton_ZR, PROBE_FOOT, HidNpadButton_AnyUp, PROBE_FOOT, HidNpadButton_A,
                                 PROBE_FOOT, HidNpadButton_ZR, PROBE_FOOT, HidNpadButton_AnyRight, PROBE_FOOT,
                                 HidNpadButton_AnyLeft, HidNpadButton_X, PROBE_FOOT, HidNpadButton_B, PROBE_FOOT};
        char e2[8192];
        unlink("sdmc:/switch/usbtool/usbtool.log");
        rc = run("footslots", INJ_IDLE, f1, (int)(sizeof(f1) / sizeof(f1[0])), e, sizeof(e));
        g_mounted = 0, g_mounts = 0;
        static const u64 f2[] = {0, PROBE_FOOT, HidNpadButton_AnyRight, PROBE_FOOT};
        const int rc2 = run("footempty", INJ_IDLE, f2, 4, e2, sizeof(e2));
        g_mounted = 1, g_mounts = 1;
        char first[400] = "";
        int nfoot = 0, same = 1;
        for (const char* q = e; (q = strstr(q, "foot ")); q += 5, nfoot++) {
            char l[400];
            snprintf(l, sizeof(l), "%.*s", (int)strcspn(q, "\n"), q);
            if (!first[0]) snprintf(first, sizeof(first), "%s", l);
            else if (strcmp(first, l)) same = 0;
        }
        for (const char* q = e2; (q = strstr(q, "foot ")); q += 5, nfoot++) {
            char l[400];
            snprintf(l, sizeof(l), "%.*s", (int)strcspn(q, "\n"), q);
            if (strcmp(first, l)) same = 0;
        }
        CHECK(rc == 0 && rc2 == 0 && nfoot == 10 && same && strstr(first, "px=17 n=9"),
              "footslots: the slots move:\n%s\n%s", e, e2);
        int end = 0, min_gap = UI_W, max_gap = 0, read = 0;
        for (const char* p = strchr(first, ':'); p && read < 9; p = strchr(p + 1, ':')) {
            const char* start = p;
            while (start > first && start[-1] != ' ') start--;
            int x, w;
            if (sscanf(start, "%d:%d", &x, &w) != 2 || w <= 0) break;
            if (read) {
                const int gap = x - end;
                if (gap < min_gap) min_gap = gap;
                if (gap > max_gap) max_gap = gap;
            }
            end = x + w;
            read++;
        }
        CHECK(read == 9 && min_gap >= 20 && max_gap - min_gap <= 1 && end == UI_W - 28,
              "footslots: gaps must be uniform to within one pixel: %s", first);
        printf("ui footslots: 10 states, fixed 17 px labels and nine slots, gaps %d–%d px: %s\n", min_gap, max_gap, first);
    }
    // ---- 5.3.0 engine (copy.c): a poll per entry, so a cancel stops a walk of empty files
    {
        mkdir("sdmc:/Empty300", 0755);
        for (int i = 0; i < 300; i++) {
            char p[64];
            snprintf(p, sizeof(p), "sdmc:/Empty300/e%03d.txt", i);
            FILE* f = fopen(p, "wb");
            if (f) fclose(f);
        }
        const char* src[] = {"sdmc:/Empty300"};
        CopyResult res;
        char err[1024];
        Lat l1 = {.cancel_at = 1};
        int r1 = copy_run(&g_console_fs, src, 1, "ums0:/", lat_cb, &l1, lat_log, NULL, &res, err, sizeof(err));
        const uint64_t f1n = res.files;
        const int touched = access("ums0:/Empty300", F_OK) == 0;
        system("rm -rf ums0:/Empty300");
        Lat l2 = {.cancel_after_files = 149};
        int r2 = copy_run(&g_console_fs, src, 1, "ums0:/", lat_cb, &l2, lat_log, NULL, &res, err, sizeof(err));
        const uint64_t f2n = res.files;
        system("rm -rf ums0:/Empty300");
        Lat l3 = {.cancel_at = 151};
        int r3 = move_run(&g_console_fs, src, 1, "ums0:/", lat_cb, &l3, lat_log, NULL, &res, err, sizeof(err));
        int left = 0;
        for (int i = 0; i < 300; i++) {
            char p[64];
            snprintf(p, sizeof(p), "sdmc:/Empty300/e%03d.txt", i);
            left += access(p, F_OK) == 0;
        }
        CHECK(r1 == 1 && f1n == 0 && !touched && r2 == 1 && f2n == 149 && r3 == 1 && res.moved == 0 && left == 300,
              "stopentry: first poll: rc %d, %llu files, destination folder created=%d; at 149 files: rc %d, %llu files; "
              "move: rc %d, %llu moved, %d of 300 sources left", r1, (unsigned long long)f1n, touched,
              r2, (unsigned long long)f2n, r3, (unsigned long long)res.moved, left);
        system("rm -rf ums0:/Empty300 sdmc:/Empty300");
        printf("ui stopentry: 300 empty files: first-poll Stop leaves no destination folder, mid-job Stop leaves 149 files; "
               "a cancelled move keeps all 300 sources\n");
    }
    if (g_fail) {
        printf("ui_test: FAILED %d of %d cases\n", g_fail, g_cases);
        return 1;
    }
    printf("ui_test: PASS %d cases\n", g_cases);
    return 0;
}

// ---- --preview: the ui-preview/ frames, drawn by the real main.c + ui.c from a scripted session
static void sparse(const char* p, uint64_t size) {
    FILE* f = fopen(p, "wb");
    if (!f) return;
    fclose(f);
    if (truncate(p, (off_t)size)) perror(p);
}
static void real_file(const char* p, int mib) {
    FILE* f = fopen(p, "wb");
    if (!f) return;
    static char buf[1 << 20];
    for (int i = 0; i < (int)sizeof(buf); i++) buf[i] = (char)(i * 13);
    for (int i = 0; i < mib; i++) fwrite(buf, 1, sizeof(buf), f);
    fclose(f);
}

static int preview(const char* work, const char* out) {
    char cmd[2400];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s/preview' && mkdir -p '%s/preview/sdmc:' '%s/preview/ums0:' '%s'", work, work, work, out);
    if (system(cmd)) return 2;
    snprintf(cmd, sizeof(cmd), "%s/preview", work);
    if (chdir(cmd)) return 2;
    static const char* const dirs[] = {"sdmc:/Backups", "sdmc:/Backups/2025", "sdmc:/Movies", "sdmc:/Music", "sdmc:/Nintendo",
                                       "sdmc:/Photos", "sdmc:/switch", "sdmc:/Videos", "ums0:/Documents", "ums0:/Game captures",
                                       "ums0:/Projects"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) mkdir(dirs[i], 0755);
    sparse("sdmc:/Backups/saves-2026-11.zip", 182ull << 20);
    sparse("sdmc:/Backups/settings.json", 3400);
    sparse("sdmc:/Backups/2025/saves-2025-12.zip", 160ull << 20);
    sparse("sdmc:/Movies/Big Buck Bunny (2008).mkv", 680ull << 20);
    sparse("sdmc:/Movies/Sintel (2010).mkv", 1126ull << 20);
    for (int i = 0; i < 6; i++) {
        char p[64];
        snprintf(p, sizeof(p), "sdmc:/Photos/IMG_%04d.jpg", 2041 + i);
        sparse(p, (3ull << 20) + (uint64_t)i * 70000);
    }
    sparse("sdmc:/demo-video.mp4", 1525ull << 20);
    sparse("sdmc:/notes.txt", 2210);
    sparse("sdmc:/sample-screenshots.zip", 812ull << 20);
    real_file("sdmc:/Videos/clip-01 harbour at dawn.mp4", 24);
    real_file("sdmc:/Videos/clip-02.mp4", 24);
    real_file("sdmc:/Videos/clip-03.mp4", 16);
    sparse("ums0:/backup-2026-11.tar", 4190ull << 20);
    sparse("ums0:/readme.txt", 1200);
    sparse("ums0:/Documents/tax-2025.pdf", 2ull << 20);
    sparse("ums0:/Game captures/sample-capture-01.mp4", 212ull << 20);
    sparse("ums0:/Game captures/sample-capture-02.mp4", 388ull << 20);
    sparse("ums0:/Game captures/sample-screenshot.jpg", 612000);
    sparse("ums0:/Game captures/a very long file name that does not fit into the pane at all, kept in the middle.mkv", 9ull << 30);
    g_preview = 1, g_shotdir = out;
    char e[16384];
    int bad = 0;
    // SD root (sorted): Backups Movies Music Nintendo Photos switch Videos | demo-video.mp4 notes.txt Screenshots...
    const u64 D = HidNpadButton_AnyDown, U = HidNpadButton_AnyUp;
    static u64 sc[256];
    struct {
        const char* name;
        int mounted, hotswap, nosync;
        u64 s[100];
        int n;
    } runs[] = {
        {"main", 1, 0, 0, {HidNpadButton_AnyRight, D, HidNpadButton_A, D, HidNpadButton_AnyLeft, D, HidNpadButton_ZR, D, D,
                           D, D, D, D, HidNpadButton_ZR, D, 0, 0, SHOT(0)}, 18},
        {"usb-empty", 0, 0, 0, {0, 0, 0, SHOT(1)}, 4},
        {"copy", 1, 0, 0, {D, HidNpadButton_ZR, D, D, HidNpadButton_ZR, D, D, HidNpadButton_ZR, U, HidNpadButton_X, 0, 0, SHOT(2), HidNpadButton_B}, 14},
        {"nosync", 1, 0, 1, {D, D, D, D, D, D, HidNpadButton_ZL, 0, 0, SHOT(3), HidNpadButton_B}, 11},
        {"delete", 1, 0, 0, {HidNpadButton_Minus, 0, 0, SHOT(4), HidNpadButton_B}, 5},
        // 5.4.0: Y on "Photos": the new folder / rename card
        {"namemenu", 1, 0, 0, {D, D, D, D, HidNpadButton_Y, 0, 0, SHOT(18), HidNpadButton_B}, 9},
        // 5.4.0: ZL on Photos (the move card, with "Another microSD folder"), Y, browse to Movies, ZL (the put card)
        {"moving", 1, 0, 0, {D, D, D, D, HidNpadButton_ZL, 0, 0, SHOT(21), HidNpadButton_AnyLeft, 0, HidNpadButton_A, 0, U, U, U,
                             HidNpadButton_A, 0, 0, SHOT(19), HidNpadButton_ZL, 0, 0, SHOT(20), HidNpadButton_AnyLeft, 0,
                             HidNpadButton_A, 0}, 27},
        {"error", 1, 0, 0, {D, D, D, HidNpadButton_Minus, 0, 0, SHOT(7), HidNpadButton_A}, 8},
        {"hotswap", 0, 3, 0, {0, 0, 0, 0, 0, 0, SHOT(6)}, 7},
        {"progress", 1, 0, 0, {D, D, D, D, D, D, HidNpadButton_X, 0, HOLD(HidNpadButton_A), ADV(2100), RELEASE(HidNpadButton_A)}, 11},
        // 5.3.0: the hold ring (25 %, 75 %, running back after an early release, complete) on the copy and delete cards
        {"holdcopy", 1, 0, 0, {TICKSTEP(0), D, D, D, D, D, D, HidNpadButton_X, 0, HOLD(HidNpadButton_A), ADV(500), SHOT(8), ADV(1000),
                               SHOT(9), RELEASE(HidNpadButton_A), ADV(120), SHOT(10), HOLD(HidNpadButton_A), SHOT_CUE(11),
                               ADV(2000), 0, HidNpadButton_B}, 22},
        // Stop pressed during a copy: the first "Stopping" frame
        {"stopping", 1, 0, 0, {D, D, D, D, D, D, HidNpadButton_X, 0, HOLD(HidNpadButton_A), ADV(2100), RELEASE(HidNpadButton_A),
                               SHOT_STOP(16), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                               HidNpadButton_B, 0}, 38},
        // the main view with a folder and files selected (the footer strip "selected")
        {"main-selected", 1, 0, 0, {D, HidNpadButton_ZR, D, D, D, D, D, D, HidNpadButton_ZR, D, HidNpadButton_ZR, 0, 0,
                                    SHOT(17)}, 14},
        // last: it deletes Backups
        {"holddelete", 1, 0, 0, {TICKSTEP(0), HidNpadButton_Minus, 0, HidNpadButton_AnyRight, 0, HOLD(HidNpadButton_A), ADV(500),
                                 SHOT(12), ADV(1000), SHOT(13), RELEASE(HidNpadButton_A), ADV(120), SHOT(14), HOLD(HidNpadButton_A),
                                 SHOT_CUE(15), ADV(2000), RELEASE(HidNpadButton_A), 0}, 18},
    };
    for (size_t r = 0; r < sizeof(runs) / sizeof(runs[0]); r++) {
        int n = runs[r].n;
        memcpy(sc, runs[r].s, sizeof(u64) * (size_t)n);
        if (!strcmp(runs[r].name, "progress")) {    // 60 progress calls into the copy, then the shot
            for (int i = 0; i < 60; i++) sc[n++] = 0;
            sc[n++] = SHOT(5);
        }
        g_mounted = runs[r].mounted, g_mounts = runs[r].mounted, g_hotswap = runs[r].hotswap, g_nosync = runs[r].nosync;
        g_polls = 0, g_after = 0, g_pos = 0, g_injected = 0;
        unlink("sdmc:/switch/usbtool/usbtool.log");
        const int rc = run(runs[r].name, INJ_IDLE, sc, n, e, sizeof(e));
        if (rc != 0 || !strstr(e, "shot ") || !strstr(e, "main returned 0")) {
            printf("preview %s: FAILED (rc %d):\n%s\n", runs[r].name, rc, e);
            bad = 1;
        } else {
            printf("preview %s: %s", runs[r].name, strstr(e, "shot "));
        }
    }
    g_preview = 0, g_mounted = 1, g_mounts = 1, g_hotswap = 0, g_nosync = 0;
    if (bad) printf("ui_test --preview: FAILED\n");
    else printf("ui_test --preview: %d frames written to %s\n", (int)(sizeof(kShot) / sizeof(kShot[0])), out);
    return bad;
}

// ---- --latency (5.3.0): where copy.c polls its progress callback (= where B / Stop is read and the UI may redraw).
// copy_run on g_console_fs (fsops.c over the host folders), a progress callback that records the data handled between
// two polls (copy + verify bytes) and the wall time of the longest gap on this PC; a cancel after N polls returns how
// many more polls / bytes it took to stop. Console latency = bytes / throughput (14 MB/s for a test drive).
static int latency(const char* work) {
    char cmd[1200];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s/lat' && mkdir -p '%s/lat/sdmc:/Lat/Empty' '%s/lat/ums0:'", work, work, work);
    if (system(cmd)) return 2;
    snprintf(cmd, sizeof(cmd), "%s/lat", work);
    if (chdir(cmd)) return 2;
    real_file_lat("sdmc:/Lat/big.bin", 256);
    for (int i = 0; i < 2000; i++) {
        char p[64];
        snprintf(p, sizeof(p), "sdmc:/Lat/Empty/e%04d.txt", i);
        FILE* f = fopen(p, "wb");
        if (f) fclose(f);
    }
    CopyResult res;
    char err[1024];
    const char* a[] = {"sdmc:/Lat/big.bin"};
    Lat l = {0};
    l.last_t = wall();
    double t0 = wall();
    int rc = copy_run(&g_console_fs, a, 1, "ums0:/", lat_cb, &l, lat_log, NULL, &res, err, sizeof(err));
    printf("latency big: 256 MiB file: rc %d, %llu polls, max %llu bytes between polls (%.0f ms at 14 MB/s), longest gap "
           "here %.1f ms, run %.2f s\n", rc, (unsigned long long)l.calls, (unsigned long long)l.max_bytes,
           l.max_bytes / 14e6 * 1e3, l.max_gap * 1e3, wall() - t0);
    unlink("ums0:/big.bin");
    Lat c = {.cancel_at = 100};
    rc = copy_run(&g_console_fs, a, 1, "ums0:/", lat_cb, &c, lat_log, NULL, &res, err, sizeof(err));
    printf("latency cancel: cancel at poll 100: rc %d, %llu poll(s) after the cancel, partial file %s\n", rc,
           (unsigned long long)c.after_cancel - 1, access("ums0:/big.bin.ucpart", F_OK) ? "removed" : "LEFT");
    const char* b[] = {"sdmc:/Lat/Empty"};
    Lat e = {0};
    t0 = wall();
    rc = copy_run(&g_console_fs, b, 1, "ums0:/", lat_cb, &e, lat_log, NULL, &res, err, sizeof(err));
    printf("latency empty: a folder of 2000 empty files: rc %d, %llu polls, %llu files, run %.2f s here\n", rc,
           (unsigned long long)e.calls, (unsigned long long)res.files, wall() - t0);
    system("rm -rf ums0:/Empty");
    Lat ec = {.cancel_at = 1};
    rc = copy_run(&g_console_fs, b, 1, "ums0:/", lat_cb, &ec, lat_log, NULL, &res, err, sizeof(err));
    printf("latency emptycancel: cancel at the first poll: rc %d, %llu of 2000 files copied before the stop\n", rc,
           (unsigned long long)res.files);
    return 0;
}
