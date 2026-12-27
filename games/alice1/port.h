#pragma once
// What the parts of the Alice port ask of each other.
#include <cstdint>
#include <string>

namespace port {

void install_modules();                      // shim_modules.cpp
uint32_t gl_proc(const std::string& name);   // shim_gl.cpp: a guest address for an opengl32 function, or 0
uint32_t mss_proc(const std::string& name);  // shim_mss.cpp: the same for mss32
bool sound_available();
void game_size(int* w, int* h);             // shim_gl.cpp: the game's 16:9 picture, in pixels
void gl_swap();                              // shim_gl.cpp: the frame is done
void post_message(uint32_t msg, uint32_t wparam, uint32_t lparam);  // shim_win.cpp: to the game's window
std::string user_dir();                      // main.cpp: the Windows path the game gets for "my documents"

// Settings from the start screen (the environment on Linux): ALICE1_SKIP_INTRO, ALICE1_VIBRATION.
bool setting(const char* name, bool otherwise);
[[gnu::format(printf, 1, 2)]] void log(const char* fmt, ...);  // a line in the log ("alice: ...")

}  // namespace port
