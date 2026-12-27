// The game's own DLLs (fgamex86.dll: the game, cgamex86.dll: its client side), recompiled with the executable
// and loaded at their own addresses when the engine asks for them, and the two libraries the engine loads by
// name that the port provides itself: opengl32 (shim_gl.cpp) and mss32, the Miles Sound System (shim_mss.cpp).
#include <cstdio>
#include <map>
#include <memory>

#include "macho.h"
#include "port.h"
#include "win32.h"

using namespace scimitar;
using namespace scimitar::win32;

namespace {
constexpr uint32_t kGl = 0x6f010000u, kMss = 0x6f020000u;

struct Module {
    std::unique_ptr<recomp::Image> image;
    int refs = 0;
};
std::map<std::string, Module> g_dlls;  // "fgamex86", "cgamex86"
std::map<std::string, uint32_t> g_bound;

bool is_game_dll(const std::string& base) { return base == "fgamex86" || base == "cgamex86"; }

// The sections as the file has them (so a DLL loaded again starts with fresh data), and its imports.
void map_image(const recomp::Image& img) {
    for (const recomp::Segment& s : img.segments()) {
        if (s.vmsize == 0) continue;
        mem().commit(s.vmaddr, s.vmsize);
        std::memset(gptr(s.vmaddr), 0, s.vmsize);
        const uint32_t n = std::min(s.filesize, s.vmsize);
        if (s.fileoff + n <= img.data().size()) std::memcpy(gptr(s.vmaddr), img.data().data() + s.fileoff, n);
    }
    for (const auto& [slot, imp] : img.stubs()) {
        uint32_t& addr = g_bound[imp.name];
        if (!addr) {
            const ImportEntry* e = find_import(imp.name.c_str());
            if (!e) fatal("%s is imported but has no implementation", imp.name.c_str());
            addr = register_host_function(e->fn, e->name);
        }
        wr(slot, addr);
    }
}

uint32_t load(Context& c, const std::string& asked) {
    const bool only_if_loaded = !asked.empty() && asked[0] == '?';
    const std::string base = only_if_loaded ? asked.substr(1) : asked;
    if (base == "opengl32") return kGl;
    if (base == "mss32") return port::sound_available() ? kMss : 0;
    if (!is_game_dll(base)) return 0;
    Module& m = g_dlls[base];
    if (only_if_loaded) return m.refs ? m.image->image_base() : 0;
    if (!m.image) m.image = std::make_unique<recomp::Image>(process().host_dir + "/" + base + ".dll");
    if (m.refs++ == 0) {
        map_image(*m.image);
        std::fprintf(stderr, "alice: %s.dll loaded at %08x\n", base.c_str(), m.image->image_base());
        // DllMain through the C runtime's start-up: (module, DLL_PROCESS_ATTACH, 0)
        if (!call_guest(c, m.image->entry(), {m.image->image_base(), 1, 0})) fatal("%s.dll would not start", base.c_str());
    }
    return m.image->image_base();
}

bool unload(Context& c, uint32_t handle) {
    if (handle == kGl || handle == kMss) return true;
    for (auto& [name, m] : g_dlls)
        if (m.image && m.image->image_base() == handle) {
            if (m.refs > 0 && --m.refs == 0) {
                call_guest(c, m.image->entry(), {handle, 0, 0});  // DLL_PROCESS_DETACH
                std::fprintf(stderr, "alice: %s.dll unloaded\n", name.c_str());
            }
            return true;
        }
    return false;
}

bool find(uint32_t handle, const std::string& fn, uint32_t* addr) {
    if (handle == kGl) return *addr = port::gl_proc(fn), true;
    if (handle == kMss) return *addr = port::mss_proc(fn), true;
    for (auto& [name, m] : g_dlls)
        if (m.image && m.image->image_base() == handle) {
            *addr = 0;
            for (const recomp::Export& e : m.image->exports())
                if (e.name == fn) *addr = e.addr;
            return true;
        }
    return false;
}

bool path(uint32_t handle, std::string* out) {
    for (auto& [name, m] : g_dlls)
        if (m.image && m.image->image_base() == handle) return *out = process().game_dir + "\\" + name + ".dll", true;
    return false;
}
}  // namespace

void port::install_modules() { g_module_hooks = {load, unload, find, path}; }
