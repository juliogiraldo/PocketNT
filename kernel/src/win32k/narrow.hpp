// What the lParam of a message or hook points at, for the window procedures of an x86 program.
#pragma once
#include <memory>

#include "internal.hpp"

namespace pn::win32k {

// The structures of the public headers with 4-byte pointers. wow64win.dll passes the lParam of the callbacks used here as it
// is, so the program would read the 64-bit ones. Does nothing in other programs and for messages without such a structure.
class Narrow {
public:
    u64 lp;  // what to pass

    static Narrow message(u32 msg, u64 wp, u64 lp);
    static Narrow hook(i32 type, u32 code, u64 wp, u64 lp);
    void back();  // takes over what the program changed

    Narrow(Narrow&&) = default;

private:
    struct Part {
        u64 wide, narrow;
        const char* fields;
        Part(u64 w, const char* f);
        ~Part();
        void copy(bool out) const;
    };
    explicit Narrow(u64 lp0) : lp(lp0) {}
    void make(const char* fields);
    void nest(u32 at, Narrow&& inner);  // the pointer at that offset of the narrow structure points to another one

    std::unique_ptr<Part> part;
    std::unique_ptr<Narrow> inner;
    u32 inner_at = 0;
};

}  // namespace pn::win32k
