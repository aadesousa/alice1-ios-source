// The headless Linux host (tests on the server): an off-screen GL ES 3 surface from EGL, sound into a WAV file,
// and a pad driven by commands from a pipe.
//   ALICE1_SIZE=1434x660   the screen
//   ALICE1_WAV=FILE        the sound, 48 kHz stereo
//   ALICE1_CTL=FIFO        commands, one per line:
//       press NAME MS      hold a button (a b x y back start l3 r3 lb rb up down left right lt rt)
//       hold NAME | release NAME
//       ls X Y | rs X Y    sticks, -1..1, down positive
//       shot FILE          the next frame, as PPM
//       pad 0|1            unplug or plug the pad
//       key SCAN           a key by its scan code (hexadecimal): 29 console, 1c enter, 1 escape
//       type TEXT          characters, as typed
//       dump ADDR SIZE FILE  guest memory (hexadecimal)
//       threads            print where each guest thread is
//       stacks             print every host thread's stack
//       quit
#ifndef __APPLE__
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

#include "host.h"
#include "port.h"
#include "win32.h"

namespace {
using Clock = std::chrono::steady_clock;
EGLDisplay g_display = EGL_NO_DISPLAY;
EGLSurface g_surface = EGL_NO_SURFACE;
EGLContext g_context = EGL_NO_CONTEXT;

std::mutex g_lock;
host::Pad g_pad, g_told;  // the pad itself; its state at the last event
bool g_events_only = false;
Clock::time_point g_until[32], g_until_trigger[2];
std::string g_shot;
std::atomic<uint64_t> g_frames{0};

const char* const kButtons[] = {"a", "b", "x", "y", "back", "guide", "start", "l3", "r3", "lb", "rb", "up", "down", "left", "right"};

void command(const std::string& line) {
    char what[32] = "", name[512] = "";
    float x = 0, y = 0;
    std::sscanf(line.c_str(), "%31s %511s", what, name);
    const std::string w = what, n = name;
    std::lock_guard<std::mutex> l(g_lock);
    if (w == "press" || w == "hold" || w == "release") {
        int ms = 100;
        std::sscanf(line.c_str(), "%*s %*s %d", &ms);
        const auto until = w == "press" ? Clock::now() + std::chrono::milliseconds(ms)
                                        : w == "hold" ? Clock::time_point::max() : Clock::time_point{};
        for (int k = 0; k < 15; k++)
            if (n == kButtons[k]) g_until[k] = until;
        if (n == "lt") g_until_trigger[0] = until;
        if (n == "rt") g_until_trigger[1] = until;
    } else if (w == "ls" || w == "rs") {
        std::sscanf(line.c_str(), "%*s %f %f", &x, &y);
        const int at = w == "ls" ? 0 : 2;
        g_pad.axes[at] = (int16_t)(x * 32767), g_pad.axes[at + 1] = (int16_t)(y * 32767);
    } else if (w == "axis") {  // axis N VALUE: any axis, as a worn stick or trigger might rest
        int at = 0, v = 0;
        if (std::sscanf(line.c_str(), "%*s %d %d", &at, &v) == 2 && at >= 0 && at < 6) g_pad.axes[at] = (int16_t)v;
    } else if (w == "events") {  // events 1: the pad is only read when it says something changed, as test 2 did on iOS
        g_events_only = n == "1", g_told = g_pad;
    } else if (w == "tell") {  // the event for the changes so far; without it, one was lost
        g_told = g_pad;
    } else if (w == "shot") {
        g_shot = n;
    } else if (w == "pad") {
        g_pad.connected = n == "1";
        g_pad.serial++;
    } else if (w == "dump") {  // dump ADDRESS SIZE FILE (hexadecimal): guest memory
        unsigned at = 0, size = 0;
        char to[300];
        if (std::sscanf(line.c_str(), "%*s %x %x %299s", &at, &size, to) != 3) return;
        const int f = ::open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (f < 0) return;
        if (::write(f, scimitar::win32::gptr(at), size) < 0) (void)!::write(f, "no such memory", 14);
        ::close(f);
    } else if (w == "key") {  // key SCANCODE (hexadecimal): down and up, as the window would be told
        const uint32_t scan = (uint32_t)std::strtoul(name, nullptr, 16);
        port::post_message(0x100, 0, scan << 16), port::post_message(0x101, 0, scan << 16 | 0xc0000000u);
    } else if (w == "type") {  // type TEXT: characters, for the console
        const char* text = std::strstr(line.c_str(), "type ");
        for (text += 5; *text && *text != '\n'; text++) port::post_message(0x102, (uint8_t)*text, 0);
    } else if (w == "threads") {
        scimitar::win32::print_threads();
    } else if (w == "stacks") {
        // Every host thread prints its own stack from a signal handler.
        signal(SIGUSR2, [](int) {
            static std::atomic_flag busy = ATOMIC_FLAG_INIT;
            while (busy.test_and_set()) usleep(1000);
            dprintf(2, "stack of thread %d\n", gettid());
            void* f[40];
            backtrace_symbols_fd(f, backtrace(f, 40), 2);
            busy.clear();
        });
        for (const auto& t : std::filesystem::directory_iterator("/proc/self/task"))
            tgkill(getpid(), std::atoi(t.path().filename().c_str()), SIGUSR2);
    } else if (w == "quit") {
        std::fprintf(stderr, "host: quit after %llu frames\n", (unsigned long long)g_frames.load());
        _exit(0);
    }
}

void control_thread(const char* path) {
    // Opened for writing too, so that the pipe never ends between two commands.
    const int fd = ::open(path, O_RDWR);
    FILE* f = fd < 0 ? nullptr : ::fdopen(fd, "r");
    if (!f) return;
    char line[1024];
    while (std::fgets(line, sizeof line, f)) command(line);
}
}  // namespace

namespace host {

void size(int* w, int* h) {
    static int sw = 1434, sh = 660;
    static std::once_flag once;
    std::call_once(once, [] {
        if (const char* s = std::getenv("ALICE1_SIZE")) std::sscanf(s, "%dx%d", &sw, &sh);
        g_pad.connected = !std::getenv("ALICE1_NO_PAD");
        if (const char* p = std::getenv("ALICE1_CTL")) std::thread(control_thread, p).detach();
    });
    *w = sw, *h = sh;
}

bool gl_create() {
    if (g_context != EGL_NO_CONTEXT) return true;
    auto get = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (get) g_display = get(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    if (g_display == EGL_NO_DISPLAY) g_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(g_display, nullptr, nullptr)) return std::fprintf(stderr, "egl: no display\n"), false;
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint config[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                             EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                             EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE};
    EGLConfig cfg;
    EGLint n = 0;
    if (!eglChooseConfig(g_display, config, &cfg, 1, &n) || !n) return std::fprintf(stderr, "egl: no config\n"), false;
    int w, h;
    size(&w, &h);
    const EGLint surface[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE};
    g_surface = eglCreatePbufferSurface(g_display, cfg, surface);
    const EGLint context[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    g_context = eglCreateContext(g_display, cfg, EGL_NO_CONTEXT, context);
    return g_context != EGL_NO_CONTEXT;
}

bool gl_make_current(bool on) {
    eglBindAPI(EGL_OPENGL_ES_API);
    const bool ok = eglMakeCurrent(g_display, on ? g_surface : EGL_NO_SURFACE, on ? g_surface : EGL_NO_SURFACE,
                                   on ? g_context : EGL_NO_CONTEXT);
    static std::once_flag once;
    if (ok && on)
        std::call_once(once, [] { std::fprintf(stderr, "gl: %s, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION)); });
    if (!ok) std::fprintf(stderr, "egl: make current failed (%x)\n", eglGetError());
    return ok;
}

uint32_t gl_default_framebuffer() { return 0; }

void gl_swap() {
    std::string shot;
    {
        std::lock_guard<std::mutex> l(g_lock);
        shot.swap(g_shot);
    }
    if (!shot.empty()) {
        int w, h;
        size(&w, &h);
        GLint fb = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        std::vector<uint8_t> p((size_t)w * h * 4);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, p.data());
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)fb);
        const std::string tmp = shot + ".part";
        if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
            std::fprintf(f, "P6\n%d %d\n255\n", w, h);
            for (int y = h - 1; y >= 0; y--)
                for (int x = 0; x < w; x++) std::fwrite(&p[((size_t)y * w + x) * 4], 1, 3, f);
            std::fclose(f);
            std::rename(tmp.c_str(), shot.c_str());
        }
    }
    if (const GLenum e = glGetError()) {
        static int told = 0;
        if (told++ < 10) std::fprintf(stderr, "gl: error %x in frame %llu\n", e, (unsigned long long)g_frames.load());
    }
    eglSwapBuffers(g_display, g_surface);
    g_frames++;
    // 60 frames a second, as the phone's display would hold it to.
    static Clock::time_point next = Clock::now(), report = next;
    static uint64_t reported = 0;
    next = std::max(next + std::chrono::microseconds(16667), Clock::now() - std::chrono::microseconds(16667));
    std::this_thread::sleep_until(next);
    if (Clock::now() - report > std::chrono::seconds(10)) {
        std::fprintf(stderr, "host: %.1f frames a second\n", (g_frames - reported) / 10.0);
        report = Clock::now(), reported = g_frames;
    }
}

Pad pad() {
    std::lock_guard<std::mutex> l(g_lock);
    Pad p = g_events_only ? g_told : g_pad;
    p.live = p.connected;
    const auto now = Clock::now();
    for (int k = 0; k < 15; k++)
        if (g_until[k] > now) p.buttons |= 1u << k;
    for (int k = 0; k < 2; k++)
        if (g_until_trigger[k] > now) p.axes[4 + k] = 32767;
    return p;
}

void rumble(float strength, uint32_t ms) {
    static int told = 0;
    if (told++ < 20) std::fprintf(stderr, "host: rumble %.2f for %u ms\n", strength, ms);
}

void audio_start(int rate) {
    std::thread([rate] {
        FILE* f = std::getenv("ALICE1_WAV") ? std::fopen(std::getenv("ALICE1_WAV"), "wb") : nullptr;
        const uint32_t huge = 0x7fffff00, bytes = (uint32_t)rate * 4;
        const uint16_t one = 1, two = 2, four = 4, bits = 16;
        const uint32_t sixteen = 16, r = (uint32_t)rate;
        if (f) {
            std::fwrite("RIFF", 1, 4, f), std::fwrite(&huge, 4, 1, f), std::fwrite("WAVEfmt ", 1, 8, f);
            std::fwrite(&sixteen, 4, 1, f), std::fwrite(&one, 2, 1, f), std::fwrite(&two, 2, 1, f);
            std::fwrite(&r, 4, 1, f), std::fwrite(&bytes, 4, 1, f), std::fwrite(&four, 2, 1, f);
            std::fwrite(&bits, 2, 1, f), std::fwrite("data", 1, 4, f), std::fwrite(&huge, 4, 1, f);
        }
        const int n = rate / 100;
        std::vector<int16_t> buf(2 * (size_t)n);
        for (auto next = Clock::now();; std::this_thread::sleep_until(next += std::chrono::milliseconds(10))) {
            mix(buf.data(), n);
            if (f) std::fwrite(buf.data(), 4, (size_t)n, f), std::fflush(f);
        }
    }).detach();
}

}  // namespace host
#endif
