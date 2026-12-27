#pragma once
// What the port needs from the machine it runs on: a GL ES 3 surface, a game pad, vibration and a sound
// output. host_egl.cpp is the headless Linux one (tests), the iOS app (ios/shell.mm) has its own.
#include <cstdint>
#include <string>

namespace host {

// The drawable's size in pixels; also the only display mode the game is offered.
void size(int* w, int* h);

bool gl_create();                 // makes the context (current on no thread)
bool gl_make_current(bool on);    // on the calling thread
void gl_swap();                   // shows the frame, keeping to the display's rate
uint32_t gl_default_framebuffer();

struct Pad {
    bool connected = false;
    bool live = false;     // read from a controller, not just "nothing pressed" while there is none or the app is away
    uint32_t serial = 0;   // another number for each controller that connects
    uint32_t buttons = 0;  // bit n: kPad* below
    int16_t axes[6] = {};  // left x/y, right x/y (down positive), triggers 0..32767
};
enum { kPadA, kPadB, kPadX, kPadY, kPadBack, kPadGuide, kPadStart, kPadL3, kPadR3, kPadLB, kPadRB, kPadUp, kPadDown,
       kPadLeft, kPadRight };
Pad pad();
void rumble(float strength, uint32_t ms);  // 0 strength stops

void audio_start(int rate);  // calls mix() from then on

// ---- implemented by the port, called by the host ----

constexpr int kAudioRate = 44100;
void mix(int16_t* stereo, int frames);     // shim_mss.cpp
// Starts the game (its main thread runs on a thread of its own) and returns. `exe` is PATH/bin/alice.exe.
void start_game(const std::string& exe);   // main.cpp
// The app left the front or came back: sound stops, the game sees no input.
void set_active(bool on);

}  // namespace host
