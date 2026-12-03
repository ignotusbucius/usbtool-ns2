// usbcopy 5.0 UI: software rendering of the whole screen (1280x720) into a CPU canvas. Pure: no file, no libnx, no
// engine call; main.c fills the view structs below from its panes and the engine's plans / progress, draws, and copies
// the canvas into the libounce framebuffer (ui_to_rgb565). The host preview (test/ui_test.c --preview) runs the same
// main.c + ui.c and writes the frames as PNG files (ui-preview/).
#pragma once
#include <stddef.h>
#include <stdint.h>

#define UI_W 1280
#define UI_H 720
#define UI_LIST_ROWS 10    // file rows per pane (L / R page by this)

typedef struct {
    uint32_t* px;          // 0x00RRGGBB, UI_W * UI_H
} UiCanvas;

typedef struct {
    char name[256];
    int is_dir;
    uint64_t size;
    int marked;
} UiEntry;

enum { UI_EMPTY_NONE, UI_EMPTY_FOLDER, UI_EMPTY_NODRIVE, UI_EMPTY_FAILED, UI_EMPTY_NOFS, UI_EMPTY_ERROR };

typedef struct {
    int usb;                       // 0 microSD, 1 USB drive
    int active;
    const char* title;             // "microSD card", "USB drive"
    const char* subtitle;          // drive name, or ""
    const char* root_label;        // first breadcrumb item ("microSD", "USB drive", "Volume 2")
    const char* rel;               // the path below the root, '/'-separated ("" at the root)
    int vlist;                     // showing the volumes of the drive
    const char (*vol_label)[64];   // vlist: one label per entry ("Volume 1 · exFAT")
    int space_known;
    uint64_t free_bytes, total_bytes;
    const UiEntry* e;
    int n, sel, top, truncated;
    int empty;                     // UI_EMPTY_*: what the list area shows when n == 0 (or always, for a drive state)
    const char* state;             // the pane's message (listing errors), or ""
    int marked;                    // marked entries
    uint64_t marked_bytes;
} UiPane;

typedef struct {
    uint64_t bit;                  // the pad button it stands for (HidNpadButton_*)
    const char* label;
    int glyph;                     // UI_G_*
    const char* widest;            // footer: the widest label this slot can show (its width never changes), or NULL
    int dim;                       // footer: shown dimmed, does nothing here
} UiButton;

enum { UI_G_A, UI_G_B, UI_G_X, UI_G_Y, UI_G_L, UI_G_R, UI_G_ZL, UI_G_ZR, UI_G_PLUS, UI_G_MINUS, UI_G_DPAD_LR, UI_G_NONE };
enum { UI_TOAST_INFO, UI_TOAST_OK, UI_TOAST_USB_IN, UI_TOAST_USB_OUT, UI_TOAST_WARN };

#define UI_MAX_FOOT 10
typedef struct {
    UiPane pane[2];
    const char* version;
    const char* status;            // the latest message
    int usb_error;                 // the drive failed: writes stopped
    int sha_bad;                   // the SHA-256 self-test failed: copying disabled
    UiButton left[2];              // footer, left side (+ Exit, the pane hint)
    int nleft;
    UiButton foot[UI_MAX_FOOT];    // footer, right side, drawn right to left (foot[0] rightmost)
    int nfoot;
    const char* toast;             // NULL = none
    int toast_kind;
} UiMain;

enum { UI_CARD_COPY, UI_CARD_MOVE, UI_CARD_DELETE, UI_CARD_ERROR, UI_CARD_INFO, UI_CARD_BUSY };
#define UI_CARD_LINES 6
typedef struct {
    int kind;
    const char* title;
    const char* line[UI_CARD_LINES];
    int nline;
    const char* callout;           // a highlighted note (warning colour), or NULL
    UiButton btn[4];               // btn[0] = the primary action (rightmost); 5.4.0: up to four
    int focus;                     // 5.4.0: the highlighted button (D-pad left / right moves it, A presses it)
    int nbtn;
    const char* hint;              // small text left of the buttons, or NULL
    int hold;                      // 5.3.0: btn[0] must be held (HOLD_NS); the ring shows how far (5.4.0: A, on btn[0])
    float ring;                    // 0..1: the ring around btn[0]'s glyph
    int cue;                       // the hold completed: the completion frame
} UiCard;

typedef struct {
    int move;
    const char* dest;              // "USB" / "microSD"
    const char* file;              // the file's name
    uint64_t file_done, file_size, done, total, files_done, files_total;
    int verifying, cancelling;
    double copy_rate, verify_rate; // bytes / s (0 = not known yet)
    double eta_s;                  // < 0: not known yet
    uint64_t cancel_bit;           // what a tap on Stop stands for (HidNpadButton_B)
    int spin;                      // the spinner's step while stopping
    uint64_t skip_bit;             // hold Y for this copy only; zero means unavailable
    int skip_pending;
    float skip_ring;
} UiProgress;

// Font + colour tables. 0, or -1 (the text then draws nothing; shapes still draw).
int ui_init(void);
// The plain background (before the panes exist).
void ui_clear(UiCanvas* c);
void ui_draw_main(UiCanvas* c, const UiMain* m);
// Darkens the whole canvas (the backdrop of a card).
void ui_dim(UiCanvas* c);
void ui_draw_card(UiCanvas* c, const UiCard* k);
void ui_draw_progress(UiCanvas* c, const UiProgress* p);
// Test hooks: the ring of the last card drawn (-1: not a hold card); the footer's slots of the last main view (x, width,
// in drawing order: left slots, then the right ones right to left) and their font size.
float ui_last_card_ring(void);
// Last progress card: 1 stopping, 2 verifying, 0 writing, -1 before any.
int ui_last_progress_state(void);
int ui_footer_layout(int* x, int* w, int* px, int max);
// The canvas as RGB565 (PIXEL_FORMAT_RGB_565, the format libounce's console flies), stride in bytes.
void ui_to_rgb565(const UiCanvas* c, void* dst, size_t stride);

// Touch hit tests on the last frame drawn. A footer button's bit, else 0.
uint64_t ui_hit_footer(int x, int y);
// A card / progress button's bit; 0 on the card but not on a button; UINT64_MAX outside the card.
uint64_t ui_hit_card(int x, int y);
// The pane (0 / 1) under (x, y), else -1; *row = the list row (0 .. UI_LIST_ROWS - 1) or -1.
int ui_hit_pane(int x, int y, int* row);

// "1.1 GB" (1024-based, as the size columns show it).
void ui_fmt_size(char* out, size_t n, uint64_t b);
// "8.4 s", "42 s", "1 min 10 s", "2 h 5 min".
void ui_fmt_dur(char* out, size_t n, double s);
