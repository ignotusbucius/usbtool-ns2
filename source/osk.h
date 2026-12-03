// usbtool osk: the console's own software keyboard (the swkbd library applet) for typing a name. No file access.
#pragma once
#include <stddef.h>
#include <stdint.h>

enum { OSK_CANCELLED = 0, OSK_OK = 1, OSK_UNAVAILABLE = -1 };

// Shows the keyboard with `initial` filled in. OSK_OK with the text (UTF-8) in out, OSK_CANCELLED when the user backed
// out, OSK_UNAVAILABLE when the keyboard could not be shown (*rc = the result, for the log).
int osk_text(const char* header, const char* guide, const char* initial, const char* ok, char* out, size_t n,
             uint32_t* rc);
