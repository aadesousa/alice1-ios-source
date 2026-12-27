// Functions of the game the port has in its own words, because the original cannot be translated.
#include "scimitar/runtime.h"
#include "win32.h"

namespace scimitar::overrides {
using namespace scimitar::win32;

// The engine's BoxOnPlaneSide(mins, maxs, plane) is hand-written assembly that jumps through a table it fills in
// when first called. What it computes: on which side of the plane the box lies, 1 in front, 2 behind, 3 both.
// The plane: normal (3 floats), distance (float at 12), type (byte at 16), sign bits of the normal (byte at 17).
void ov_sub_00421fa0(Context& c) {
    const float* mins = (const float*)gptr(arg(c, 0));
    const float* maxs = (const float*)gptr(arg(c, 1));
    const uint32_t plane = arg(c, 2);
    const float* normal = (const float*)gptr(plane);
    const float dist = normal[3];
    const uint8_t signs = gptr(plane)[17];
    float d1 = 0, d2 = 0;
    for (int k = 0; k < 3; k++) {
        const bool negative = signs >> k & 1;
        d1 += normal[k] * (negative ? mins[k] : maxs[k]);
        d2 += normal[k] * (negative ? maxs[k] : mins[k]);
    }
    uint32_t sides = 0;
    if (d1 >= dist) sides = 1;
    if (d2 < dist) sides |= 2;
    shim_return(c, sides);
}

// The C runtime's longjmp(buf, value). The game's own setjmp stays as it is: it stores ebp, ebx, edi, esi, esp (at
// its return address), where to go on and the exception chain. Going on there is done as for a C++ catch: the
// function that called setjmp runs under eh_frame, and the place after the call is a function of its own
// (the recompiler's --resume). The engine uses this for its errors that end a level and go back to the menu.
void ov_sub_004d7208(Context& c) {
    const uint32_t buf = arg(c, 0), value = arg(c, 1);
    const uint32_t at = rd(buf + 0x10);
    c.ebp = rd(buf), c.ebx = rd(buf + 4), c.edi = rd(buf + 8), c.esi = rd(buf + 12);
    wr(c.fs_base, rd(buf + 0x18));
    c.eax = value ? value : 1;
    c.esp = at + 4;
    throw GuestCatch{at, rd(buf + 0x14)};
}

}  // namespace scimitar::overrides
