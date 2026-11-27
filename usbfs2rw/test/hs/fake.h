// usbfs2rw host tests: the fake usb:hs server (shared by test/hotplug_test.c and probe/probe_test.c). Models what
// HOTPLUG.md decodes from the usb sysmodule; see hotplug_test.c for the cases. Include after test/hs/switch.h,
// sim.h and bot.h. A multi-URB BatchBufferAsync (up to maxUrb sizes, contiguous) gives one report per URB, written
// in ring order, the event after the last one (0x774c0); the id each URB report carries is g_fake_urb_ids (unknown
// on hardware: the multi-URB probe measures it). 4.3.0: an OUT endpoint bound at 0x5000 has usbhs2.c's 4.3.0 layout
// (data-out at +0, the CBW page at +0x4000) and takes 4-URB OUT batches (one data-out phase, one report per URB);
// bound at 0x2000 (usbmprobe's client) the old layout (CBW +0, data-out +0x1000).
#pragma once
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_violations;
static char g_last_violation[256];
static void violation(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void violation(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_violation, sizeof(g_last_violation), fmt, ap);
    va_end(ap);
    g_violations++;
    printf("    VIOLATION: %s\n", g_last_violation);
}


// ================================================================== the fake usb:hs server
#define ROOT_SESSION 0x1000u
#define MAX_OBJ 512
#define MAX_H 2048
#define R_GONE_IFACE 0x725u
#define R_GONE_DEV 0x525u
enum { OT_FREE, OT_ROOT, OT_CLIENT, OT_IFACE, OT_EP };
enum { H_FREE, H_STATE, H_EPEVT, H_TMEM };
typedef struct {
    int type;
    u32 iface_id;          // OT_IFACE: the slot id it acquired; OT_EP: its interface's slot id
    u32 iface_obj;         // OT_EP: the interface object
    u8 addr;
    u32 max_urb;
    int bound, event_given;
    u8* dpage;
    u32 dsize;
    u8* rpage;
    Handle tm, event;
    int pending;           // an accepted BatchBufferAsync without completion
    u32 cursor;            // the server's report-ring cursor (+0x110 in 0x774c0): runs on across batches
    u32 pend_id, pend_off, pend_size;
} Obj;
typedef struct { int kind, open, signalled; u8* mem; size_t size; } H;
static Obj g_obj[MAX_OBJ];
static H g_h[MAX_H];
static u8 g_fake_tls[0x200];
static int g_root_open, g_root_domain, g_exiting, g_client_obj;
static u32 g_next_xid = 1;
static Handle g_state_h;
static u64 g_tick = 1000;    // ns
static struct {
    uint64_t dispatches, acquires, binds, batches, batches_gone, opens, closes, svc_events_live, queries;
} g_st;
// the port: one device at a time
static struct {
    int present;
    u32 iface_id;          // the current slot id (0 = none)
    u32 acquired_by;       // interface object holding it
    u16 vid, pid;
    Sim sim;
    char img[1200];
} g_port;
static u32 g_slot_prev[60];
static int g_slot_cursor;
// unplug injection: at the g_unplug_at-th BatchBufferAsync (global count), form g_unplug_form
static uint64_t g_batch_no, g_unplug_at;
static int g_unplug_form;    // 0 refused (0x525), 1 accepted + never completed, 2 accepted + error report
static uint64_t g_unplugs, g_gone_batches_since_unplug;
static int g_bad_out_object;    // the next OpenEndpoint reply names its object, but the out object id differs

static u32 rd32_(const void* p) { u32 v; memcpy(&v, p, 4); return v; }
static void wr32_(void* p, u32 v) { memcpy(p, &v, 4); }
static void wr64_(void* p, u64 v) { memcpy(p, &v, 8); }

static Handle h_new(int kind) {
    for (int i = 1; i < MAX_H; i++)
        if (g_h[i].kind == H_FREE) {
            g_h[i] = (H){.kind = kind, .open = 1};
            return 0x2000u + (u32)i;
        }
    violation("fake: out of handles");
    return 0;
}
static H* h_get(Handle h) {
    if (h < 0x2001u || h >= 0x2000u + MAX_H) return NULL;
    H* x = &g_h[h - 0x2000u];
    return x->kind == H_FREE ? NULL : x;
}
static void h_signal(Handle h) {
    H* x = h_get(h);
    if (x) x->signalled = 1;
}
static u32 obj_new(int type) {
    for (u32 i = 2; i < MAX_OBJ; i++)
        if (g_obj[i].type == OT_FREE) {
            g_obj[i] = (Obj){.type = type};
            return i;
        }
    violation("fake: out of domain objects");
    return 0;
}

static void reply(Result rc, u32 nobj, u32 obj0, u32 ncopy, Handle h) {
    memset(g_fake_tls, 0, sizeof(g_fake_tls));
    wr32_(g_fake_tls + 0, ncopy);
    wr32_(g_fake_tls + 4, 0);
    wr32_(g_fake_tls + 16, nobj);              // CmifDomainOutHeader.num_out_objects (16-aligned data start)
    wr32_(g_fake_tls + 32, 0x4f434653u);       // "SFCO"
    wr32_(g_fake_tls + 40, rc);
    wr32_(g_fake_tls + 48, obj0);
    wr32_(g_fake_tls + 0x80, h);
}
void* armGetTls(void) { return g_fake_tls; }
HipcResponse hipcParseResponse(void* base) {
    u8* b = base;
    return (HipcResponse){.num_copy_handles = rd32_(b), .num_move_handles = rd32_(b + 4), .data_words = (u32*)(b + 8),
                          .copy_handles = (Handle*)(b + 0x80), .move_handles = (Handle*)(b + 0x90)};
}

static void signal_state(const char* why) {
    (void)why;
    if (g_state_h) h_signal(g_state_h);
}

static void port_plug(const char* img, u16 vid) {
    if (g_port.present) violation("test: plug while a device is present");
    if (sim_open(&g_port.sim, img, 512, 1)) violation("test: cannot open %s", img);
    g_port.sim.wlo = 1, g_port.sim.whi = g_port.sim.blocks;    // never the MBR / partition table
    g_port.sim.max_data = 0x4000;    // a READ(10) of 16 KiB (4.2.0: its data phase as one 4-URB batch)
    snprintf(g_port.img, sizeof(g_port.img), "%s", img);
    const int idx = g_slot_cursor++ % 60;    // 0x3c2a0: round-robin slot, id = ((old & ~0x3f) + 0x40) | idx
    g_slot_prev[idx] = ((g_slot_prev[idx] & ~0x3fu) + 0x40u) | (u32)idx;
    g_port.iface_id = g_slot_prev[idx];
    g_port.present = 1;
    g_port.acquired_by = 0;
    g_port.vid = vid, g_port.pid = 0x1000;
    if (g_client_obj) signal_state("assigned (0x53b80)");
}

// as the writer 0x774c0: the slot at the ring cursor; occupied -> the report is dropped; +8 = the URB buffer address
static void report(Obj* e, u32 id, u32 result, u64 addr, u32 got, int signal) {
    u8* slot = e->rpage + (e->cursor % (e->max_urb ? e->max_urb : 1)) * 0x18;
    if (rd32_(slot) == 0) {
        wr32_(slot + 4, result);
        wr64_(slot + 8, addr);
        wr64_(slot + 0x10, got);
        wr32_(slot, id);    // written last
        e->cursor = (e->cursor + 1) % (e->max_urb ? e->max_urb : 1);
    } else {
        violation("fake: report slot occupied (the server drops this report, 0x774c0)");
    }
    if (signal) h_signal(e->event);
}

// multi-URB batches (the probe): the id each URB report carries (0: all the batch id, 1: id + URB index, 2: URB 2
// carries 0xffffffff), a short URB, a corrupted multi read
static int g_fake_urb_ids, g_fake_short_urb = -1, g_fake_corrupt_multi, g_fake_dup_addr;    // dup: URB 1 reports URB 0's address
static uint64_t g_multi_batches;
static int g_fake_refuse_multi;
static uint64_t g_multi_refused;    // the next 4-URB batches are refused (0xc925) before acceptance: the client falls back
// 4.3.0 OUT batches: counted apart; refused (0xc925) while g_fake_refuse_wmulti; URB g_fake_short_out_urb reports 2048
// bytes; g_fake_dup_out_addr: URB 1 reports URB 0's address; g_fake_bad_out_result: URB 3 reports result 0xdead0004
static uint64_t g_out_multi_batches, g_out_multi_refused;
// 4.3.0 cut tests: an unplug at the g_unplug_multi_at-th 4-URB batch of direction g_unplug_multi_out (g_multi_no counts
// them while armed); how many unplugs hit a 4-URB batch
static uint64_t g_unplug_multi_at, g_multi_no, g_unplug_multi_hits;
static int g_unplug_multi_out;
static int g_unplug_multi_refused;    // the last unplug hit a 4-URB batch in form 0 (refused): the client's fallback sends one more
static int g_fake_refuse_wmulti, g_fake_short_out_urb = -1, g_fake_dup_out_addr, g_fake_bad_out_result;

// Unplug: the slot is freed (0x50c40; the client state event is NOT signalled); in-flight transfers per form.
static void port_unplug(int form) {
    if (!g_port.present) return;
    g_port.present = 0;
    g_port.iface_id = 0;
    g_port.acquired_by = 0;
    g_unplugs++;
    g_gone_batches_since_unplug = 0;
    for (u32 i = 2; i < MAX_OBJ; i++) {
        Obj* e = &g_obj[i];
        if (e->type != OT_EP || !e->pending) continue;
        if (form == 2) report(e, e->pend_id, 0xdead0001u, (u64)(uintptr_t)(e->dpage + e->pend_off), 0, 1), e->pending = 0;
        // form 1: never completes (no report, no event)
    }
    g_port.sim.transport_dead = 1;    // any later call into the device is counted in calls_after_dead
}

static void port_close_sim(void) { sim_close(&g_port.sim); }

static void profile(u8* p) {
    memset(p, 0, 0x128);
    wr32_(p, g_port.iface_id);
    wr32_(p + 0x10, 4);
    u8* d = p + 0x18;
    d[0] = 18, d[1] = 1, d[2] = 0x00, d[3] = 0x02, d[7] = 64;
    d[8] = (u8)g_port.vid, d[9] = (u8)(g_port.vid >> 8), d[10] = (u8)g_port.pid, d[11] = (u8)(g_port.pid >> 8), d[17] = 1;
    static const u8 ifd[9] = {9, 4, 0, 0, 2, 8, 6, 0x50, 0};
    memcpy(p + 0x2a, ifd, 9);
    p[0x33] = 3;
    p[0x34] = 2;
    static const u8 ein[8] = {1, 7, 5, 0x81, 2, 0x00, 0x02, 0}, eout[8] = {1, 7, 5, 0x02, 2, 0x00, 0x02, 0};
    memcpy(p + 0x36, ein, 8);
    memcpy(p + 0x3e, eout, 8);
}

// One BOT phase on the simulator (the device side of the URB). 0 = ok.
static int bot_phase(Obj* e, u32 off, u32 size, u32* got) {
    Sim* s = &g_port.sim;
    *got = 0;
    if (!(e->addr & 0x80) && e->dsize == 0x5000) {    // 4.3.0: data-out at +0 (one phase, maybe in 4 KiB pieces), CBW +0x4000
        static u32 dout_pos;    // bytes of the current data-out phase received so far (the single-URB fallback's pieces)
        if (off == 0x4000 && size == BOT_CBW_LEN) {
            if (dout_pos) violation("fake: a CBW while a data-out phase is %u bytes in", dout_pos);
            dout_pos = 0;
            if (sim_send_cbw(s, e->dpage + 0x4000, s->block)) return -1;
        } else if (s->phase == 4 && off == dout_pos && (off & 0xfff) == 0 && size && off + size <= s->dout_len) {
            dout_pos += size;
            if (dout_pos == s->dout_len) {
                dout_pos = 0;
                if (sim_send_data(s, e->dpage, s->dout_len)) return -1;
            }
        } else {
            violation("fake: OUT batch at offset 0x%x size %u (data-out at %u of %u)", off, size, dout_pos, s->dout_len);
            return -1;
        }
        *got = size;
        return 0;
    }
    if (!(e->addr & 0x80)) {
        if (off == 0 && size == BOT_CBW_LEN) {
            if (sim_send_cbw(s, e->dpage, s->block)) return -1;
        } else if (off == 0x1000) {
            if (sim_send_data(s, e->dpage + 0x1000, size)) return -1;
        } else {
            violation("fake: OUT batch at offset 0x%x size %u", off, size);
            return -1;
        }
        *got = size;
        return 0;
    }
    const uint8_t* d = NULL;
    uint32_t n = 0;
    // the data phase may be read in pieces (4.2.0's single-URB fallback reads a 16 KiB phase as 4 x 4 KiB URBs): the
    // device's whole data phase is staged on the first IN data URB and served in order
    static u8 stage[0x4000];
    static u32 stage_len, stage_pos;
    if ((off & 0xfff) == 0 && off < 0x4000 && (stage_pos < stage_len || off == 0) && !(size == BOT_CSW_LEN && off != 0)) {
        if (stage_pos >= stage_len) {
            if (sim_recv_data(s, sizeof(stage), &d, &n)) return -1;
            if (n > sizeof(stage)) n = sizeof(stage);
            memcpy(stage, d, n);
            stage_len = n, stage_pos = 0;
        }
        n = stage_len - stage_pos < size ? stage_len - stage_pos : size;
        memcpy(e->dpage + off, stage + stage_pos, n);
        stage_pos += n;
        if (stage_pos >= stage_len) stage_len = stage_pos = 0;
        *got = n;
        return 0;
    }
    if (off != 0 && (off & 0xfff) == 0 && size == BOT_CSW_LEN) {    // the CSW page (0x4000; the probe too)
        stage_len = stage_pos = 0;
        if (sim_recv_csw(s, &d, &n)) return -1;
    } else {
        violation("fake: IN batch at offset 0x%x size %u", off, size);
        return -1;
    }
    if (n > size) n = size;
    memcpy(e->dpage + off, d, n);
    *got = n;
    return 0;
}

static int ranges_overlap(const u8* a, size_t an, const u8* b, size_t bn) { return a < b + bn && b < a + an; }

Result hs_get_service(Service* s, const char* name) {
    if (strcmp(name, "usb:hs")) violation("fake: smGetService(%s)", name);
    if (g_root_open) violation("fake: a second usb:hs session");
    g_root_open = 1;
    g_st.opens++;
    *s = (Service){.session = ROOT_SESSION, .own_handle = 1, .object_id = 0, .pointer_buffer_size = 0x1000};
    return 0;
}

Result hs_convert_to_domain(Service* s) {
    if (s->session != ROOT_SESSION || g_root_domain) violation("fake: ConvertCurrentObjectToDomain on a wrong session");
    g_root_domain = 1;
    g_obj[1] = (Obj){.type = OT_ROOT};
    s->object_id = 1;
    reply(0, 0, 0, 0, 0);
    return 0;
}

void hs_close(Service* s) {
    if (s->own_handle) {
        if (!g_exiting) violation("fake: the root usb:hs session closed while running");
        g_root_open = 0;
        *s = (Service){0};
        return;
    }
    const u32 id = s->object_id;
    Obj* o = id && id < MAX_OBJ ? &g_obj[id] : NULL;
    if (!o || o->type == OT_FREE || o->type == OT_ROOT) {
        violation("fake: Close of object %u (closed / unknown)", id);
        *s = (Service){0};
        return;
    }
    g_st.closes++;
    if (o->type == OT_CLIENT) {
        if (!g_exiting) violation("fake: the CLIENT session closed while running (re-enumerates the drive, 1536)");
        g_client_obj = 0;
    } else if (o->type == OT_IFACE) {
        for (u32 i = 2; i < MAX_OBJ; i++)
            if (g_obj[i].type == OT_EP && g_obj[i].iface_obj == id) violation("fake: interface closed before its endpoint %u", i);
        if (g_port.present && g_port.iface_id == o->iface_id && g_port.acquired_by == id) {
            g_port.acquired_by = 0;    // 0x73fe0 -> 0x53890: released, the owner's state event signalled
            signal_state("released (0x53890)");
        }
        g_st.svc_events_live -= 2;
    } else if (o->type == OT_EP) {
        if (o->bound) {
            // 0x775a0: the transfer memory and the data range are unmapped now; the client's pages must still be ours
            volatile u8 x = o->dpage[0];
            x ^= o->rpage[0];
            (void)x;
            H* t = h_get(o->tm);
            if (!t || !t->open) violation("fake: endpoint %u closed after its transfer memory was closed", id);
        }
        g_st.svc_events_live -= 1;
    }
    *o = (Obj){0};
    *s = (Service){0};
}

Result hs_dispatch(Service* s, u32 cmd, const void* in, size_t insz, void* out, size_t outsz, SfDispatchParams p) {
    g_st.dispatches++;
    reply(0xf601, 0, 0, 0, 0);
    if (!s || s->session != ROOT_SESSION || !g_root_domain || (s->own_handle && s->object_id != 1)) {
        violation("fake: dispatch not on a domain object of our session");
        return 0xf601;
    }
    const u32 id = s->object_id;
    Obj* o = id && id < MAX_OBJ ? &g_obj[id] : NULL;
    if (!o || o->type == OT_FREE) {
        violation("fake: dispatch cmd %u to closed / unknown object %u", cmd, id);
        return 0xf601;
    }
    if (o->type == OT_ROOT) {
        if (cmd != 0 || insz != 0x28 || p.in_num_handles != 1 || p.in_handles[0] != CUR_PROCESS_HANDLE || p.out_num_objects != 1)
            violation("fake: root cmd %u shape", cmd);
        const u8* b = in;
        static const u8 want[6] = {1, 8, 1, 6, 1, 0x50};
        for (int i = 0; i < 0x28; i++)
            if (b[i] != ((i >= 0x16 && i < 0x1c) ? want[i - 0x16] : 0)) violation("fake: root cmd 0 filter byte %d", i);
        if (g_client_obj) violation("fake: a second client session");
        const u32 c = obj_new(OT_CLIENT);
        g_client_obj = c;
        p.out_objects[0] = (Service){.session = ROOT_SESSION, .object_id = c, .pointer_buffer_size = 0x1000};
        reply(0, 1, c, 0, 0);
        if (g_port.present) signal_state("assigned at registration");
        return 0;
    }
    if (o->type == OT_CLIENT) {
        if (cmd == 0) {
            if (g_state_h) violation("fake: GetStateChangeEvent twice");
            g_state_h = h_new(H_STATE);
            if (g_port.present) h_signal(g_state_h);
            reply(0, 0, 0, 1, g_state_h);
            return 0;
        }
        if (cmd == 1) {
            g_st.queries++;
            if (p.buffers[0].size != 0x128) violation("fake: profile buffer size");
            if (!g_port.present || !g_port.iface_id || g_port.acquired_by) {
                reply(R_GONE_IFACE, 0, 0, 0, 0);
                return R_GONE_IFACE;
            }
            profile((u8*)p.buffers[0].ptr);
            reply(0, 0, 0, 0, 0);
            return 0;
        }
        if (cmd == 2) {
            const u32 want = rd32_(in);
            if (!g_port.present || want != g_port.iface_id) {
                reply(R_GONE_IFACE, 0, 0, 0, 0);
                return R_GONE_IFACE;
            }
            if (g_port.acquired_by) {
                reply(0x57d25, 0, 0, 0, 0);
                return 0x57d25;
            }
            const u32 c = obj_new(OT_IFACE);
            g_obj[c].iface_id = want;
            g_port.acquired_by = c;
            g_st.acquires++;
            g_st.svc_events_live += 2;    // ctor 0x72040: two kernel events
            p.out_objects[0] = (Service){.session = ROOT_SESSION, .object_id = c, .pointer_buffer_size = 0x1000};
            reply(0, 1, c, 0, 0);
            return 0;
        }
        violation("fake: client cmd %u", cmd);
        return 0xf601;
    }
    if (o->type == OT_IFACE) {
        if (cmd != 4 || insz != 8 || p.out_num_objects != 1) {
            violation("fake: interface cmd %u (only OpenEndpoint is ever sent)", cmd);
            return 0xf601;
        }
        if (!g_port.present || g_port.iface_id != o->iface_id) {
            reply(R_GONE_IFACE, 0, 0, 0, 0);
            return R_GONE_IFACE;
        }
        const u8* b = in;
        if ((b[0] != 0x81 && b[0] != 0x02) || rd32_(b + 4) == 0) violation("fake: OpenEndpoint addr 0x%02x", b[0]);
        const u32 c = obj_new(OT_EP);
        g_obj[c].iface_obj = id, g_obj[c].iface_id = o->iface_id, g_obj[c].addr = b[0], g_obj[c].max_urb = rd32_(b + 4);
        g_st.svc_events_live += 1;    // ctor 0x77350: one kernel event
        p.out_objects[0] = (Service){.session = ROOT_SESSION, .object_id = g_bad_out_object ? c + 100 : c,
                                     .pointer_buffer_size = 0x1000};
        g_bad_out_object = 0;
        reply(0, 1, c, 0, 0);
        return 0;
    }
    // OT_EP
    if (cmd == 0) {
        if (o->bound) violation("fake: a SECOND BindBuffer on endpoint object %u (server: unmap old, ABORT on failure)", id);
        const u8* b = in;
        const u32 dsz = rd32_(b), rsz = rd32_(b + 4);
        u64 da;
        memcpy(&da, b + 8, 8);
        H* t = h_get(p.in_handles[0]);
        if (p.in_num_handles != 1 || !t || t->kind != H_TMEM || !t->open || t->size != 0x1000)
            violation("fake: BindBuffer report transfer memory");
        if ((da & 0xfff) || (dsz & 0xfff) || !dsz || !rsz || rsz / 0x18 < o->max_urb) violation("fake: BindBuffer data range");
        for (u32 i = 2; i < MAX_OBJ; i++)
            if (i != id && g_obj[i].type == OT_EP && g_obj[i].bound &&
                ranges_overlap(g_obj[i].dpage, g_obj[i].dsize, (u8*)(uintptr_t)da, dsz))
                violation("fake: BindBuffer over pages endpoint %u still maps (svcMapDeviceAddressSpaceByForce)", i);
        o->bound = 1, o->dpage = (u8*)(uintptr_t)da, o->dsize = dsz, o->tm = p.in_handles[0], o->rpage = t ? t->mem : NULL;
        g_st.binds++;
        reply(0, 0, 0, 0, 0);
        return 0;
    }
    if (cmd == 1) {
        if (o->event_given) violation("fake: endpoint event twice");
        o->event_given = 1;
        o->event = h_new(H_EPEVT);
        reply(0, 0, 0, 1, o->event);
        return 0;
    }
    if (cmd == 2 && p.buffers[0].size > 4) {    // several URBs in one BatchBufferAsync (4.2.0 IN reads, 4.3.0 OUT writes)
        g_st.batches++;
        const int out_ep = !(o->addr & 0x80);
        if (out_ep ? g_fake_refuse_wmulti : g_fake_refuse_multi) {
            if (out_ep) g_out_multi_refused++;
            else g_multi_refused++;
            reply(0xc925, 0, 0, 0, 0);
            return 0xc925;
        }
        if (out_ep) g_out_multi_batches++;
        else g_multi_batches++;
        const u32 off = rd32_(in), n = (u32)(p.buffers[0].size / 4);
        u32 sz[8] = {0}, total = 0;
        if (n > o->max_urb || n > 8 || (out_ep && o->dsize != 0x5000) || outsz != 4) violation("fake: multi-URB batch shape (n %u)", n);
        for (u32 i = 0; i < n && i < 8; i++) {
            sz[i] = rd32_((const u8*)p.buffers[0].ptr + 4 * i);
            if (sz[i] == 0 || sz[i] > 0x1000) violation("fake: URB %u of %u bytes (> 4 KiB: a TRB may cross 64 KiB)", i, sz[i]);
            if (((off + total) & 0xfff) != 0) violation("fake: URB %u not page-aligned (offset 0x%x)", i, off + total);
            total += sz[i];
        }
        if ((u64)off + total > o->dsize) {
            reply(0xc925, 0, 0, 0, 0);
            return 0xc925;
        }
        if (o->pending) violation("fake: a second transfer on endpoint %u while one is outstanding", id);
        if (!g_port.present || g_port.iface_id != o->iface_id) {
            g_st.batches_gone++;
            reply(R_GONE_DEV, 0, 0, 0, 0);
            return R_GONE_DEV;
        }
        int hit = 0;    // 4.3.0: an unplug at a 4-URB batch too (the g_unplug_at-th batch, or the g_unplug_multi_at-th 4-URB
                        // batch of direction g_unplug_multi_out), in the three forms
        if (g_unplug_at && ++g_batch_no == g_unplug_at) hit = 1, g_unplug_at = 0;
        else if (!g_unplug_at) g_batch_no++;
        if (g_unplug_multi_at && out_ep == g_unplug_multi_out && ++g_multi_no == g_unplug_multi_at) hit = 1, g_unplug_multi_at = 0;
        if (hit) {
            g_unplug_multi_hits++;
            g_unplug_multi_refused = g_unplug_form == 0;
            if (g_unplug_form == 0) {
                port_unplug(0);
                g_st.batches_gone++;
                g_gone_batches_since_unplug++;
                reply(R_GONE_DEV, 0, 0, 0, 0);
                return R_GONE_DEV;
            }
            const u32 last = g_next_xid + n - 1;
            g_next_xid += n;
            o->pending = 1, o->pend_id = last, o->pend_off = off, o->pend_size = total;
            port_unplug(g_unplug_form);
            wr32_(out, last);
            reply(0, 0, 0, 0, 0);
            return 0;
        }
        const u32 first = g_next_xid;
        g_next_xid += n;
        // ids: 0 = as the hardware: URB i carries first + i, the batch id returned is the LAST
        // URB's (first + n - 1); 1 = batch id + i; 2 = every URB the batch id; 3 = like 0 but URB 2 carries 0xffffffff
        const u32 xid = g_fake_urb_ids == 1 ? first : g_fake_urb_ids == 2 ? first : first + n - 1;
        u32 got = 0;
        const int r = bot_phase(o, off, total, &got);    // one data phase on the device, split over the URBs
        if (g_fake_corrupt_multi && got > 100) o->dpage[off + 100] ^= 0x40;
        u32 left = got;
        for (u32 i = 0; i < n; i++) {
            u32 g = left < sz[i] ? left : sz[i];
            if ((int)i == (out_ep ? g_fake_short_out_urb : g_fake_short_urb) && g > 2048) g = 2048;
            left -= g < left ? g : left;
            const u32 rid = g_fake_urb_ids == 2 ? xid : g_fake_urb_ids == 1 ? xid + i
                            : (g_fake_urb_ids == 3 && i == 2) ? 0xffffffffu : first + i;
            const int dup = out_ep ? g_fake_dup_out_addr : g_fake_dup_addr;
            const u32 res = r ? 0xdead0002u : (out_ep && g_fake_bad_out_result && i == 3) ? 0xdead0004u : 0;
            report(o, rid, res, (u64)(uintptr_t)(o->dpage + off + 0x1000u * (dup && i == 1 ? 0 : i)), g, i + 1 == n);    // event after the last
        }
        wr32_(out, xid);
        reply(0, 0, 0, 0, 0);
        return 0;
    }
    if (cmd == 2) {
        g_st.batches++;
        const u32 off = rd32_(in), size = rd32_(p.buffers[0].ptr);
        if (!o->bound || outsz != 4 || p.buffers[0].size != 4) violation("fake: batch shape");
        if ((u64)off + size > o->dsize) {
            reply(0xc925, 0, 0, 0, 0);
            return 0xc925;
        }
        if (o->pending) violation("fake: a second transfer on endpoint %u while one is outstanding", id);
        if (!g_port.present || g_port.iface_id != o->iface_id) {
            g_st.batches_gone++;
            g_gone_batches_since_unplug++;
            reply(R_GONE_DEV, 0, 0, 0, 0);
            return R_GONE_DEV;
        }
        const u32 xid = g_next_xid++;
        if (g_unplug_at && ++g_batch_no == g_unplug_at) {
            g_unplug_at = 0;
            g_unplug_multi_refused = 0;
            if (g_unplug_form == 0) {
                port_unplug(0);
                g_st.batches_gone++;
                g_gone_batches_since_unplug++;
                reply(R_GONE_DEV, 0, 0, 0, 0);
                return R_GONE_DEV;
            }
            o->pending = 1, o->pend_id = xid, o->pend_off = off, o->pend_size = size;
            port_unplug(g_unplug_form);
            wr32_(out, xid);
            reply(0, 0, 0, 0, 0);
            return 0;
        }
        if (!g_unplug_at) g_batch_no++;
        u32 got = 0;
        const int r = bot_phase(o, off, size, &got);
        report(o, xid, r ? 0xdead0002u : 0, (u64)(uintptr_t)(o->dpage + off), got, 1);    // a device-side error: a failed URB report
        wr32_(out, xid);
        reply(0, 0, 0, 0, 0);
        return 0;
    }
    if (cmd == 3) {
        if (!g_port.present || g_port.iface_id != o->iface_id) {
            reply(R_GONE_DEV, 0, 0, 0, 0);
            return R_GONE_DEV;
        }
        if (o->pending && o->pend_id == rd32_(in))
            report(o, o->pend_id, 0xdead0003u, (u64)(uintptr_t)(o->dpage + o->pend_off), 0, 1), o->pending = 0;
        reply(0, 0, 0, 0, 0);
        return 0;
    }
    violation("fake: endpoint cmd %u", cmd);
    return 0xf601;
}

Result svcQueryMemory(MemoryInfo* mi, u32* pi, u64 addr) {
    *pi = 0;
    const u64 page = addr & ~0xfffull;
    u32 attr = 0;
    for (u32 i = 2; i < MAX_OBJ; i++)
        if (g_obj[i].type == OT_EP && g_obj[i].bound && ranges_overlap(g_obj[i].dpage, g_obj[i].dsize, (u8*)(uintptr_t)page, 0x1000))
            attr |= 4;    // device-shared
    for (int i = 1; i < MAX_H; i++)
        if (g_h[i].kind == H_TMEM && g_h[i].open && ranges_overlap(g_h[i].mem, g_h[i].size, (u8*)(uintptr_t)page, 0x1000))
            attr |= 1;    // borrowed
    *mi = (MemoryInfo){.addr = page, .size = 0x200000, .type = MemType_Heap, .attr = attr, .perm = Perm_Rw};
    return 0;
}

Result svcWaitSynchronizationSingle(Handle h, u64 timeout_ns) {
    H* x = h_get(h);
    if (!x || !x->open) {
        violation("fake: wait on a closed handle 0x%x", h);
        return 0xe401;
    }
    if (x->signalled) return 0;
    g_tick += timeout_ns;
    return 0xea01;
}
Result svcResetSignal(Handle h) {
    H* x = h_get(h);
    if (!x || !x->open) {
        violation("fake: reset of a closed handle 0x%x", h);
        return 0xe401;
    }
    if (!x->signalled) return 0xfa01;
    x->signalled = 0;
    return 0;
}
Result svcCloseHandle(Handle h) {
    H* x = h_get(h);
    if (!x || !x->open) {
        violation("fake: close of a closed handle 0x%x", h);
        return 0xe401;
    }
    if (x->kind == H_STATE && !g_exiting) violation("fake: the client state event closed while running");
    *x = (H){0};
    if (h == g_state_h) g_state_h = 0;
    return 0;
}
void svcSleepThread(s64 ns) { g_tick += (u64)ns; }
void armDCacheFlush(void* p, size_t n) { (void)p, (void)n; }
u64 armGetSystemTick(void) { return g_tick; }
u64 armTicksToNs(u64 t) { return t; }

Result tmemCreateFromMemory(TransferMemory* t, void* buf, size_t size, Permission perm) {
    if (((uintptr_t)buf & 0xfff) || size != 0x1000 || perm != Perm_Rw) violation("fake: tmem shape");
    t->handle = h_new(H_TMEM);
    H* x = h_get(t->handle);
    x->mem = buf, x->size = size;
    t->size = size, t->perm = perm, t->src_addr = NULL, t->map_addr = NULL;
    return 0;
}
Result tmemClose(TransferMemory* t) {
    for (u32 i = 2; i < MAX_OBJ; i++)
        if (g_obj[i].type == OT_EP && g_obj[i].bound && g_obj[i].tm == t->handle)
            violation("fake: tmemClose while endpoint %u (bound to it) is open", i);
    const Result rc = svcCloseHandle(t->handle);
    t->handle = INVALID_HANDLE;
    return rc;
}

// usbfs2_dev_* (devoptab.c is newlib-only): recorded
static int g_dev_added[8], g_dev_adds, g_dev_removes;
int usbfs2_dev_add(int vol) {
    if (g_dev_added[vol]) violation("devoptab: ums%d added twice", vol);
    g_dev_added[vol] = 1, g_dev_adds++;
    return 0;
}
void usbfs2_dev_remove(int vol) {
    if (!g_dev_added[vol]) violation("devoptab: ums%d removed while absent", vol);
    g_dev_added[vol] = 0, g_dev_removes++;
}

// live server objects / client handles
static int live(int type) {
    int n = 0;
    for (u32 i = 2; i < MAX_OBJ; i++) n += g_obj[i].type == type;
    return n;
}
static int live_h(int kind) {
    int n = 0;
    for (int i = 1; i < MAX_H; i++) n += g_h[i].kind == kind && g_h[i].open;
    return n;
}

// Between drives exactly the client session, its state event and the root stay open.
static int balanced(const char* where) {
    const int ok = live(OT_IFACE) == 0 && live(OT_EP) == 0 && live(OT_CLIENT) == 1 && g_root_open && live_h(H_EPEVT) == 0 &&
                   live_h(H_TMEM) == 0 && live_h(H_STATE) == 1 && g_st.svc_events_live == 0;
    if (!ok)
        printf("    unbalanced at %s: iface %d ep %d client %d root %d epevt %d tmem %d state %d svc-events %llu\n", where,
               live(OT_IFACE), live(OT_EP), live(OT_CLIENT), g_root_open, live_h(H_EPEVT), live_h(H_TMEM), live_h(H_STATE),
               (unsigned long long)g_st.svc_events_live);
    return ok;
}

