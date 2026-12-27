// MSVC C++ exceptions for translated code (32-bit x86): what _CxxThrowException's RaiseException does on
// Windows, from the tables the compiler left in the image. See scimitar/runtime.h (GuestCatch, eh_frame).
//
// Each function with destructors or try blocks links a registration {previous, handler, state} into the chain at
// fs:0; its frame pointer is the registration + 12. The handler is a stub, `mov eax, offset FuncInfo; jmp
// __CxxFrameHandler`. FuncInfo: magic, number of states, unwind map {to state, funclet}, number of try blocks,
// try map {low, high, catch high, number of handlers, handlers {adjectives, type, catch object's offset from the
// frame pointer, funclet}}.
#include <cstdio>
#include <map>
#include <mutex>
#include <vector>

#include "win32.h"

namespace scimitar::win32 {
namespace {

struct Thrown {
    uint32_t object, info;
};
thread_local std::vector<Thrown> t_handling;  // exceptions whose catch block is running (for `throw;`)

uint32_t func_info(uint32_t handler) {
    static std::mutex lock;
    static std::map<uint32_t, uint32_t> known;
    std::lock_guard<std::mutex> l(lock);
    if (const auto it = known.find(handler); it != known.end()) return it->second;
    uint32_t info = 0;
    if (find_function_containing(handler) || handler < kHostFnBase) {
        const uint8_t* p = gptr(handler);
        for (int k = 0; k < 48 && !info; k++)
            if (p[k] == 0xb8 && p[k + 5] == 0xe9) {
                uint32_t v;
                std::memcpy(&v, p + k + 1, 4);
                if (v >= 0x10000 && (rd(v) & 0xfffffff0u) == 0x19930520u) info = v;
            }
    }
    return known[handler] = info;
}

std::string type_name(uint32_t descriptor) { return descriptor ? gstr(descriptor + 8) : ""; }

// Runs a funclet of the function whose frame pointer is `ebp`; returns its eax.
uint32_t funclet(Context& c, uint32_t fn, uint32_t ebp) {
    const uint32_t saved = c.ebp;
    c.ebp = ebp;
    const uint32_t r = call_guest(c, fn, {});
    c.ebp = saved;
    return r;
}

uint32_t thiscall(Context& c, uint32_t fn, uint32_t self, std::initializer_list<uint32_t> args) {
    c.ecx = self;
    return call_guest(c, fn, args);
}

// Runs the destructors of `registration`'s function from its current state down to `target`.
void unwind_to(Context& c, uint32_t registration, uint32_t info, int32_t target) {
    const uint32_t states = rd(info + 4), map = rd(info + 8);
    int32_t state = (int32_t)rd(registration + 8);
    for (int guard = 0; state != target && state >= 0 && (uint32_t)state < states && guard < 100000; guard++) {
        const int32_t to = (int32_t)rd(map + 8 * (uint32_t)state);
        const uint32_t action = rd(map + 8 * (uint32_t)state + 4);
        wr(registration + 8, (uint32_t)to);
        if (action) funclet(c, action, registration + 12);
        state = to;
    }
    wr(registration + 8, (uint32_t)target);
}

}  // namespace

// RaiseException(0xe06d7363, ..., {magic, object, ThrowInfo}): does not return to the thrower.
void cxx_throw(Context& c, uint32_t object, uint32_t info) {
    if (!object && !info) {  // `throw;`
        if (t_handling.empty()) fatal("a C++ exception was thrown again with none being handled");
        object = t_handling.back().object, info = t_handling.back().info;
    }
    // The types the object can be caught as.
    const uint32_t list = info ? rd(info + 12) : 0;
    const uint32_t count = list ? rd(list) : 0;
    const std::string first = count ? type_name(rd(rd(list + 4) + 4)) : "?";
    const std::string text = first == ".PAD" || first == ".PBD" ? gstr(rd(object)) : "";
    static int told = 0;
    if (told++ < 200) std::fprintf(stderr, "exception: %s %s\n", first.c_str(), text.c_str());

    for (uint32_t reg = rd(c.fs_base); reg && reg != 0xffffffffu; reg = rd(reg)) {
        const uint32_t fi = func_info(rd(reg + 4));
        if (!fi) continue;
        const int32_t state = (int32_t)rd(reg + 8);
        const uint32_t tries = rd(fi + 12), try_map = rd(fi + 16);
        for (uint32_t t = 0; t < tries; t++) {
            const uint32_t tb = try_map + 20 * t;
            const int32_t low = (int32_t)rd(tb), high = (int32_t)rd(tb + 4);
            if (state < low || state > high) continue;
            for (uint32_t h = 0; h < rd(tb + 12); h++) {
                const uint32_t handler = rd(tb + 16) + 16 * h;
                const uint32_t adjectives = rd(handler), wanted = rd(handler + 4);
                uint32_t as = 0;  // the catchable type that matches
                bool match = !wanted || type_name(wanted).empty();
                for (uint32_t k = 0; k < count && !match; k++) {
                    const uint32_t ct = rd(list + 4 + 4 * k);
                    if (type_name(rd(ct + 4)) == type_name(wanted)) match = true, as = ct;
                }
                if (!match) continue;

                // Found. Frames inside the catching one: their destructors, innermost first.
                for (uint32_t inner = rd(c.fs_base); inner != reg; inner = rd(inner))
                    if (const uint32_t ifi = func_info(rd(inner + 4))) unwind_to(c, inner, ifi, -1);
                wr(c.fs_base, reg);
                unwind_to(c, reg, fi, low);
                wr(reg + 8, (uint32_t)(high + 1));
                const uint32_t ebp = reg + 12;
                // The catch variable.
                const int32_t at = (int32_t)rd(handler + 8);
                if (at && wanted && as) {
                    const uint32_t dest = ebp + (uint32_t)at, source = object + rd(as + 8);
                    const uint32_t size = rd(as + 20), copy = rd(as + 24);
                    if (adjectives & 8) wr(dest, source);  // by reference
                    else if ((rd(as) & 1) || !copy) std::memmove(gptr(dest), gptr(object), size);
                    else thiscall(c, copy, dest, {source});
                }
                t_handling.push_back({object, info});
                const uint32_t resume = funclet(c, rd(handler + 12), ebp);
                t_handling.pop_back();
                if (const uint32_t destroy = info ? rd(info + 4) : 0) thiscall(c, destroy, object, {});
                c.ebp = ebp;
                c.esp = rd(ebp - 0x10);
                throw GuestCatch{reg, resume};
            }
        }
    }
    fatal("a C++ exception was not caught (%s %s)", first.c_str(), text.c_str());
}

}  // namespace scimitar::win32
