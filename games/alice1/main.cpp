// American McGee's Alice, the 2011 Windows release recompiled: loads the executable's sections into guest
// memory, fills its import table and runs its entry point on a thread of its own. The game's two DLLs are loaded
// when the engine asks for them (shim_modules.cpp).
//   alice1 PATH/bin/alice.exe [game options]      (Linux; the iOS app calls host::start_game)
#include <execinfo.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "host.h"
#include "port.h"
#include "scimitar/guest_heap.h"
#include "scimitar/image_loader.h"
#include "scimitar/runtime.h"
#include "win32.h"

using namespace scimitar;

namespace {
std::vector<std::string> g_options;

void run(uint32_t entry) {
    constexpr uint32_t kStack = 8u << 20;
    const uint32_t stack = win32::galloc(kStack);
    static Context c;
    c.esp = stack + kStack - 64;
    c.fpu.cw = 0x027f;  // as Windows starts a thread: 53-bit precision
    win32::attach_thread(c, stack + kStack, stack);
    call_guest(c, entry, {});
    std::fprintf(stderr, "alice: the entry point returned\n");
    std::exit(0);
}

// Without this a crash would end the app with nothing in its log. Says where in the game it was and which guest
// address it touched (a small one: a field of a null object), then lets the system end the program as usual.
uint8_t* g_memory;
void report_crash(int signal, siginfo_t* info, void*) {
    static std::atomic_flag reported = ATOMIC_FLAG_INIT;
    if (reported.test_and_set()) pause();
    const intptr_t guest = (uint8_t*)info->si_addr - g_memory;
    if (guest >= 0 && guest < (1ll << 32)) std::fprintf(stderr, "crash: signal %d at guest address %08x\n", signal, (uint32_t)guest);
    else std::fprintf(stderr, "crash: signal %d at host address %p\n", signal, info->si_addr);
    if (Context* c = thread_context()) print_guest_backtrace(*c);
    std::fflush(stderr);
    void* frames[48];
    backtrace_symbols_fd(frames, backtrace(frames, 48), 2);
    ::signal(signal, SIG_DFL);
    raise(signal);
}
// "Skip intro videos". This release shows no films when it starts, only the legal notice, which the menu code
// fades in, holds for five seconds and fades out by sending itself the console line "wait MILLISECONDS; _intro".
// With the switch on the waits are one millisecond. The opening film after New Game is the story and stays (A skips it).
void skip_intro() {
    constexpr uint32_t kLine = 0x00520fb0;
    static const char kOld[] = "wait %d; _intro\n", kNew[] = "wait 1; _intro\n";
    if (std::memcmp(win32::gptr(kLine), kOld, sizeof kOld) != 0) return port::log("another version: the legal notice stays");
    std::memcpy(win32::gptr(kLine), kNew, sizeof kNew);
    port::log("intro: the legal notice is skipped");
}
}  // namespace

bool port::setting(const char* name, bool otherwise) {
    const char* v = std::getenv(name);
    return v && *v ? *v == '1' : otherwise;
}

// "My documents" for the game: a folder beside the game's, so that on the phone the saves are in the app's
// Documents folder with everything else.
std::string port::user_dir() { return win32::process().game_dir + "\\user"; }

void port::log(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "alice: %s\n", line);
}

void host::start_game(const std::string& exe) {
    static GuestMemory mem;
    static LoadedImage image = load_image(mem, exe);
    if (!image.image->is_pe()) fatal("%s is not a Windows executable", exe.c_str());
    // The option the game's own alice.bat starts it with; without it the program ends at once.
    std::vector<std::string> args{exe, "-RunningFromAlice2"};
    args.insert(args.end(), g_options.begin(), g_options.end());
    win32::load_process(mem, *image.image, exe, args, "alice1");
    port::install_modules();
    // The game writes its settings and saves without making their folders (its installer did).
    {
        const std::string dir = win32::process().host_dir + "/user/My Games/American McGee's Alice/save";
        for (size_t at = 1; at <= dir.size(); at++)
            if (at == dir.size() || dir[at] == '/') ::mkdir(dir.substr(0, at).c_str(), 0755);
    }
    if (port::setting("ALICE1_SKIP_INTRO", true)) skip_intro();
    if (chdir(win32::process().host_dir.c_str()) != 0) fatal("cannot enter %s", win32::process().host_dir.c_str());
    g_memory = mem.base();
    void* warm_up[1];
    backtrace(warm_up, 1);  // its first call may allocate, which a crash report must not
    struct sigaction action = {};
    action.sa_sigaction = report_crash;
    action.sa_flags = SA_SIGINFO;
    for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT}) sigaction(s, &action, nullptr);
    static uint32_t entry = image.image->entry();
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);
    win32::g_host_stack = 16u << 20;
#ifdef __APPLE__
    pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    pthread_t thread;
    if (pthread_create(&thread, &attr, [](void*) -> void* { return run(entry), nullptr; }, nullptr) != 0)
        fatal("no thread for the game");
}

#ifndef __APPLE__
int main(int argc, char** argv) {
    if (argc < 2) return std::fprintf(stderr, "usage: alice1 PATH/bin/alice.exe [game options]\n"), 2;
    // The path as given (an absolute one): the test folders are links to the game's files, and what the game
    // writes must land beside the links.
    const std::string real = argv[1];
    if (real[0] != '/' || access(argv[1], R_OK) != 0) return std::perror(argv[1]), 2;
    for (int k = 2; k < argc; k++) g_options.push_back(argv[k]);
    host::start_game(real);
    for (;;) pause();
}
#endif
