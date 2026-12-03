// usbtool osk (5.4.0): the console's software keyboard. libounce's swkbd launches the keyboard library applet and waits
// for it; '/' and '\' are switched off on the keyboard, and the caller still checks the name with name_ok.
#include <string.h>
#include <switch.h>
#include "osk.h"

#define OSK_MAX_CHARS 255    // UTF-16 units, as FAT / exFAT long names count them (name_ok checks the bytes)

int osk_text(const char* header, const char* guide, const char* initial, const char* ok, char* out, size_t n,
             uint32_t* rc) {
    if (n) out[0] = 0;
    SwkbdConfig k;
    Result r = swkbdCreate(&k, 0);
    if (R_FAILED(r)) {
        *rc = r;
        return OSK_UNAVAILABLE;
    }
    swkbdConfigMakePresetDefault(&k);
    swkbdConfigSetHeaderText(&k, header);
    swkbdConfigSetGuideText(&k, guide);
    swkbdConfigSetInitialText(&k, initial);
    swkbdConfigSetOkButtonText(&k, ok);
    swkbdConfigSetStringLenMax(&k, OSK_MAX_CHARS);
    swkbdConfigSetStringLenMin(&k, 1);
    swkbdConfigSetKeySetDisableBitmask(&k, SwkbdKeyDisableBitmask_ForwardSlash | SwkbdKeyDisableBitmask_Backslash);
    r = swkbdShow(&k, out, n);
    swkbdClose(&k);    // 5.4.1-diag measured the work buffer: back to plain heap (attr 0) as soon as the keyboard returns
    *rc = r;
    if (R_SUCCEEDED(r)) return OSK_OK;
    if (r == MAKERESULT(Module_Libnx, LibnxError_LibAppletBadExit)) return OSK_CANCELLED;
    return OSK_UNAVAILABLE;
}
