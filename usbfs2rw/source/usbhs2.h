// usbfs2rw usbhs2: the Switch 2 usb:hs client (domain form), READ-WRITE mass storage. The protocol is usbbotprobe's
// and usbfs2 v1b's, with an IN buffer of 0x2000 (one-page data phase + the
// CSW page) and an OUT buffer of 0x2000 (CBW page + one-page data-out phase), each bound once. Callers must serialise
// (usbfs2.c holds one mutex around every call).
#pragma once
#include <stdint.h>
#include "blk.h"

// Once per process: sm GetService("usb:hs"), ConvertCurrentObjectToDomain, root cmd 0 OpenClientSession (domain,
// mass-storage filter 8/6/0x50), client cmd 0 GetStateChangeEvent. The session stays open until uhs2_close().
int uhs2_open(void);
// QueryAvailableInterface, AcquireInterface, OpenEndpoint OUT + IN, per endpoint: NEW heap pages (svcQueryMemory-checked),
// report tmem (Perm_Rw), ONE BindBuffer per new endpoint object, completion event. At most USBHS2_MAX_ATTACHES
// interfaces per process, not within USBHS2_ATTACH_GAP_MS of the previous attempt, never to the interface id detached
// last (the same attachment of a drive that failed: it must be unplugged and plugged in again), never again after a
// BindBuffer / tmem / memory-guard failure. HOTPLUG.md has the server-side evidence.
int uhs2_attach(void);
// 1 when an attach may be tried now: the client state event fired since the last attempt (latched; an interface was
// assigned to this session, e.g. a drive was plugged in), nothing is attached, the gap has passed and the bound is not
// reached. Consumes the latch only when it returns 1.
int uhs2_attach_due(void);
// The BlkTransport over the attached interface (every OUT send re-checks the CBW bytes with bot_check_cbw; send_data
// only follows a WRITE(10) CBW, with exactly its length).
void uhs2_transport(BlkTransport* t);
// Cancel an outstanding transfer, close the endpoints, THEN tmemClose + free, close the interface and the events. The
// client session and the root session stay open (closing them re-enumerates the drive).
void uhs2_detach(void);
// uhs2_detach, then close the state event, the client and the root session.
void uhs2_close(void);
int uhs2_attached(void);
// 1 when the client state-change event fired since the last call (blk's consumer; the attach latch is separate).
int uhs2_state_changed(void);
// Interfaces acquired so far in this process.
uint32_t uhs2_attach_count(void);
// Device identity of the attached interface (from the profile).
void uhs2_identity(uint32_t* iface_id, uint16_t* vid, uint16_t* pid);

#define USBHS2_MAX_ATTACHES 32   // v4 hot-swap: interfaces acquired per process (HOTPLUG.md); every one is closed again
#define USBHS2_ATTACH_GAP_MS 1000    // v4: at least this long between two attach attempts
