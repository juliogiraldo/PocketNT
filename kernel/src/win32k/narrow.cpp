// Structures of messages and hooks as x86 programs have them.
#include "narrow.hpp"

#include <cstring>

#include "../image.hpp"
#include "window.hpp"

namespace pn::win32k {

namespace {
// Fields: P is a pointer, a handle or another integer of the size of one; I has 4 bytes for everyone.
constexpr char kCreate[] = "PPPPIIIIIPPI", kMdiCreate[] = "PPPIIIIIP", kWindowPos[] = "PPIIIII", kNcCalcSize[] = "IIIIIIIIIIIIP",
               kMeasureItem[] = "IIIIIP", kDrawItem[] = "IIIIIPPIIIIP", kDeleteItem[] = "IIIPP", kCompareItem[] = "IIPIPIPI",
               kCopyData[] = "PIP", kMsg[] = "PIPPIII", kCbtCreate[] = "PP",
               kCbtActivate[] = "IP", kMouseHook[] = "IIPIPI", kKeyboardLl[] = "IIIIP", kMouseLl[] = "IIIIIP";
}  // namespace

Narrow::Part::Part(u64 w, const char* f) : wide(w), narrow(heap_alloc(4 * std::strlen(f))), fields(f) { copy(true); }
Narrow::Part::~Part() { heap_free(narrow); }

void Narrow::Part::copy(bool out) const {
    u64 w = wide, n = narrow;
    for (const char* f = fields; *f; ++f, n += 4) {
        const bool pointer = *f == 'P';
        if (pointer) w = (w + 7) & ~7ull;
        u32& small = *gp<u32>(n);
        if (out) small = *gp<u32>(w);
        // What the program left alone keeps its upper half.
        else if (small != *gp<u32>(w)) pointer ? void(*gp<u64>(w) = static_cast<u64>(i64(static_cast<i32>(small)))) : void(*gp<u32>(w) = small);
        w += pointer ? 8 : 4;
    }
}

void Narrow::make(const char* fields) {
    part = std::make_unique<Part>(lp, fields);
    lp = part->narrow;
}

void Narrow::nest(u32 at, Narrow&& n) {
    if (!n.part) return;
    inner = std::make_unique<Narrow>(std::move(n));
    inner_at = at;
    *gp<u32>(part->narrow + at) = static_cast<u32>(inner->lp);
}

void Narrow::back() {
    if (inner) {
        inner->back();
        *gp<u32>(part->narrow + inner_at) = static_cast<u32>(inner->part->wide);
    }
    if (part) part->copy(false);
}

Narrow Narrow::message(u32 msg, u64 wp, u64 lp) {
    Narrow n(lp);
    if (!g_wow || lp < 0x10000) return n;
    switch (msg) {
    case 0x01: case 0x81: n.make(kCreate); break;     // WM_CREATE, WM_NCCREATE
    case 0x46: case 0x47: n.make(kWindowPos); break;  // WM_WINDOWPOSCHANGING, WM_WINDOWPOSCHANGED
    case 0x83:                                        // WM_NCCALCSIZE
        if (!wp) break;  // a RECT
        n.make(kNcCalcSize);
        n.nest(0x30, message(0x46, 0, *gp<u64>(n.part->wide + 0x30)));
        break;
    case 0x2B: n.make(kDrawItem); break;     // WM_DRAWITEM
    case 0x2C: n.make(kMeasureItem); break;  // WM_MEASUREITEM
    case 0x2D: n.make(kDeleteItem); break;   // WM_DELETEITEM
    case 0x39: n.make(kCompareItem); break;  // WM_COMPAREITEM
    case 0x4A: n.make(kCopyData); break;     // WM_COPYDATA
    case 0x220: n.make(kMdiCreate); break;   // WM_MDICREATE
    }
    return n;
}

Narrow Narrow::hook(i32 type, u32 code, u64 wp, u64 lp) {
    (void)wp;
    Narrow n(lp);
    if (!g_wow || lp < 0x10000) return n;
    switch (type) {
    case WH_MSGFILTER: case WH_SYSMSGFILTER: case WH_GETMESSAGE: n.make(kMsg); break;
    case WH_MOUSE: n.make(kMouseHook); break;
    case WH_KEYBOARD_LL: n.make(kKeyboardLl); break;
    case WH_MOUSE_LL: n.make(kMouseLl); break;
    case WH_CBT:
        if (code == HCBT_CREATEWND) {
            n.make(kCbtCreate);
            n.nest(0, message(0x81, 0, *gp<u64>(n.part->wide)));
        } else if (code == HCBT_ACTIVATE) {
            n.make(kCbtActivate);
        } else if (code == HCBT_CLICKSKIPPED) {
            n.make(kMouseHook);
        }
        break;
    }
    return n;
}

}  // namespace pn::win32k
