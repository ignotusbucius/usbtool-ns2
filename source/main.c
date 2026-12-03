// usbcopy: a two-pane file manager for Switch 2 homebrew (kaiHEN + hbmenu, libounce) that copies files and folders
// between the microSD card (sdmc:/) and a USB mass-storage drive (FAT12/16/32 or exFAT, through usbfs2rw: umsN:/).
// Every copy is read back and compared by sha256 before it gets its name; existing files are never overwritten.
// Only sdmc:/ (fsOpenSdCardFileSystem, mounted by __appInit) and umsN:/ (usbfs2rw) exist in this process: no NAND, BIS,
// save data or system filesystem is opened, and paths.c refuses every other path. Writes and deletes inside
// sdmc:/Nintendo, sdmc:/kaihen and sdmc:/switch/usbcopy are refused. Log: sdmc:/switch/usbcopy/usbcopy.log.
// Pad: Up/Down cursor, L/R page, Left/Right pick the SD / USB pane, A open folder / mark file, ZR mark, B parent folder,
// X copy to the other pane, ZL move to the other pane (copy + verify, then the source is deleted; confirm with A),
// Y new folder / rename / move within the drive (5.4.0: a small card; names on the system keyboard; a move is cut and
// put: pick the items, open the target folder, Y again), - delete (confirm with Y), + exit (flush +
// unmount).
// Hot-swap (v4): the USB drive may be unplugged and plugged in again while the app runs (usbfs2_poll once a second,
// between jobs; at most 32 drives per run): "USB drive removed" / "USB drive connected: <name>".
// 5.3.0: confirm cards answer only to a HELD action button (HOLD_NS, a ring around its glyph; a press that began before
// the card never counts; B / Back / a tap outside still leave at once); Stop shows "Stopping…" on the next poll; the
// footer has fixed slots (nothing moves when labels change); copy.c polls once per entry too (a cancel stops a walk
// of empty files).
// 5.2.0: renamed USB Tool (usbtool.nro, log sdmc:/switch/usbtool/usbtool.log; paths.c protects the new and the old
// names). Project: usbtool-ns2.
// 5.1.0: wording only (ui-text.md): the screen speaks plainly; the status line says what happened (say()), the log
// keeps every 4.x / 5.0 line.
// 5.0.1: with no picture (framebufferCreate / MakeLinear failed) copy, move and delete are refused: their confirm
// cards could not be seen.
// 5.0.0: a graphical UI (ui.c, font.c: software-rendered into libounce's framebuffer, RGB565 like its console; Noto
// Sans). Touch (handheld) maps onto the same buttons: tap a row to select it, tap it again = A, tap a pane = pick it,
// tap a footer button = that button, tap a card's button = that button (outside a card = B). Only this file and the
// UI files changed: copy.c / fsops.c / paths.c / shatest.c and usbfs2rw are the 4.3.0 sources.
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <switch.h>
#include "copy.h"
#include "fsops.h"
#include "paths.h"
#include "usbfs2.h"
#include "sha256.h"
#include "shatest.h"
#include "ui.h"
#include "osk.h"
#ifdef USBFS2_STAGE_TIMING
#include "usbfs2_timing.h"
#endif

#define APP_VERSION "5.4.0"
#define LOG_DIR0 "sdmc:/switch"
#define LOG_DIR "sdmc:/switch/usbtool"
#if defined(USB_WRITE_TIMING_CONTROL)
#define LOG_PATH LOG_DIR "/usbtool-write-control.log"
#elif defined(USBFS2_STAGE_TIMING)
#define LOG_PATH LOG_DIR "/usbtool-write-timing.log"
#else
#define LOG_PATH "sdmc:/switch/usbtool/usbtool.log"
#endif
#define SD_ROOT "sdmc:/"

#define MSG_LEN 240
#define LIST_ROWS UI_LIST_ROWS
#define MAX_ENTRIES 4096
#define MAX_VOLS 8
#define TOAST_MS 3500

static const FsOps* const FS = &g_console_fs;

static u64 now_ms(void) { return armTicksToNs(armGetSystemTick()) / 1000000ULL; }

// ---------------------------------------------------------------- log + messages
static FILE* g_log;
static char g_status[MSG_LEN];    // the status line (say())
static char g_toast[160];
// 5.4.0: items picked for a move within one drive (cut), until they are put into a folder or the move is stopped.
static char (*g_cut)[PATH_LIMIT];
static int g_ncut, g_cut_root;
static char g_cut_msg[PATH_LIMIT + 96];
static int g_toast_kind;
static u64 g_toast_until;

static void log_line(const char* line) {
    if (!g_log) return;
    const u64 ms = armTicksToNs(armGetSystemTick()) / 1000000ULL;
    fprintf(g_log, "[%8llu.%03llu] %s\n", (unsigned long long)(ms / 1000), (unsigned long long)(ms % 1000), line);
    fflush(g_log);
    fsync(fileno(g_log));
}

static void note(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char* fmt, ...) {
    char line[PATH_LIMIT * 2];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    log_line(line);
}

// The status line (shown, not logged): what just happened, in plain words.
static void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_status, sizeof(g_status), fmt, ap);
    va_end(ap);
}

// A short message over the panes for a few seconds (shown, not logged: the note next to it is the log line).
static void toast(int kind, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void toast(int kind, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_toast, sizeof(g_toast), fmt, ap);
    va_end(ap);
    g_toast_kind = kind;
    g_toast_until = now_ms() + TOAST_MS;
}

static void lib_log(int level, const char* line) {
    char l[400];
    snprintf(l, sizeof(l), "  usbfs2[%d] %s", level, line);
    log_line(l);
}

static void engine_log(void* ctx, const char* line) {
    (void)ctx;
    log_line(line);
}

static void open_log(void) {
    mkdir(LOG_DIR0, 0755);    // EEXIST is fine
    mkdir(LOG_DIR, 0755);
    g_log = fopen(LOG_PATH, "a");
}

// ---------------------------------------------------------------- panes
typedef UiEntry Entry;    // name[NAME_LIMIT + 1], is_dir, size, marked

typedef struct {
    int usb;              // 0 = SD pane, 1 = USB pane
    int vlist;            // USB pane showing the list of volumes
    char path[PATH_LIMIT];
    Entry* e;
    int n, sel, top, truncated;
    char state[64];
    int space_ok;         // free / total refreshed by pane_reload (not per redraw)
    uint64_t free_bytes, total_bytes;
    char vol_label[MAX_VOLS][64];
} Pane;

static Pane g_pane[2];
static int g_act;
static int g_usb_error;    // the drive failed / went away: writes stopped (cleared when a drive is connected again)
static uint32_t g_mounts_seen;    // Usbfs2Drive.mounts of the drive shown (a new value = a new drive)
static int g_sha_bad = 1;         // the SHA-256 self-test failed (or has not run): no copy, no move
static char g_drive_name[48];     // "SanDisk Ultra" of the drive shown

// ---------------------------------------------------------------- SHA-256 self-test (4.1.1)
// copy.c's sha256_* (on the console the ARMv8 hardware one) and the software sha256_soft_*, against fixed vectors.
static void hw_init(void* c) { sha256_init((Sha256*)c); }
static void hw_update(void* c, const void* d, size_t n) { sha256_update((Sha256*)c, d, n); }
static void hw_hex(void* c, char out[65]) { sha256_hex((Sha256*)c, out); }
static void sw_init(void* c) { sha256_soft_init((Sha256Soft*)c); }
static void sw_update(void* c, const void* d, size_t n) { sha256_soft_update((Sha256Soft*)c, d, n); }
static void sw_hex(void* c, char out[65]) { sha256_soft_hex((Sha256Soft*)c, out); }
static const ShaImpl kShaHw = {sizeof(Sha256), hw_init, hw_update, hw_hex};
static const ShaImpl kShaSw = {sizeof(Sha256Soft), sw_init, sw_update, sw_hex};

// The log's size format (4.x, unchanged); the screen uses ui_fmt_size.
static void fmt_size(char* out, size_t n, uint64_t b) {
    if (b < 1024) snprintf(out, n, "%llu B", (unsigned long long)b);
    else if (b < (1ull << 20)) snprintf(out, n, "%.1f KiB", b / 1024.0);
    else if (b < (1ull << 30)) snprintf(out, n, "%.1f MiB", b / 1048576.0);
    else if (b < (1ull << 40)) snprintf(out, n, "%.2f GiB", b / 1073741824.0);
    else snprintf(out, n, "%.2f TiB", b / 1099511627776.0);
}

static int cmp_entry(const void* a, const void* b) {
    const Entry *x = a, *y = b;
    if (x->is_dir != y->is_dir) return y->is_dir - x->is_dir;
    return strcasecmp(x->name, y->name);
}

static int usb_volumes(void) { return usbfs2_volume_count(); }
static void pane_space(Pane* p);

static void pane_reload(Pane* p, int keep_sel) {
    const int old = p->sel;
    p->n = 0;
    p->truncated = 0;
    p->state[0] = 0;
    if (p->usb) {
        const int nv = usb_volumes();
        if (nv <= 0) {
            snprintf(p->state, sizeof(p->state), g_usb_error ? "USB drive failed: unplug it" : "no USB drive: plug one in");
            p->sel = p->top = 0;
            p->space_ok = 0;
            return;
        }
        if (p->vlist || !path_allowed(p->path) || path_root(p->path) >= nv) {
            if (nv == 1 && !p->vlist) {
                snprintf(p->path, sizeof(p->path), "ums0:/");
            } else {
                p->vlist = 1;
                for (int i = 0; i < nv && p->n < MAX_ENTRIES && p->n < MAX_VOLS; i++) {
                    Usbfs2Volume v;
                    if (usbfs2_volume(i, &v)) continue;
                    snprintf(p->vol_label[p->n], sizeof(p->vol_label[0]), "Volume %d  \xc2\xb7  %s", i + 1, v.fs_name ? v.fs_name : "?");
                    Entry* e = &p->e[p->n++];
                    memset(e, 0, sizeof(*e));
                    snprintf(e->name, sizeof(e->name), "%s", v.root);
                    e->is_dir = 1;
                    e->size = v.block_count * v.block_size;
                }
                snprintf(p->state, sizeof(p->state), "%d USB volumes", nv);
                goto done;
            }
        }
    }
    void* d = NULL;
    int rc = FS->opendir(FS->ctx, p->path, &d);
    if (rc) {
        snprintf(p->state, sizeof(p->state), "Can't read this folder (error %d)", -rc);
        p->sel = p->top = 0;
        pane_space(p);
        return;
    }
    char name[NAME_LIMIT + 1];
    while ((rc = FS->readdir(FS->ctx, d, name, sizeof(name))) == 0) {
        if (p->n >= MAX_ENTRIES) {
            p->truncated = 1;
            break;
        }
        Entry* e = &p->e[p->n];
        memset(e, 0, sizeof(*e));
        snprintf(e->name, sizeof(e->name), "%s", name);
        char full[PATH_LIMIT];
        if (path_join(full, sizeof(full), p->path, name)) continue;    // not a usable name: not shown
        if (FS->stat(FS->ctx, full, &e->is_dir, &e->size)) continue;
        p->n++;
    }
    FS->closedir(FS->ctx, d);
    if (rc < 0) snprintf(p->state, sizeof(p->state), "Listing cut short (error %d)", -rc);
    qsort(p->e, (size_t)p->n, sizeof(Entry), cmp_entry);
done:
    p->space_ok = 0;
    if (!(p->usb && p->vlist)) pane_space(p);
    p->sel = keep_sel ? old : 0;
    if (p->sel >= p->n) p->sel = p->n ? p->n - 1 : 0;
    if (p->sel < p->top || p->sel >= p->top + LIST_ROWS) p->top = p->sel > LIST_ROWS / 2 ? p->sel - LIST_ROWS / 2 : 0;
}

static void pane_init(Pane* p, int usb) {
    memset(p, 0, sizeof(*p));
    p->usb = usb;
    p->e = calloc(MAX_ENTRIES, sizeof(Entry));
    snprintf(p->path, sizeof(p->path), usb ? "ums0:/" : SD_ROOT);
    pane_reload(p, 0);
}

// Free space (the engine's FsOps space op, as the copy plan sees it) and the volume size for the bar (statvfs of the
// volume root, read-only, for allowed paths only).
static void pane_space(Pane* p) {
    uint64_t fb = 0;
    uint32_t cl = 0;
    p->space_ok = 0;
    p->total_bytes = 0;
    if (!path_allowed(p->path) || FS->space(FS->ctx, p->path, &fb, &cl)) return;
    p->space_ok = 1;
    p->free_bytes = fb;
    char root[8];
    snprintf(root, sizeof(root), "%.6s", p->path);    // the volume root (as fsops.c does)
    struct statvfs sv;
    if (path_allowed(root) && statvfs(root, &sv) == 0)
        p->total_bytes = (uint64_t)sv.f_blocks * (sv.f_frsize ? sv.f_frsize : sv.f_bsize);
}

static void drive_name(const Usbfs2Drive* d) {
    char v[16], pr[24];
    snprintf(v, sizeof(v), "%s", d->vendor);
    snprintf(pr, sizeof(pr), "%s", d->product);
    for (int l = (int)strlen(v); l > 0 && v[l - 1] == ' '; l--) v[l - 1] = 0;
    for (int l = (int)strlen(pr); l > 0 && pr[l - 1] == ' '; l--) pr[l - 1] = 0;
    snprintf(g_drive_name, sizeof(g_drive_name), "%s%s%s", v, v[0] && pr[0] ? " " : "", pr);
}

// ---------------------------------------------------------------- exit requests
// appletMainLoop() returns false ONCE per exit request (HOME close) and keeps no flag. The request is latched here, so
// a false seen inside ask() or a copy's progress() also ends the main loop (cancel -> .ucpart removed -> flush +
// unmount -> appletUnlockExit) instead of being consumed there while HOME waits on "Closing software...".
static int g_exit_req;
static bool loop_ok(void) {
    if (!g_exit_req && !appletMainLoop()) g_exit_req = 1;
    return !g_exit_req;
}

// ---------------------------------------------------------------- display
static Framebuffer g_fb;
static int g_fb_ok;
static Result g_fb_rc;
static UiCanvas g_cv, g_back;    // the frame being drawn; the dimmed main view behind a card

static void gfx_open(void) {
    g_cv.px = malloc(sizeof(uint32_t) * UI_W * UI_H);
    g_back.px = malloc(sizeof(uint32_t) * UI_W * UI_H);
    g_fb_rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    if (!g_cv.px || !g_back.px) return;
    // the console's own setup (libounce console_sw: 1280x720, RGB565, two buffers), linear (Switch 2: the only mode)
    g_fb_rc = framebufferCreate(&g_fb, nwindowGetDefault(), UI_W, UI_H, PIXEL_FORMAT_RGB_565, 2);
    if (R_FAILED(g_fb_rc)) return;
    g_fb_rc = framebufferMakeLinear(&g_fb);
    if (R_FAILED(g_fb_rc)) {
        framebufferClose(&g_fb);
        return;
    }
    g_fb_ok = 1;
}

static void gfx_close(void) {
    if (g_fb_ok) framebufferClose(&g_fb);
    g_fb_ok = 0;
}

static void present(void) {
    if (!g_fb_ok) return;
    u32 stride = 0;
    void* px = framebufferBegin(&g_fb, &stride);
    if (!px) return;
    ui_to_rgb565(&g_cv, px, stride);
    framebufferEnd(&g_fb);
}

// ---------------------------------------------------------------- touch (handheld)
// A tap = a touch that starts and ends within 24 px; a touch already down when a tracker starts never taps (a card
// cannot be answered by the finger that opened it). Coordinates as libounce reports them (1280x720 assumed).
typedef struct {
    int down, armed, moved, x0, y0, x, y, top0;
} Touch;
static int g_touch_seen;

static int touch_read(int* x, int* y) {
    HidTouchScreenState st;
    memset(&st, 0, sizeof(st));
    if (!hidGetTouchScreenStates(&st, 1) || st.count <= 0) return 0;
    *x = (int)st.touches[0].x, *y = (int)st.touches[0].y;
    if (!g_touch_seen) g_touch_seen = 1, note("touch: first touch at %d,%d", *x, *y);
    return 1;
}

static void touch_begin(Touch* t) {
    int x = 0, y = 0;
    memset(t, 0, sizeof(*t));
    t->top0 = -1;
    if (touch_read(&x, &y)) t->down = 1, t->armed = 0, t->moved = 1;
}

static int touch_tap(Touch* t, int* tx, int* ty) {
    int x = 0, y = 0;
    if (touch_read(&x, &y)) {
        if (!t->down) *t = (Touch){.down = 1, .armed = 1, .x0 = x, .y0 = y, .top0 = -1};
        t->x = x, t->y = y;
        if (abs(x - t->x0) > 24 || abs(y - t->y0) > 24) t->moved = 1;
        return 0;
    }
    const int tap = t->down && t->armed && !t->moved;
    t->down = 0;
    if (tap) *tx = t->x0, *ty = t->y0;
    return tap;
}

// ---------------------------------------------------------------- the view
static void pane_view(int i, UiPane* v) {
    static char root[2][24];
    const Pane* p = &g_pane[i];
    int dirs = 0;
    memset(v, 0, sizeof(*v));
    v->usb = p->usb;
    v->active = g_act == i;
    v->title = p->usb ? "USB drive" : "microSD";
    v->subtitle = "";
    const int nv = p->usb ? usb_volumes() : 1;
    if (p->usb) {
        Usbfs2Drive d;
        usbfs2_drive(&d);
        if (d.attached) v->subtitle = g_drive_name;
        if (nv <= 0) v->empty = g_usb_error ? UI_EMPTY_FAILED : d.attached && !d.dead ? UI_EMPTY_NOFS : UI_EMPTY_NODRIVE;
        if (nv > 1 && path_root(p->path) >= 0 && path_root(p->path) < 8) snprintf(root[i], sizeof(root[i]), "Volume %d", path_root(p->path) + 1);
        else snprintf(root[i], sizeof(root[i]), "USB drive");
    } else {
        snprintf(root[i], sizeof(root[i]), "microSD");
    }
    v->root_label = root[i];
    const char* slash = strchr(p->path, '/');
    v->rel = p->vlist || !slash ? "" : slash + 1;
    v->vlist = p->vlist;
    v->vol_label = p->vol_label;
    v->space_known = p->space_ok && nv > 0;
    v->free_bytes = p->free_bytes, v->total_bytes = p->total_bytes;
    v->e = p->e;
    v->n = p->e && nv > 0 ? p->n : 0;
    v->sel = p->sel, v->top = p->top, v->truncated = p->truncated;
    v->state = p->vlist ? "" : p->state;    // "N USB volumes" is the crumb's "Choose a volume", not a warning
    if (!v->empty && v->n == 0) v->empty = p->state[0] ? UI_EMPTY_ERROR : UI_EMPTY_FOLDER;
    if (!p->vlist)
        for (int k = 0; k < v->n; k++)
            if (p->e[k].marked) v->marked++, v->marked_bytes += p->e[k].is_dir ? 0 : p->e[k].size, dirs += p->e[k].is_dir;
    if (dirs) v->marked_bytes = 0;    // a folder's size is not known here: no total shown
}

static int pane_writable(const Pane* p) { return !(p->usb && (p->vlist || usb_volumes() <= 0 || g_usb_error)); }

// The footer (5.3.0): always the same nine slots in the same places; a hint that does not apply is dimmed, not removed,
// and each slot is as wide as its widest label (ui.c), so nothing moves when a label changes.
static void footer_view(UiMain* m) {
    const Pane* p = &g_pane[g_act];
    const Pane* t = &g_pane[!g_act];
    const int has = p->e && p->sel < p->n && (!p->usb || usb_volumes() > 0);
    const Entry* cur = has ? &p->e[p->sel] : NULL;
    const int src = cur && !(p->usb && p->vlist);
    m->nfoot = 0;
#define FOOT(b, l, g, w, on) (m->foot[m->nfoot++] = (UiButton){(b), (l), (g), (w), !(on)})
    FOOT(HidNpadButton_A, "Open", UI_G_A, "Open", cur && (p->vlist || cur->is_dir));    // 5.4.0: A only opens
    FOOT(HidNpadButton_B, "Back", UI_G_B, "Back",
         !(p->usb && p->vlist) && (!path_is_root(p->path) || (p->usb && usb_volumes() > 1)) && (!p->usb || usb_volumes() > 0));
    FOOT(HidNpadButton_X, "Copy", UI_G_X, NULL, src && !g_sha_bad && pane_writable(t));
    if (g_ncut) FOOT(HidNpadButton_ZL, "Put here", UI_G_ZL, NULL, pane_writable(p));
    else FOOT(HidNpadButton_ZL, "Move", UI_G_ZL, NULL, src && !(p->usb && g_usb_error));
    FOOT(HidNpadButton_Y, "New / Rename", UI_G_Y, "New / Rename", pane_writable(p));
    FOOT(HidNpadButton_Minus, "Delete", UI_G_MINUS, "Delete", src && !(p->usb && g_usb_error));
    // 5.4.0: ZR selects files and folders (A only opens)
    FOOT(HidNpadButton_ZR, cur && cur->marked ? "Unselect" : "Select", UI_G_ZR, "Unselect", src);
#undef FOOT
    m->left[0] = (UiButton){HidNpadButton_Plus, "Exit", UI_G_PLUS, "Exit", 0};
    m->left[1] = (UiButton){0, "Switch pane", UI_G_DPAD_LR, "Switch pane", 0};
    m->nleft = 2;
}

static void main_view(UiMain* m) {
    memset(m, 0, sizeof(*m));
    pane_view(0, &m->pane[0]);
    pane_view(1, &m->pane[1]);
    m->version = APP_VERSION;
    m->status = g_ncut ? g_cut_msg : g_status;
    m->usb_error = g_usb_error;
    m->sha_bad = g_sha_bad;
    footer_view(m);
    if (g_toast_until && now_ms() < g_toast_until) m->toast = g_toast, m->toast_kind = g_toast_kind;
}

static void draw(void) {
    if (!g_cv.px) return;
    UiMain m;
    main_view(&m);
    ui_draw_main(&g_cv, &m);
    present();
}

// The main view, dimmed, as the backdrop of a card (kept in g_back for the progress frames).
static void backdrop(void) {
    if (!g_cv.px) return;
    UiMain m;
    main_view(&m);
    m.toast = NULL, m.status = NULL;    // a card is up: no toast, no status line behind it
    ui_draw_main(&g_cv, &m);
    ui_dim(&g_cv);
    memcpy(g_back.px, g_cv.px, sizeof(uint32_t) * UI_W * UI_H);
}

static const char* glyph_name(int g) {
    static const char* const n[] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "-", "<>"};
    return g >= 0 && g < (int)(sizeof(n) / sizeof(n[0])) ? n[g] : "?";
}

// Every card is logged as shown ("card: " lines), so the log and the host test see what the screen said.
static void log_card(const UiCard* k) {
    char l[PATH_LIMIT + 64];
    snprintf(l, sizeof(l), "card: %s", k->title);
    log_line(l);
    for (int i = 0; i < k->nline; i++) {
        snprintf(l, sizeof(l), "card:   %s", k->line[i]);
        log_line(l);
    }
    if (k->callout) {
        snprintf(l, sizeof(l), "card: ! %s", k->callout);
        log_line(l);
    }
    size_t o = (size_t)snprintf(l, sizeof(l), "card:");
    for (int i = 0; i < k->nbtn && o < sizeof(l); i++)
        o += (size_t)snprintf(l + o, sizeof(l) - o, " [%s %s]", glyph_name(k->btn[i].glyph), k->btn[i].label);
    log_line(l);
}

static void show_card(const UiCard* k) {
    if (k->kind != UI_CARD_BUSY) log_card(k);
    if (!g_cv.px) return;
    backdrop();
    ui_draw_card(&g_cv, k);
    present();
}

// A card over the backdrop already in g_back (the hold ring's frames).
static void card_frame(const UiCard* k) {
    if (!g_cv.px) return;
    memcpy(g_cv.px, g_back.px, sizeof(uint32_t) * UI_W * UI_H);
    ui_draw_card(&g_cv, k);
    present();
}

#define HOLD_NS 2000000000ULL      // 5.3.0: a confirm card's action button must be held this long
#define RETREAT_NS 300000000ULL    // released early: the ring runs back to empty in this time (eased)

// A modal card; returns the buttons pressed (a tap on a card button = its button, a tap outside the card = B; 0 when
// the applet asks to exit). A hold card (card->hold, 5.3.0) answers B (the button, Back, a tap outside) at once, but
// returns its action button btn[0] only after that button (or a finger on it) was held until the ring is full
// (HOLD_NS from empty). A button already down when the card opened counts only after it was released; a finger already
// down never arms, and one that slides off the button stops counting until it is lifted. Letting go early runs the
// ring back; pressing again goes on from where the ring is. Every other button does nothing here.
static u64 ask(PadState* pad, const UiCard* card) {
    {
        // 5.4.0: D-pad left / right moves the highlight, A presses the highlighted button, B (or a tap outside) backs
        // out; nothing else answers. A tap on a button presses it. On a hold card, btn[0] (the action) answers only
        // after A is held HOLD_NS while it is highlighted (or a finger holds it); the hold must begin after the card
        // opened. The answer is the button's bit (its name; btn[0] of a hold card is returned only from the hold).
        UiCard k = *card;
        int fo = k.focus >= 0 && k.focus < k.nbtn ? k.focus : 0;
        k.focus = fo;
        show_card(&k);
        const u64 hb = card->hold ? card->btn[0].bit : 0;    // the action to hold (0: no hold on this card)
        padUpdate(pad);    // 5.3.1: fresh pad state, so A pressed while the plan ran ("Sizing up...") counts as pre-held
        int armed = !(padGetButtons(pad) & HidNpadButton_A);
        int toff = 0;
        double f = 0, f0 = 0;    // the ring (0..1), and where it was when the hold / the retreat began
        u64 hold_at = 0, back_at = 0;
        Touch tt;
        touch_begin(&tt);
        while (loop_ok()) {
            padUpdate(pad);
            const u64 b = padGetButtonsDown(pad);
            int tx = 0, ty = 0;
            if (touch_tap(&tt, &tx, &ty) && !b) {
                const u64 h = ui_hit_card(tx, ty);
                if (h == UINT64_MAX) return HidNpadButton_B;    // a tap outside the card: back
                if (h && h != hb) return h;                     // a tapped button (the action of a hold card is held)
            }
            if (b & HidNpadButton_B) return HidNpadButton_B;    // B: back, at once
            const int nf = (b & HidNpadButton_AnyLeft) ? fo + 1 : (b & HidNpadButton_AnyRight) ? fo - 1 : fo;
            if (nf != fo && nf >= 0 && nf < k.nbtn) {    // btn[0] is rightmost: left = the next index
                fo = k.focus = nf;
                hold_at = 0, f = 0, k.ring = 0;
                card_frame(&k);
            }
            const int at_hold = hb && fo == 0;
            if (!at_hold && (b & HidNpadButton_A)) {
                if (k.nbtn == 0) return HidNpadButton_A;
                if (k.btn[fo].bit != hb) return k.btn[fo].bit;
            }
            if (hb) {
                const u64 held = padGetButtons(pad);
                if (!(held & HidNpadButton_A)) armed = 1;
                if (!tt.down) toff = 0;
                const int finger = tt.down && tt.armed && !toff && ui_hit_card(tt.x, tt.y) == hb;
                if (tt.down && tt.armed && !finger) toff = 1;
                if (finger && fo != 0) fo = k.focus = 0;    // a finger on the action: the highlight goes there (its ring)
                const int pressing = (at_hold && armed && (held & HidNpadButton_A)) || finger;
                const u64 now = armGetSystemTick();
                if (pressing && !hold_at) hold_at = now, f0 = f;
                if (!pressing && hold_at) hold_at = 0, back_at = now, f0 = f;
                if (hold_at) {
                    f = f0 + armTicksToNs(now - hold_at) / (double)HOLD_NS;
                } else if (f > 0) {
                    const double u = armTicksToNs(now - back_at) / (double)RETREAT_NS;
                    f = u >= 1 ? 0 : f0 * (1 - u * u * (3 - 2 * u));
                }
                if (f >= 1) {    // the hold completed: the ring closes, a check on the glyph, then the action
                    k.focus = 0, k.ring = 1, k.cue = 1;
                    card_frame(&k);
                    svcSleepThread(150000000);
                    return hb;
                }
                if ((float)f != k.ring) k.ring = (float)f, card_frame(&k);
            }
            svcSleepThread(16000000);    // one frame
        }
        return 0;
    }
}

// The engine's message (copy.c, unchanged) in plain words: what went wrong and what to do. The engine's own text is
// shown under it and is in the log.
static const char* plain(const char* e) {
    static const struct {
        const char* key;
        const char* say;
    } k[] = {
        {"\": name not valid", "Names can't use \" * / : < > ? \\ | or end in a space or a dot."},
        {"already exists as", "Something with that name is already in this folder."},
        {"half-finished copy", "That's a half-finished copy. Delete it instead."},
        {"on another drive", "That's on the other drive."},
        {"another selected item", "Two of the items have the same name."},
        {"is not usable", "The drive failed. Unplug it and plug it back in."},
        {"not enough free space", "Not enough room there. Free some space or pick fewer items."},
        {"too large for the destination", "A file is over 4 GB, too big for FAT32. Use an exFAT drive."},
        {"name not valid on FAT/exFAT", "A name uses characters FAT and exFAT can't store. Rename it first."},
        {"same folder", "It's already in that folder."},
        {"folder into itself", "A folder can't go inside itself."},
        {"nested too deep", "The folders go too deep. Copy a deeper folder on its own."},
        {"too long", "A path gets too long over there. Shorten some names."},
        {"VERIFY FAILED", "A copy didn't match its original and was thrown away. Try another port or drive."},
        {"could not flush its cache", "The drive couldn't confirm its writes, so the originals stayed put."},
        {"source drive", "The source drive failed. Unplug it and plug it back in."},
        {"write error", "Writing to the drive failed. Unplug it, plug it back in, try again."},
        {"flush error", "Writing to the drive failed. Unplug it, plug it back in, try again."},
        {"cannot flush", "Writing to the drive failed. Unplug it, plug it back in, try again."},
        {"read error", "A file couldn't be read."},
        {"changed size while copying", "A file changed while it was being copied. Try again."},
        {"exists at the destination as", "Something with the same name is in the way over there."},
        {"shares its data", "A half-finished file from an earlier copy couldn't be cleaned up."},
        {"protected", "That's a protected system folder. USB Tool leaves it alone."},
        {"not allowed", "USB Tool can't work in that place."},
        {"out of memory", "Out of memory. Try fewer items."},
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++)
        if (strstr(e, k[i].key)) return k[i].say;
    return "Something went wrong.";
}

static void error_card(PadState* pad, const char* title, const char* what, const char* extra) {
    UiCard k = {.kind = UI_CARD_ERROR, .title = title, .nline = 0, .nbtn = 1};
    k.line[k.nline++] = plain(what);
    if (extra) k.line[k.nline++] = extra;
    k.line[k.nline++] = what;    // the engine's own words, last
    k.btn[0] = (UiButton){HidNpadButton_A, "OK", UI_G_A, NULL, 0};
    (void)ask(pad, &k);
}

// "USB drive  ›  Big  ›  2024" for a folder path.
static void place(char* out, size_t n, const char* path) {
    const int r = path_root(path);
    const char* slash = strchr(path, '/');
    const char* rel = slash ? slash + 1 : "";
    const char* root = r == ROOT_SD ? "microSD" : "USB drive";
    size_t o = (size_t)snprintf(out, n, "%s", root);
    for (const char* s = rel; *s && o < n;) {
        const char* e = strchr(s, '/');
        const int l = e ? (int)(e - s) : (int)strlen(s);
        o += (size_t)snprintf(out + o, n - o, "  \xe2\x80\xba  %.*s", l, s);
        s = e ? e + 1 : s + l;
    }
}

static const char* plural(uint64_t n, const char* one, const char* many) { return n == 1 ? one : many; }

// ---------------------------------------------------------------- jobs
typedef struct {
    PadState* pad;
    u64 last, start;
    int cancel;
    int move;
    const char* dest;
    Touch touch;
    int spin;
    uint64_t file_epoch;
    u64 skip_at;
    int skip_armed, finger_off, skip_source, skip_sent;
} Prog;

static int progress(void* ctx, const CopyProgress* p) {
    Prog* g = ctx;
    if (!loop_ok()) g->cancel = 1;
    padUpdate(g->pad);
    if (padGetButtonsDown(g->pad) & HidNpadButton_B) g->cancel = 1;
    int tx = 0, ty = 0;
    if (touch_tap(&g->touch, &tx, &ty) && ui_hit_card(tx, ty) == (u64)HidNpadButton_B) g->cancel = 1;
    const u64 now = armGetSystemTick();
    const int held_y = !!(padGetButtons(g->pad) & HidNpadButton_Y);
    const int new_file = g->file_epoch != p->file_epoch;
    if (new_file) {
        g->file_epoch = p->file_epoch;
        g->skip_armed = !held_y;
        g->finger_off = g->touch.down;
        g->skip_source = g->skip_sent = 0;
    }
    float skip_ring = 0;
    int action = g->cancel ? COPY_STOP : 0;
    if (!action && !g->move && p->skip_allowed && !p->skip_pending && !g->skip_sent) {
        if (!held_y) g->skip_armed = 1;
        if (!g->touch.down) g->finger_off = 0;
        const int finger = g->touch.down && g->touch.armed && !g->finger_off &&
                           ui_hit_card(g->touch.x, g->touch.y) == (u64)HidNpadButton_Y;
        if (g->touch.down && !finger) g->finger_off = 1;
        const int pressing = held_y && g->skip_armed ? 1 : finger ? 2 : 0;
        if (pressing != g->skip_source) g->skip_source = pressing, g->skip_at = now;
        if (pressing) {
            const u64 ns = armTicksToNs(now - g->skip_at);
            if (ns >= HOLD_NS) action = COPY_SKIP_CHECK, g->skip_sent = 1;
            else skip_ring = (float)((double)ns / HOLD_NS);
        }
    }
    if (armTicksToNs(now - g->last) < 150000000ULL && !action && !new_file) return 0;
    g->last = now;
    if (!g_cv.px) return g->cancel;
    // per phase (copy = source read + sha256 + destination write; verify = read-back + sha256), as 4.1.0
    UiProgress u = {.move = g->move, .dest = g->dest, .file = p->src ? path_base(p->src) : "", .cancel_bit = HidNpadButton_B};
    u.file_done = p->file_done, u.file_size = p->file_size, u.done = p->done_bytes, u.total = p->total_bytes;
    u.files_done = p->files_done, u.files_total = p->files_total, u.verifying = p->verifying, u.cancelling = g->cancel;
    u.skip_bit = !g->move && p->skip_allowed ? HidNpadButton_Y : 0;
    u.skip_ring = skip_ring;
    u.skip_pending = !g->move && (p->skip_pending || g->skip_sent);
    if (g->cancel) u.spin = g->spin++;    // Stop registered: this very frame shows "Stopping…"
    u.copy_rate = p->copy_ns ? p->copy_bytes / (p->copy_ns / 1e9) : 0;
    u.verify_rate = p->verify_ns ? p->verify_bytes / (p->verify_ns / 1e9) : 0;
    u.eta_s = -1;
    const double secs = armTicksToNs(now - g->start) / 1e9;
    if (u.copy_rate > 0 && secs > 1.5) {
        const double rc = p->total_bytes > p->done_bytes ? (double)(p->total_bytes - p->done_bytes) : 0;
        const uint64_t checked = p->verify_bytes + p->verify_skipped_bytes;
        const double rv = p->total_bytes > checked ? (double)(p->total_bytes - checked) : 0;
        u.eta_s = rc / u.copy_rate + rv / (u.verify_rate > 0 ? u.verify_rate : u.copy_rate);
    }
    memcpy(g_cv.px, g_back.px, sizeof(uint32_t) * UI_W * UI_H);
    ui_draw_progress(&g_cv, &u);
    present();
    return action;
}

// The sources of an action: the marked entries of the active pane, else the highlighted one.
static int sources(const Pane* p, char (*buf)[PATH_LIMIT], const char** out, int max) {
    if (p->usb && p->vlist) return 0;
    int n = 0;
    for (int i = 0; i < p->n && n < max; i++)
        if (p->e[i].marked && !path_join(buf[n], PATH_LIMIT, p->path, p->e[i].name)) out[n] = buf[n], n++;
    if (n == 0 && p->sel < p->n && !path_join(buf[0], PATH_LIMIT, p->path, p->e[p->sel].name)) out[0] = buf[0], n = 1;
    return n;
}

static void check_drive(void) {
    Usbfs2Drive d;
    usbfs2_drive(&d);
    if (d.write_failed || d.dead) {
        if (!g_usb_error) note("USB drive error: %s. Writes stopped; nothing is retried (unplug + re-plug the drive).",
                               d.dead ? "the drive stopped answering (unplugged?)" : "a write failed");
        g_usb_error = 1;
    }
}

static char (*g_srcbuf)[PATH_LIMIT];

static void cut_clear(const char* why) {
    if (!g_ncut) return;
    note("move within the drive: stopped (%s), nothing moved", why);
    g_ncut = 0;
}

// usbfs2_poll() reported a change: a drive was removed (or failed and was released), or a new one was connected.
static void usb_changed(void) {
    Usbfs2Drive d;
    usbfs2_drive(&d);
    const int k = usb_volumes();
    Pane* u = &g_pane[1];
    if (d.attached && !d.dead && d.mounts != g_mounts_seen) {
        g_mounts_seen = d.mounts;
        g_usb_error = 0;
        drive_name(&d);
        if (k > 0) note("USB drive connected: %s %s, %d volume(s)%s", d.vendor, d.product, k,
                        d.capped ? " (only the first 2 TiB usable)" : "");
        else note("USB drive connected: %s %s, but no FAT/exFAT volume (not supported)", d.vendor, d.product);
        if (k > 0) toast(UI_TOAST_USB_IN, "%s connected", g_drive_name[0] ? g_drive_name : "USB drive");
        else toast(UI_TOAST_WARN, "Drive connected, but no FAT32 or exFAT on it");
        say("%s", g_toast);
        snprintf(u->path, sizeof(u->path), "ums0:/");
    } else if (!d.attached) {
        note("USB drive removed%s. Plug a drive in to go on (drive %u of at most 32 this run).",
             g_usb_error ? " (after an error)" : "", (unsigned)d.attaches);
        toast(UI_TOAST_USB_OUT, "USB drive unplugged"), say("USB drive unplugged");
        g_usb_error = 0;
    } else {
        check_drive();
    }
    u->vlist = 0;
    for (int i = 0; i < u->n; i++) u->e[i].marked = 0;
    pane_reload(u, 0);
    if (g_ncut && g_cut_root != ROOT_SD) cut_clear("the USB drive changed");
}

#ifdef USBFS2_STAGE_TIMING
static void log_usb_write_timing(const Usbfs2TimingSnapshot* m, uint64_t file_bytes, int rc, uint64_t unverified) {
    note("USB write timing: copy rc=%d, unverified=%llu, file bytes=%llu", rc,
         (unsigned long long)unverified, (unsigned long long)file_bytes);
    for (unsigned i = USBFS2_TIMING_WRITE_SMALL; i <= USBFS2_TIMING_WRITE_16K; ++i) {
        note("USB write %s: phase counts %llu/%llu/%llu; device bytes %llu; command/data/status ns %llu/%llu/%llu",
             i == USBFS2_TIMING_WRITE_16K ? "16K" : "small",
             (unsigned long long)m->bucket[i].command_count, (unsigned long long)m->bucket[i].data_count,
             (unsigned long long)m->bucket[i].status_count, (unsigned long long)m->bucket[i].data_bytes,
             (unsigned long long)armTicksToNs(m->bucket[i].command_ticks),
             (unsigned long long)armTicksToNs(m->bucket[i].data_ticks),
             (unsigned long long)armTicksToNs(m->bucket[i].status_ticks));
    }
}
#endif

// X (copy) and ZL (move: copy + verify, then each source file deleted; emptied source folders removed).
static void do_cut(void);

// 5.4.0: a move can also go to another folder on the same drive (picked by browsing, then ZL): when every item may
// be moved (path_deletable) and the drive is fine.
static int can_pick_here(const Pane* s) {
    if ((s->usb && (s->vlist || g_usb_error)) || s->sel >= s->n) return 0;
    char cp[PATH_LIMIT];
    int nmark = 0;
    for (int i = 0; i < s->n; i++)
        if (s->e[i].marked) {
            nmark++;
            if (path_join(cp, sizeof(cp), s->path, s->e[i].name) || !path_deletable(cp)) return 0;
        }
    return nmark || (!path_join(cp, sizeof(cp), s->path, s->e[s->sel].name) && path_deletable(cp));
}

// 5.4.0: the move can't go to the other side (why), but it can go to another folder here: offer only that.
static void move_here_only(PadState* pad, const Pane* s, const char* why) {
    char ct[NAME_LIMIT + 32], b1[96];
    int nmark = 0;
    for (int i = 0; i < s->n; i++) nmark += s->e[i].marked;
    if (nmark > 1) snprintf(ct, sizeof(ct), "Move %d items?", nmark);
    else snprintf(ct, sizeof(ct), "Move %s?", nmark ? "the selected item" : s->e[s->sel].name);
    snprintf(b1, sizeof(b1), "You can still put it in another folder on %s.", s->usb ? "the USB drive" : "the microSD");
    UiCard k = {.kind = UI_CARD_INFO, .title = ct};
    k.line[k.nline++] = why, k.line[k.nline++] = b1;
    k.btn[k.nbtn++] = (UiButton){HidNpadButton_Y, "Pick another folder", UI_G_Y, NULL, 0};
    k.btn[k.nbtn++] = (UiButton){HidNpadButton_B, "Cancel", UI_G_B, NULL, 0};
    if (ask(pad, &k) & HidNpadButton_Y) do_cut();
    else note("move cancelled");
}

static void do_transfer(PadState* pad, int move) {
    Pane* s = &g_pane[g_act];
    Pane* t = &g_pane[!g_act];
    const char* what = move ? "move" : "copy";
    if (g_sha_bad) {
        note("%s refused: hash self-test failed: copying disabled", what);
        return;
    }
    if (!g_fb_ok) {
        note("%s refused: no picture (framebuffer rc=0x%08x): the confirm card could not be seen", what, g_fb_rc);
        return;
    }
    const int here_ok = move && can_pick_here(s);    // 5.4.0: may also go to another folder on this drive
    if (t->usb && (t->vlist || usb_volumes() <= 0) && here_ok) {
        note("move: no USB folder open in the other pane: only a move within the drive is offered");
        move_here_only(pad, s, usb_volumes() > 0 ? "To move it to USB, open a USB folder first." : "No USB drive to move it to.");
        return;
    }
    if (t->usb && (t->vlist || usb_volumes() <= 0)) {
        note("%s: open a folder of a USB volume in the other pane first", what);
        toast(UI_TOAST_INFO, "Open a USB folder first"), say("Open a USB folder first");
        return;
    }
    if (t->usb && g_usb_error && here_ok) {
        note("move: the USB drive failed earlier: only a move within the drive is offered");
        move_here_only(pad, s, "The USB drive failed. Unplug it and plug it back in to move things there.");
        return;
    }
    if ((t->usb || (move && s->usb)) && g_usb_error) {
        note("%s: the USB drive failed earlier; no further writes (unplug it and plug it in again)", what);
        toast(UI_TOAST_WARN, "The drive failed. Unplug it and plug it back in.");
        return;
    }
    const char* src[COPY_MAX_SOURCES];
    const int n = sources(s, g_srcbuf, src, COPY_MAX_SOURCES);
    if (n == 0) {
        note("%s: nothing selected", what);
        toast(UI_TOAST_INFO, "Nothing selected");
        return;
    }
    CopyPlan plan;
    char err[PATH_LIMIT + 128];
    const char* dest = t->usb ? "USB" : "microSD";
    note("%s: checking %d item(s) -> %s ...", what, n, t->path);
    {
        char bt[96];
        snprintf(bt, sizeof(bt), "Sizing up %d %s" "\xe2\x80\xa6", n, plural((uint64_t)n, "item", "items"));
        const UiCard busy = {.kind = UI_CARD_BUSY, .title = bt, .nline = 0};
        show_card(&busy);
    }
    if (move ? move_plan(FS, src, n, t->path, &plan, err, sizeof(err)) : copy_plan(FS, src, n, t->path, &plan, err, sizeof(err))) {
        note("%s refused: %s", what, err);
        if (here_ok) {
            char why[PATH_LIMIT + 200];
            snprintf(why, sizeof(why), "Can't move it to %s: %s", dest, plain(err));
            move_here_only(pad, s, why);
        } else {
            error_card(pad, move ? "Can't move that" : "Can't copy that", err, "Nothing changed.");
        }
        return;
    }
    // the 4.x confirm lines, still logged word for word
    char l1[96], l2[96], l3[96], a[24], b[24];
    fmt_size(a, sizeof(a), plan.bytes);
    fmt_size(b, sizeof(b), plan.free_bytes);
    snprintf(l1, sizeof(l1), "%s %llu files, %llu new folders, %s (free there: %s)", move ? "Move" : "Copy",
             (unsigned long long)plan.files, (unsigned long long)plan.dirs, a, b);
    snprintf(l2, sizeof(l2), "to %s%s", t->path, move ? "; each source deleted after its verify" : "");
    if (move && plan.dst_no_flush)
        snprintf(l2, sizeof(l2), "drive can't confirm writes: COPY only, originals kept");
    if (move && plan.dst_no_flush)
        snprintf(l3, sizeof(l3), "%llu already there: kept (drive can't confirm writes)", (unsigned long long)plan.skip_files);
    else if (move)
        snprintf(l3, sizeof(l3), "%llu already there: same size+sha256 -> source deleted, else kept",
                 (unsigned long long)plan.skip_files);
    else
        snprintf(l3, sizeof(l3), "%llu files already there are skipped (never overwritten)", (unsigned long long)plan.skip_files);
    const char* title = move ? (n == 1 ? "Move this item?" : "Move the marked items?")
                             : (n == 1 ? "Copy this item?" : "Copy the marked items?");
    log_line(title), log_line(l1), log_line(l2), log_line(l3);
    // the card: the same facts, plainly
    const int no_flush = move && plan.dst_no_flush;
    char ct[PATH_LIMIT], c1[PATH_LIMIT + 72], c2[160], c3[120], sz[24], fr[24], where[PATH_LIMIT + 64];
    ui_fmt_size(sz, sizeof(sz), plan.bytes);
    ui_fmt_size(fr, sizeof(fr), plan.free_bytes);
    if (n == 1) snprintf(ct, sizeof(ct), "%s %s to %s?", move ? "Move" : "Copy", path_base(src[0]), dest);
    else snprintf(ct, sizeof(ct), "%s %d items to %s?", move ? "Move" : "Copy", n, dest);
    place(where, sizeof(where), t->path);
    snprintf(c1, sizeof(c1), "Into %s", where);
    if (plan.dirs)
        snprintf(c2, sizeof(c2), "%llu %s \xc2\xb7 %llu %s \xc2\xb7 %s  (%s free)", (unsigned long long)plan.files,
                 plural(plan.files, "file", "files"), (unsigned long long)plan.dirs, plural(plan.dirs, "folder", "folders"), sz, fr);
    else
        snprintf(c2, sizeof(c2), "%llu %s \xc2\xb7 %s  (%s free)", (unsigned long long)plan.files, plural(plan.files, "file", "files"),
                 sz, fr);
    UiCard card = {.kind = move ? UI_CARD_MOVE : UI_CARD_COPY, .title = ct, .nline = 0, .nbtn = here_ok ? 3 : 2, .hold = 1};
    card.line[card.nline++] = c1;
    card.line[card.nline++] = c2;
    if (plan.skip_files && move && !no_flush)
        snprintf(c3, sizeof(c3), "%llu already there \xc2\xb7 identical: original deleted, others kept", (unsigned long long)plan.skip_files);
    else
        snprintf(c3, sizeof(c3), "%llu existing %s skipped", (unsigned long long)plan.skip_files, plural(plan.skip_files, "file", "files"));
    if (plan.skip_files) card.line[card.nline++] = c3;
    if (move && !no_flush) card.line[card.nline++] = "Originals are deleted once their copies check out.";
    if (no_flush) {
        card.callout = "This drive can't confirm writes, so your originals stay on the microSD.";
    }
    card.btn[0] = (UiButton){HidNpadButton_A, move ? (no_flush ? "Copy only" : "Move") : "Copy", UI_G_A, NULL, 0};
    card.btn[1] = (UiButton){HidNpadButton_B, "Back", UI_G_B, NULL, 0};
    if (here_ok)    // 5.4.0: or to another folder on this drive (picked by browsing; a rename, no copy)
        card.btn[1] = (UiButton){HidNpadButton_Y, s->usb ? "Another USB folder" : "Another microSD folder", UI_G_Y, NULL, 0},
        card.btn[2] = (UiButton){HidNpadButton_B, "Back", UI_G_B, NULL, 0};
    card.hint = move && !no_flush ? "Hold A to move" : "Hold A to copy";
    say(move ? "Nothing moved" : "Nothing copied");    // what stays on the status line when the card is declined
    const u64 ans = ask(pad, &card);
    if (here_ok && (ans & HidNpadButton_Y)) {
        say("%s", "");
        do_cut();
        return;
    }
    if (!(ans & HidNpadButton_A)) {
        note("%s cancelled", what);
        return;
    }
    Prog g = {.pad = pad, .start = armGetSystemTick(), .move = move, .dest = dest};
    touch_begin(&g.touch);
    backdrop();
#ifdef USBFS2_STAGE_TIMING
    const bool sample_write = !move && !s->usb && t->usb;
#ifdef USB_WRITE_TIMING_CONTROL
    const bool enable_timing = false;
#else
    const bool enable_timing = sample_write;
#endif
    Usbfs2TimingSnapshot snap0, snap1, delta;
    if (sample_write) {
        usbfs2_timing_snapshot(&snap0);
        usbfs2_timing_set_enabled(enable_timing);
    }
#endif
    CopyResult res;
    const int rc = move ? move_run(FS, src, n, t->path, progress, &g, engine_log, NULL, &res, err, sizeof(err))
                        : copy_run(FS, src, n, t->path, progress, &g, engine_log, NULL, &res, err, sizeof(err));
    const double secs = armTicksToNs(armGetSystemTick() - g.start) / 1e9;
#ifdef USBFS2_STAGE_TIMING
    if (sample_write) {
        usbfs2_timing_set_enabled(false);
        usbfs2_timing_snapshot(&snap1);
        usbfs2_timing_delta(&delta, &snap0, &snap1);
        note("USB phase timing %s", enable_timing ? "on" : "off");
        log_usb_write_timing(&delta, res.b_dst_write, rc, res.unverified);
    }
#endif
    fmt_size(a, sizeof(a), res.bytes);
    if (res.shared_twins)
        note("repaired %llu file(s) left doubly named by an earlier cut copy (see the log)", (unsigned long long)res.shared_twins);
    if (res.skip_parts)
        note("WARNING: %llu file(s) not copied: a \"<name>.ucpart\" not made by this session is in the way (see the log)",
             (unsigned long long)res.skip_parts);
    if (res.skip_differs)
        note("WARNING: %llu existing file(s) differ in size from the source and were NOT overwritten (see the log)",
             (unsigned long long)res.skip_differs);
    if (rc == 0 && res.unverified)
        note("copied %llu files; %llu NOT VERIFIED (check skipped by user)",
             (unsigned long long)res.files, (unsigned long long)res.unverified);
    else if (rc == 0)
        note("copied + verified %llu files (%s) in %.1f s, %llu folders created, %llu skipped",
             (unsigned long long)res.files, a, secs, (unsigned long long)res.dirs, (unsigned long long)res.skip_files);
    else if (rc == 1)
        note("%s cancelled: %llu files done (%s); the unfinished file was removed", what, (unsigned long long)res.files, a);
    else
        note("%s STOPPED after %llu files: %.60s", move ? "MOVE" : "COPY", (unsigned long long)res.files, err);
    if (rc < 0 && strlen(err) > 60) note("  %.76s", err + 60);
    note("copy %.1f MiB/s (%.3f s), read-back %.1f MiB/s (%.3f s), SD writer starts %llu, reader starts %llu",
         res.ns_copy_wall ? res.b_dst_write / 1048576.0 / (res.ns_copy_wall / 1e9) : 0.0,
         res.ns_copy_wall / 1e9,
         res.ns_verify_wall ? res.b_verify_read / 1048576.0 / (res.ns_verify_wall / 1e9) : 0.0,
         res.ns_verify_wall / 1e9, (unsigned long long)res.overlap_files, (unsigned long long)res.sd_reader_files);
    if (move)
        note("move: %llu source files deleted, %llu kept at the source; %llu source folders removed, %llu kept",
             (unsigned long long)res.moved, (unsigned long long)res.src_kept, (unsigned long long)res.src_dirs_removed,
             (unsigned long long)res.src_dirs_kept);
    if (move && res.src_no_flush)
        note("move: %llu sources KEPT: the USB drive cannot confirm writes reach its medium (no SYNCHRONIZE CACHE)",
             (unsigned long long)res.src_no_flush);
    check_drive();
    for (int i = 0; i < s->n; i++) s->e[i].marked = 0;
    pane_reload(&g_pane[0], 1);
    pane_reload(&g_pane[1], 1);
    char ok[24], dur[32], spd[24];
    ui_fmt_size(ok, sizeof(ok), res.bytes);
    ui_fmt_dur(dur, sizeof(dur), secs);
    ui_fmt_size(spd, sizeof(spd), secs > 0.05 ? (uint64_t)(res.bytes / secs) : 0);
    const char* did = move ? "Moved" : "Copied";
    if (rc == 0 && res.files == 0)
        say("Nothing new to %s: %llu already there", move ? "move" : "copy", (unsigned long long)res.skip_files);
    else if (rc == 0 && res.unverified)
        say("Copied %llu %s \xc2\xb7 %llu not verified", (unsigned long long)res.files,
            plural(res.files, "file", "files"), (unsigned long long)res.unverified);
    else if (rc == 0)
        say("%s %llu %s in %s \xc2\xb7 %s/s", did, (unsigned long long)res.files, plural(res.files, "file", "files"), dur, spd);
    else
        say("%s %s after %llu %s", move ? "Move" : "Copy", rc == 1 ? "cancelled" : "stopped", (unsigned long long)res.files,
            plural(res.files, "file", "files"));
    if (res.unverified)
        toast(UI_TOAST_WARN, "%llu copied %s not verified", (unsigned long long)res.unverified,
              plural(res.unverified, "file", "files"));
    else if (rc == 0 && (res.skip_parts || res.skip_differs))
        toast(UI_TOAST_WARN, "Done, with some files skipped (see the log)");
    else if (rc == 0 && move && res.src_kept)
        toast(UI_TOAST_OK, "Copied %llu %s \xc2\xb7 %s \xc2\xb7 %llu %s kept", (unsigned long long)res.files,
              plural(res.files, "file", "files"), ok, (unsigned long long)res.src_kept, plural(res.src_kept, "original", "originals"));
    else if (rc == 0)
        toast(UI_TOAST_OK, "%s %llu %s \xc2\xb7 %s", did, (unsigned long long)res.files, plural(res.files, "file", "files"), ok);
    else if (rc == 1)
        toast(UI_TOAST_INFO, "%s cancelled \xc2\xb7 partial file removed", move ? "Move" : "Copy");
    if (rc < 0) {
        char done[160];
        snprintf(done, sizeof(done), "%llu %s made it before the stop. %s", (unsigned long long)res.files,
                 plural(res.files, "file", "files"), move ? "Everything not moved is still where it was." : "The rest wasn't touched.");
        error_card(pad, move ? "Move stopped" : "Copy stopped", err, done);
    }
}

static void do_delete(PadState* pad) {
    Pane* p = &g_pane[g_act];
    if (!g_fb_ok) {
        note("delete refused: no picture (framebuffer rc=0x%08x): the confirm card could not be seen", g_fb_rc);
        return;
    }
    if (p->usb && g_usb_error) {
        note("delete: the USB drive failed earlier; no further writes (unplug it and plug it in again)");
        toast(UI_TOAST_WARN, "The drive failed. Unplug it and plug it back in.");
        return;
    }
    const char* src[COPY_MAX_SOURCES];
    const int n = sources(p, g_srcbuf, src, COPY_MAX_SOURCES);
    if (n == 0) {
        note("delete: nothing selected");
        toast(UI_TOAST_INFO, "Nothing selected");
        return;
    }
    uint64_t files = 0, dirs = 0, bytes = 0;
    char err[PATH_LIMIT + 128];
    if (delete_plan(FS, src, n, &files, &dirs, &bytes, err, sizeof(err))) {
        note("delete refused: %s", err);
        error_card(pad, "Can't delete that", err, "Nothing deleted.");
        return;
    }
    char ct[PATH_LIMIT], c1[160], c2[PATH_LIMIT + 72], a[24], where[PATH_LIMIT + 64];
    ui_fmt_size(a, sizeof(a), bytes);
    if (n == 1) snprintf(ct, sizeof(ct), "Delete %s?", path_base(src[0]));
    else snprintf(ct, sizeof(ct), "Delete %d items?", n);
    snprintf(c1, sizeof(c1), "%llu %s, %llu %s \xc2\xb7 %s", (unsigned long long)files, plural(files, "file", "files"),
             (unsigned long long)dirs, plural(dirs, "folder", "folders"), a);
    place(where, sizeof(where), p->path);
    snprintf(c2, sizeof(c2), "From %s", where);
    UiCard card = {.kind = UI_CARD_DELETE, .title = ct, .nline = 2, .nbtn = 2, .hold = 1};
    card.line[0] = c1, card.line[1] = c2;
    card.btn[0] = (UiButton){HidNpadButton_Y, "Delete", UI_G_Y, NULL, 0};
    card.btn[1] = (UiButton){HidNpadButton_B, "Keep it", UI_G_B, NULL, 0};
    card.focus = 1;    // 5.4.0: the highlight starts on "Keep it": move right to Delete, then hold A
    card.hint = "Hold A to delete";
    say("Nothing deleted");    // what stays on the status line when the card is declined
    if (!(ask(pad, &card) & HidNpadButton_Y)) {
        note("delete cancelled");
        return;
    }
    {    // delete_tree has no progress callback (it cannot be stopped): say what is happening while it runs
        char bt[PATH_LIMIT + 16];
        if (n == 1) snprintf(bt, sizeof(bt), "Deleting %s" "\xe2\x80\xa6", path_base(src[0]));
        else snprintf(bt, sizeof(bt), "Deleting %d items" "\xe2\x80\xa6", n);
        const UiCard busy = {.kind = UI_CARD_BUSY, .title = bt, .nline = 0};
        show_card(&busy);
    }
    const int rc = delete_tree(FS, src, n, engine_log, NULL, err, sizeof(err));
    if (rc == 0) note("deleted %llu files and %llu folders", (unsigned long long)files, (unsigned long long)dirs);
    else note("DELETE STOPPED: %.66s", err);
    check_drive();
    pane_reload(p, 1);
    char gone[PATH_LIMIT + 16];
    if (n == 1) snprintf(gone, sizeof(gone), "Deleted %s", path_base(src[0]));
    else snprintf(gone, sizeof(gone), "Deleted %d items", n);
    if (rc == 0) toast(UI_TOAST_OK, "%s", gone), say("%s", gone);
    else say("Delete stopped"), error_card(pad, "Delete stopped", err, "Whatever wasn't deleted yet is still there.");
}

// Selects the entry called name in p and scrolls it into view.
static void select_name(Pane* p, const char* name) {
    for (int i = 0; i < p->n; i++)
        if (!strcmp(p->e[i].name, name)) p->sel = i;
    if (p->sel < p->top || p->sel >= p->top + LIST_ROWS) p->top = p->sel > LIST_ROWS / 2 ? p->sel - LIST_ROWS / 2 : 0;
}

// One log line per keyboard use: what it returned.
static void log_osk(const char* what, int k, uint32_t krc) { note("keyboard (%s): result %d rc=0x%08x", what, k, (unsigned)krc); }

// 5.4.0: the keyboard could not be shown (the log has its result).
static void no_keyboard(PadState* pad, uint32_t krc) {
    char l2[48];
    snprintf(l2, sizeof(l2), "Keyboard result 0x%08x", (unsigned)krc);
    UiCard k = {.kind = UI_CARD_ERROR, .title = "The keyboard didn't open", .nline = 2, .nbtn = 1};
    k.line[0] = "There's no way to type a name right now. Nothing changed.";
    k.line[1] = l2;
    k.btn[0] = (UiButton){HidNpadButton_A, "OK", UI_G_A, NULL, 0};
    (void)ask(pad, &k);
}

// 5.4.0: the name is typed on the system keyboard (the next free "New folder" name filled in). If the keyboard can't be
// shown, that suggested name is used as before.
static void do_mkdir(PadState* pad) {
    Pane* p = &g_pane[g_act];
    if ((p->usb && (p->vlist || usb_volumes() <= 0)) || (p->usb && g_usb_error)) {
        note("new folder: no usable USB folder here");
        toast(UI_TOAST_INFO, "No folders here");
        return;
    }
    char made[PATH_LIMIT], err[PATH_LIMIT + 64], sug[32], name[1024];
    if (folder_suggest(FS, p->path, sug, sizeof(sug))) snprintf(sug, sizeof(sug), "New folder");
    uint32_t krc = 0;
    const int k = osk_text("New folder", "Folder name", sug, "Create", name, sizeof(name), &krc);
    log_osk("new folder", k, krc);
    if (k == OSK_CANCELLED) {
        note("new folder: keyboard closed, nothing made");
        say("No folder made");
        return;
    }
    int rc;
    if (k == OSK_UNAVAILABLE) {
        note("new folder: keyboard unavailable (rc=0x%08x), using the next free \"New folder\" name", (unsigned)krc);
        rc = make_folder(FS, p->path, made, sizeof(made), err, sizeof(err));
    } else {
        rc = make_folder_named(FS, p->path, name, made, sizeof(made), err, sizeof(err));
    }
    if (rc) note("new folder refused: %s", err);
    else note("created %s", made);
    check_drive();
    pane_reload(p, 1);
    if (rc) {
        error_card(pad, "Can't make that folder", err, "Nothing changed.");
        return;
    }
    select_name(p, path_base(made));
    toast(UI_TOAST_OK, "Created %s", path_base(made)), say("Created %s", path_base(made));
}

// 5.4.0: renames the highlighted file or folder; the new name is typed on the system keyboard.
static void do_rename(PadState* pad) {
    Pane* p = &g_pane[g_act];
    if (p->sel >= p->n || (p->usb && (p->vlist || g_usb_error))) return;
    char src[PATH_LIMIT], out[PATH_LIMIT], err[PATH_LIMIT + 128], name[1024];
    if (path_join(src, sizeof(src), p->path, p->e[p->sel].name)) {
        note("rename: path too long");
        say("That path is too long");
        return;
    }
    uint32_t krc = 0;
    const int k = osk_text("Rename", p->e[p->sel].is_dir ? "Folder name" : "File name", path_base(src), "Rename", name,
                           sizeof(name), &krc);
    log_osk("rename", k, krc);
    if (k == OSK_CANCELLED) {
        note("rename: keyboard closed, nothing renamed");
        say("Nothing renamed");
        return;
    }
    if (k == OSK_UNAVAILABLE) {
        note("rename: keyboard unavailable (rc=0x%08x)", (unsigned)krc);
        no_keyboard(pad, krc);
        return;
    }
    const int rc = rename_entry(FS, src, name, out, sizeof(out), err, sizeof(err));
    if (rc) note("rename refused: %s", err);
    else note("renamed %s -> %s", src, out);
    check_drive();
    pane_reload(p, 1);
    if (rc) {
        error_card(pad, "Can't rename that", err, "Nothing changed.");
        return;
    }
    select_name(p, path_base(out));
    if (!strcmp(src, out)) say("Name unchanged");
    else toast(UI_TOAST_OK, "Renamed to %s", path_base(out)), say("Renamed to %s", path_base(out));
}

// 5.4.0: the items of the active pane picked for a move within its drive.
static void do_cut(void) {
    Pane* p = &g_pane[g_act];
    const char* src[COPY_MAX_SOURCES];
    const int n = sources(p, g_cut, src, COPY_MAX_SOURCES);
    if (n <= 0) return;
    g_ncut = n, g_cut_root = path_root(p->path);
    for (int i = 0; i < p->n; i++) p->e[i].marked = 0;
    if (n == 1) snprintf(g_cut_msg, sizeof(g_cut_msg), "Moving %s \xc2\xb7 open the folder it goes to, then ZL", path_base(g_cut[0]));
    else snprintf(g_cut_msg, sizeof(g_cut_msg), "Moving %d items \xc2\xb7 open the folder they go to, then ZL", n);
    note("move within the drive: %d item(s) picked, first %s", n, g_cut[0]);
}

// 5.4.0: puts the picked items into the active pane's folder (renames on the same drive).
static void do_put(PadState* pad) {
    Pane* p = &g_pane[g_act];
    const char* src[COPY_MAX_SOURCES];
    for (int i = 0; i < g_ncut; i++) src[i] = g_cut[i];
    char err[PATH_LIMIT + 128];
    int moved = 0;
    const int rc = move_within(FS, src, g_ncut, p->path, &moved, err, sizeof(err));
    const int n = g_ncut;
    char first[NAME_LIMIT + 1];
    snprintf(first, sizeof(first), "%s", path_base(g_cut[0]));
    if (rc) note("move within the drive: %d of %d moved, then: %s", moved, n, err);
    else note("move within the drive: %d item(s) -> %s", n, p->path);
    check_drive();
    pane_reload(p, 1);
    if (rc && moved == 0) {    // nothing moved (e.g. the wrong folder): the items stay picked
        error_card(pad, "Can't move that here", err, "Nothing moved. Open another folder and press ZL, or stop moving.");
        return;
    }
    g_ncut = 0;
    if (rc) {
        char done[96];
        snprintf(done, sizeof(done), "%d of %d moved; the rest are still where they were.", moved, n);
        error_card(pad, "Move stopped", err, done);
        return;
    }
    select_name(p, first);
    if (n == 1) toast(UI_TOAST_OK, "Moved %s", first), say("Moved %s", first);
    else toast(UI_TOAST_OK, "Moved %d items", n), say("Moved %d items", n);
}

// 5.4.0: Y opens a small card: Y again = a new folder here, X = rename the highlighted entry (when it may be renamed),
// B = cancel. (Moving is ZL's.)
static void do_name_menu(PadState* pad) {
    Pane* p = &g_pane[g_act];
    if (!g_fb_ok) {
        note("new folder / rename refused: no picture (framebuffer rc=0x%08x): the card could not be seen", g_fb_rc);
        return;
    }
    if (!pane_writable(p)) {
        note("new folder / rename: no usable USB folder here");
        toast(UI_TOAST_INFO, "No folders here");
        return;
    }
    char cp[PATH_LIMIT], where[PATH_LIMIT + 64], l1[PATH_LIMIT + 80], l2[PATH_LIMIT + 80];
    place(where, sizeof(where), p->path);
    const int can_rename = p->sel < p->n && !path_join(cp, sizeof(cp), p->path, p->e[p->sel].name) && path_deletable(cp);
    snprintf(l1, sizeof(l1), "New folder in %s", where);
    UiCard k = {.kind = UI_CARD_INFO, .title = can_rename ? "New folder or rename" : "New folder"};
    k.line[k.nline++] = l1;
    if (can_rename) snprintf(l2, sizeof(l2), "Rename %s", p->e[p->sel].name), k.line[k.nline++] = l2;
    k.btn[k.nbtn++] = (UiButton){HidNpadButton_Y, "New folder", UI_G_Y, NULL, 0};
    if (can_rename) k.btn[k.nbtn++] = (UiButton){HidNpadButton_X, "Rename", UI_G_X, NULL, 0};
    k.btn[k.nbtn++] = (UiButton){HidNpadButton_B, "Cancel", UI_G_B, NULL, 0};
    const u64 b = ask(pad, &k);
    if (b & HidNpadButton_Y) do_mkdir(pad);
    else if (can_rename && (b & HidNpadButton_X)) do_rename(pad);
    else note("new folder / rename: cancelled");
}

// 5.4.0: ZL while moving: put the picked items into the open folder (same drive), stop moving, or back.
static void do_put_menu(PadState* pad) {
    Pane* p = &g_pane[g_act];
    if (!g_fb_ok) {
        note("put here refused: no picture (framebuffer rc=0x%08x): the card could not be seen", g_fb_rc);
        return;
    }
    const int here = path_root(p->path) == g_cut_root && pane_writable(p);
    char what[NAME_LIMIT + 32], where[PATH_LIMIT + 64], l1[PATH_LIMIT + NAME_LIMIT + 160];
    if (g_ncut == 1) snprintf(what, sizeof(what), "%s", path_base(g_cut[0]));
    else snprintf(what, sizeof(what), "%d items", g_ncut);
    place(where, sizeof(where), p->path);
    if (here) snprintf(l1, sizeof(l1), "Into %s", where);
    else snprintf(l1, sizeof(l1), "%s %s on %s. Open a folder there to put %s.", what, g_ncut == 1 ? "is" : "are",
                  g_cut_root == ROOT_SD ? "the microSD" : "the USB drive", g_ncut == 1 ? "it" : "them");
    char title[NAME_LIMIT + 48];
    snprintf(title, sizeof(title), "Moving %s", what);
    UiCard k = {.kind = UI_CARD_INFO, .title = title};
    k.line[k.nline++] = l1;
    if (here) k.btn[k.nbtn++] = (UiButton){HidNpadButton_ZL, "Put here", UI_G_ZL, NULL, 0};
    k.btn[k.nbtn++] = (UiButton){HidNpadButton_Y, "Stop moving", UI_G_Y, NULL, 0};
    k.btn[k.nbtn++] = (UiButton){HidNpadButton_B, "Back", UI_G_B, NULL, 0};
    const u64 b = ask(pad, &k);
    if (here && (b & HidNpadButton_ZL)) do_put(pad);
    else if (b & HidNpadButton_Y) cut_clear("Stop moving"), say("Stopped moving; nothing moved");
}

static void open_entry(void) {
    Pane* p = &g_pane[g_act];
    if (p->sel >= p->n) return;
    Entry* e = &p->e[p->sel];
    if (p->usb && p->vlist) {
        snprintf(p->path, sizeof(p->path), "%s", e->name);
        p->vlist = 0;
        pane_reload(p, 0);
        return;
    }
    if (!e->is_dir) return;    // 5.4.0: A opens; ZR selects (files and folders)
    char np[PATH_LIMIT];
    if (path_join(np, sizeof(np), p->path, e->name)) {
        note("path too long");
        say("That path is too long to open");
        return;
    }
    snprintf(p->path, sizeof(p->path), "%s", np);
    pane_reload(p, 0);
}

static void go_back(void) {
    Pane* p = &g_pane[g_act];
    if (p->usb && p->vlist) return;
    if (path_is_root(p->path)) {
        if (p->usb && usb_volumes() > 1) {
            p->vlist = 1;
            pane_reload(p, 0);
        }
        return;
    }
    char old[PATH_LIMIT], np[PATH_LIMIT];
    snprintf(old, sizeof(old), "%s", p->path);
    if (path_parent(np, sizeof(np), p->path)) return;
    snprintf(p->path, sizeof(p->path), "%s", np);
    pane_reload(p, 0);
    for (int i = 0; i < p->n; i++)
        if (!strcmp(p->e[i].name, path_base(old))) p->sel = i;
    if (p->sel >= LIST_ROWS) p->top = p->sel - LIST_ROWS / 2;
}

static void move(int d) {
    Pane* p = &g_pane[g_act];
    if (p->n == 0) return;
    p->sel += d;
    if (p->sel < 0) p->sel = 0;
    if (p->sel >= p->n) p->sel = p->n - 1;
    if (p->sel < p->top) p->top = p->sel;
    if (p->sel >= p->top + LIST_ROWS) p->top = p->sel - LIST_ROWS + 1;
}

// Touch in the main view: a tap becomes the button it stands for (footer), picks a pane, selects a row, or (on the
// selected row of the active pane) A. A drag in a list scrolls it.
static Touch g_mt;
static u64 touch_main(int* redraw) {
    int tx = 0, ty = 0;
    if (touch_tap(&g_mt, &tx, &ty)) {
        *redraw = 1;
        const u64 f = ui_hit_footer(tx, ty);
        if (f) return f;
        int row = -1;
        const int pn = ui_hit_pane(tx, ty, &row);
        if (pn < 0) return 0;
        const int was = g_act == pn;
        g_act = pn;
        Pane* p = &g_pane[pn];
        const int i = p->top + row;
        if (row < 0 || i >= p->n) return 0;
        // a tap on the highlighted row: opens a folder (A), selects or unselects a file (ZR: 5.4.0, A only opens)
        if (was && i == p->sel) return p->e[i].is_dir || p->vlist ? HidNpadButton_A : HidNpadButton_ZR;
        p->sel = i;
        return 0;
    }
    if (g_mt.down && g_mt.moved && g_mt.armed) {
        int row = -1;
        const int pn = ui_hit_pane(g_mt.x0, g_mt.y0, &row);
        if (pn < 0 || row < 0) return 0;
        Pane* p = &g_pane[pn];
        if (g_mt.top0 < 0) g_mt.top0 = p->top;
        const int max = p->n > LIST_ROWS ? p->n - LIST_ROWS : 0;
        int top = g_mt.top0 - (g_mt.y - g_mt.y0) / 40;
        top = top < 0 ? 0 : top > max ? max : top;
        if (top != p->top) {
            p->top = top;
            if (p->sel < top) p->sel = top;
            if (p->sel >= top + LIST_ROWS) p->sel = top + LIST_ROWS - 1;
            *redraw = 1;
        }
    }
    return 0;
}

// A card with no buttons over the main view (or over the plain background before the panes exist).
static void splash(const char* title, const char* line, int kind) {
    if (!g_cv.px) return;
    UiCard k = {.kind = kind, .title = title, .nline = line ? 1 : 0, .line = {line}};
    if (g_pane[0].e && g_pane[1].e) backdrop();
    else ui_clear(&g_cv);
    ui_draw_card(&g_cv, &k);
    present();
}

// ---------------------------------------------------------------- startup / main
// libounce's default __appInit without its set:sys firmware query : sm, applet, hid, time,
// fs + the SD card (fsdevMountSdmc = fsOpenSdCardFileSystem). No other filesystem, no network service.
void __libnx_init_time(void);
void __libnx_init_cwd(void);
void __nx_win_init(void) __attribute__((weak));
extern u32 __nx_applet_type;

void __appInit(void) {
    if (R_FAILED(smInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_SM));
    if (R_FAILED(appletInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_AM));
    if ((s32)__nx_applet_type != (s32)AppletType_None && R_FAILED(hidInitialize()))
        diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_HID));
    if (R_FAILED(timeInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_Time));
    __libnx_init_time();
    if (R_FAILED(fsInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_FS));
    fsdevMountSdmc();
    __libnx_init_cwd();
    if (__nx_win_init) __nx_win_init();
}

static void usb_exit_once(void) {
    static int done;
    if (done) return;
    done = 1;
    usbfs2_exit();
}

int main(void) {
    const Result lock_rc = appletLockExit();
    // A HOME close then ends appletMainLoop() (a copy cancels, its .ucpart is removed, the drive is flushed and
    // unmounted) instead of killing the process mid-write; the system allows 15 s after the request.
    gfx_open();
    const int font_rc = ui_init();
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    open_log();
    g_srcbuf = calloc(COPY_MAX_SOURCES, PATH_LIMIT);
    g_cut = calloc(COPY_MAX_SOURCES, PATH_LIMIT);
    log_line("==== usbtool " APP_VERSION " start");
    // libounce aborts the process when hid refuses the touch screen: the line before it says where a death came from
    log_line("touch: hidInitializeTouchScreen");
    hidInitializeTouchScreen();
    note("appletLockExit rc=0x%08x%s", lock_rc, R_SUCCEEDED(lock_rc) ? "" : " (a HOME close may cut a copy)");
    note("USB Tool %s: log %s%s", APP_VERSION, LOG_PATH, g_log ? "" : " (NOT writable)");
    note("display: framebuffer %dx%d RGB565 rc=0x%08x%s, font %s", UI_W, UI_H, g_fb_rc, g_fb_ok ? "" : " (no picture)",
         font_rc ? "FAILED" : "ok");
    {    // before any job: both SHA-256 implementations against fixed vectors (copy + verify share the function)
        const int hw = sha_selftest(&kShaHw), sw = sha_selftest(&kShaSw);
        g_sha_bad = hw != 0 || sw != 0;
        note("sha256 self-test: hw %s, sw %s%s", hw ? "FAIL" : "ok", sw ? "FAIL" : "ok",
             g_sha_bad ? ": copying disabled" : "");
    }
    splash("Starting up" "\xe2\x80\xa6", NULL, UI_CARD_BUSY);
    atexit(usb_exit_once);
    int nv = -1;
    if (usbfs2_init(lib_log, 1) == 0) nv = usbfs2_mount();
    usbfs2_set_verbosity(0);
    if (nv > 0) {
        Usbfs2Drive d;
        usbfs2_drive(&d);
        g_mounts_seen = d.mounts;
        drive_name(&d);
        note("USB: %s %s, %d volume(s)%s", d.vendor, d.product, nv, d.capped ? " (only the first 2 TiB usable)" : "");
    } else if (nv == 0) {
        Usbfs2Drive d;
        usbfs2_drive(&d);
        g_mounts_seen = d.mounts;
        drive_name(&d);
        note("USB: drive found but no FAT/exFAT volume (NTFS/ext4/... are not supported)");
    } else {
        note("USB: no drive. Plug one in now; it is picked up within a second.");
    }
    if (!g_srcbuf || !g_cut) note("out of memory");
    pane_init(&g_pane[0], 0);
    pane_init(&g_pane[1], 1);
    if (!g_pane[0].e || !g_pane[1].e || !g_srcbuf || !g_cut) {
        splash("Out of memory", "Press HOME to close USB Tool.", UI_CARD_ERROR);
        svcSleepThread(3000000000ULL);
        usb_exit_once();
        gfx_close();
        appletUnlockExit();
        return 1;
    }
    if (g_sha_bad) toast(UI_TOAST_WARN, "Hash self-test failed. Copy and move are off.");
    if (nv > 0) say("Ready \xc2\xb7 %s", g_drive_name[0] ? g_drive_name : "USB drive");
    else if (nv == 0) say("Ready \xc2\xb7 the drive has no FAT32 or exFAT volume");
    else say("Ready \xc2\xb7 plug in a USB drive any time");
    if (!g_fb_ok) say("No picture");
    const u64 dirs = HidNpadButton_AnyUp | HidNpadButton_AnyDown;
    u64 rep_at = 0, poll_at = 0;
    int redraw = 1, quit = 0;
    while (!quit && loop_ok()) {
        padUpdate(&pad);
        const u64 down = padGetButtonsDown(&pad), held = padGetButtons(&pad);
        const u64 now = armTicksToNs(armGetSystemTick()) / 1000000ULL;
        u64 act = down;
        if (down & dirs) rep_at = now + 400;
        else if ((held & dirs) && now >= rep_at) act |= held & dirs, rep_at = now + 60;
        act |= touch_main(&redraw);
        if (now >= poll_at) {
            poll_at = now + 1000;
            if (usbfs2_poll()) {
                usb_changed();
                redraw = 1;
            }
        }
        if (g_toast_until && now >= g_toast_until) g_toast_until = 0, redraw = 1;
        if (act) redraw = 1;
        if (act & HidNpadButton_Plus) quit = 1;
        else if (act & HidNpadButton_AnyUp) move(-1);
        else if (act & HidNpadButton_AnyDown) move(1);
        else if (act & HidNpadButton_L) move(-LIST_ROWS);
        else if (act & HidNpadButton_R) move(LIST_ROWS);
        else if (act & HidNpadButton_AnyLeft) g_act = 0;
        else if (act & HidNpadButton_AnyRight) g_act = 1;
        else if (act & HidNpadButton_A) open_entry();
        else if (act & HidNpadButton_ZR) {
            Pane* p = &g_pane[g_act];
            if (p->sel < p->n && !(p->usb && p->vlist)) p->e[p->sel].marked = !p->e[p->sel].marked;    // 5.4.0: stays put
        } else if (act & HidNpadButton_B) go_back();
        else if (act & HidNpadButton_X) do_transfer(&pad, 0);
        else if (act & HidNpadButton_ZL) g_ncut ? do_put_menu(&pad) : do_transfer(&pad, 1);
        else if (act & HidNpadButton_Y) do_name_menu(&pad);
        else if (act & HidNpadButton_Minus) do_delete(&pad);
        if (redraw) {
            draw();
            redraw = 0;
        } else {
            svcSleepThread(16000000);    // nothing changed: no frame (input is still read ~60 times a second)
        }
    }
    note("exit: flushing and unmounting the USB drive...");
    splash("Closing" "\xe2\x80\xa6", "Flushing the USB drive.", UI_CARD_BUSY);
    Usbfs2Drive d;
    usbfs2_drive(&d);
    const int had = usb_volumes() > 0;
    const int urc = usbfs2_unmount();
    usb_exit_once();
    if (had) note(urc == 0 ? "USB drive flushed (SYNCHRONIZE CACHE) and unmounted: safe to unplug"
                           : "USB drive: the final flush FAILED or the drive was gone; check it on a PC");
    note("bye (%llu bytes written to USB in %llu WRITE(10)s, %llu cache flushes)", (unsigned long long)d.bytes_written,
         (unsigned long long)d.writes, (unsigned long long)d.syncs);
    if (!had) splash("Bye", NULL, UI_CARD_INFO);
    else if (urc == 0) splash("Safe to unplug", "Everything is on the drive.", UI_CARD_INFO);
    else splash("Check the drive on a computer", "The last flush failed, or the drive was already gone.", UI_CARD_ERROR);
    svcSleepThread(1500000000ULL);
    log_line("==== usbtool exit");
    if (g_log) fclose(g_log);
    gfx_close();
    appletUnlockExit();
    return 0;
}
