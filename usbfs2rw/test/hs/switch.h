// usbfs2rw host hot-plug test: the libounce declarations usbhs2.c and usbfs2.c use, for the build machine. Every IPC,
// svc and transfer-memory call goes to the fake usb:hs server of test/hotplug_test.c (hs_*), which models the server
// side that HOTPLUG.md decodes (generation-checked interface ids, state event on assignment / release only, 0x525 after
// an unplug, one BindBuffer per endpoint object, close order). Host only: the NRO is built against libounce.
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
typedef u32 Handle;
#define INVALID_HANDLE ((Handle)0)
#define CUR_PROCESS_HANDLE ((Handle)0xFFFF8001)
#define R_SUCCEEDED(r) ((r) == 0)
#define R_FAILED(r) ((r) != 0)
#define MAKERESULT(m, d) (((m) & 0x1ff) | (((d) & 0x1fff) << 9))
enum { Module_Libnx = 345 };
enum { LibnxError_BadInput = 2, LibnxError_ShouldNotHappen = 4, LibnxError_AlreadyInitialized = 7,
       LibnxError_OutOfMemory = 9 };
enum { MemType_Heap = 0x05 };
typedef enum { Perm_None = 0, Perm_R = 1, Perm_W = 2, Perm_Rw = 3 } Permission;

typedef struct {
    u64 addr, size;
    u32 type, attr, perm, ipc_refcount, device_refcount, padding;
} MemoryInfo;

typedef struct Service {
    Handle session;
    u32 own_handle;
    u32 object_id;
    u16 pointer_buffer_size;
} Service;

enum { SfBufferAttr_In = 1 << 0, SfBufferAttr_Out = 1 << 1, SfBufferAttr_HipcPointer = 1 << 5,
       SfBufferAttr_FixedSize = 1 << 6 };
typedef struct { u32 attr0, attr1, attr2, attr3, attr4, attr5, attr6, attr7; } SfBufferAttrs;
typedef struct { const void* ptr; size_t size; } SfBuffer;
typedef struct {
    Handle target_session;
    u32 context;
    SfBufferAttrs buffer_attrs;
    SfBuffer buffers[8];
    bool in_send_pid;
    u32 in_num_objects;
    const Service* in_objects[8];
    u32 in_num_handles;
    Handle in_handles[8];
    u32 out_num_objects;
    Service* out_objects;
} SfDispatchParams;

static inline bool serviceIsActive(Service* s) { return s->session != INVALID_HANDLE; }
static inline bool serviceIsDomain(Service* s) { return serviceIsActive(s) && s->own_handle && s->object_id; }
static inline bool serviceIsDomainSubservice(Service* s) { return serviceIsActive(s) && !s->own_handle && s->object_id; }

Result hs_dispatch(Service* s, u32 id, const void* in, size_t in_size, void* out, size_t out_size, SfDispatchParams p);
Result hs_convert_to_domain(Service* s);
void hs_close(Service* s);
Result hs_get_service(Service* s, const char* name);
#define serviceDispatch(_s, _rid, ...) hs_dispatch((_s), (_rid), NULL, 0, NULL, 0, (SfDispatchParams){__VA_ARGS__})
#define serviceDispatchIn(_s, _rid, _in, ...) \
    hs_dispatch((_s), (_rid), &(_in), sizeof(_in), NULL, 0, (SfDispatchParams){__VA_ARGS__})
#define serviceDispatchInOut(_s, _rid, _in, _out, ...) \
    hs_dispatch((_s), (_rid), &(_in), sizeof(_in), &(_out), sizeof(_out), (SfDispatchParams){__VA_ARGS__})
static inline Result serviceConvertToDomain(Service* s) { return hs_convert_to_domain(s); }
static inline void serviceClose(Service* s) { hs_close(s); }
static inline Result smGetService(Service* s, const char* name) { return hs_get_service(s, name); }

// The IPC buffer: the fake server writes its reply here (layout of hs_parse below, mirrored by domain_reply()).
void* armGetTls(void);
typedef struct {
    u32 num_copy_handles, num_move_handles;
    u32* data_words;
    Handle* copy_handles;
    Handle* move_handles;
} HipcResponse;
HipcResponse hipcParseResponse(void* base);

Result svcQueryMemory(MemoryInfo* mi, u32* pi, u64 addr);
Result svcWaitSynchronizationSingle(Handle h, u64 timeout_ns);
Result svcResetSignal(Handle h);
Result svcCloseHandle(Handle h);
void svcSleepThread(s64 ns);
void armDCacheFlush(void* p, size_t n);
u64 armGetSystemTick(void);
u64 armTicksToNs(u64 t);

typedef struct { Handle handle; size_t size; Permission perm; void* src_addr; void* map_addr; } TransferMemory;
Result tmemCreateFromMemory(TransferMemory* t, void* buf, size_t size, Permission perm);
Result tmemClose(TransferMemory* t);

typedef int Mutex;
static inline void mutexLock(Mutex* m) { (void)m; }
static inline void mutexUnlock(Mutex* m) { (void)m; }
