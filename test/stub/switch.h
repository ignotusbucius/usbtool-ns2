// usbcopy host UI test: the few libounce declarations source/main.c uses, implemented by test/ui_test.c (host only;
// the NRO is built against the real libounce headers).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef int64_t s64;
typedef u32 Result;
#define R_SUCCEEDED(r) ((r) == 0)
#define R_FAILED(r) ((r) != 0)
#define MAKERESULT(m, d) (((m) & 0x1ff) | (((d) & 0x1fff) << 9))
enum { Module_Libnx = 345 };
enum { LibnxError_OutOfMemory = 2, LibnxError_InitFail_SM = 30, LibnxError_InitFail_AM = 31, LibnxError_InitFail_HID = 32, LibnxError_InitFail_FS = 33,
       LibnxError_InitFail_Time = 38 };
enum { AppletType_None = -2 };

typedef struct { u64 down, held; } PadState;
enum {
    HidNpadButton_A = 1 << 0, HidNpadButton_B = 1 << 1, HidNpadButton_X = 1 << 2, HidNpadButton_Y = 1 << 3,
    HidNpadButton_L = 1 << 6, HidNpadButton_R = 1 << 7, HidNpadButton_ZL = 1 << 8, HidNpadButton_ZR = 1 << 9, HidNpadButton_Plus = 1 << 10,
    HidNpadButton_Minus = 1 << 11, HidNpadButton_AnyLeft = 1 << 12, HidNpadButton_AnyUp = 1 << 13,
    HidNpadButton_AnyRight = 1 << 14, HidNpadButton_AnyDown = 1 << 15,
};
enum { HidNpadStyleSet_NpadStandard = 0x1f };

typedef struct PrintConsole PrintConsole;
PrintConsole* consoleInit(PrintConsole* c);
void consoleClear(void);
void consoleExit(PrintConsole* c);
void consoleUpdate(PrintConsole* c);
u64 armGetSystemTick(void);
u64 armTicksToNs(u64 t);
void svcSleepThread(s64 ns);
void diagAbortWithResult(Result rc) __attribute__((noreturn));
Result smInitialize(void);
Result appletInitialize(void);
Result hidInitialize(void);
Result timeInitialize(void);
Result fsInitialize(void);
Result fsdevMountSdmc(void);
bool appletMainLoop(void);
Result appletLockExit(void);
Result appletUnlockExit(void);
void padConfigureInput(u32 max, u32 styles);
void padInitializeDefault(PadState* p);
void padUpdate(PadState* p);
u64 padGetButtonsDown(const PadState* p);
u64 padGetButtons(const PadState* p);

// 5.0.0: the framebuffer and the touch screen
typedef struct NWindow NWindow;
typedef struct {
    void* buf;
    u32 stride;
    bool has_init;
} Framebuffer;
enum { PIXEL_FORMAT_RGB_565 = 4 };
NWindow* nwindowGetDefault(void);
Result framebufferCreate(Framebuffer* fb, NWindow* win, u32 width, u32 height, u32 format, u32 num_fbs);
Result framebufferMakeLinear(Framebuffer* fb);
void framebufferClose(Framebuffer* fb);
void* framebufferBegin(Framebuffer* fb, u32* out_stride);
void framebufferEnd(Framebuffer* fb);
typedef struct {
    u64 delta_time;
    u32 attributes, finger_id, x, y, diameter_x, diameter_y, rotation_angle, reserved;
} HidTouchState;
typedef struct {
    u64 sampling_number;
    s32 count;
    u32 reserved;
    HidTouchState touches[16];
} HidTouchScreenState;
void hidInitializeTouchScreen(void);
size_t hidGetTouchScreenStates(HidTouchScreenState* states, size_t count);
