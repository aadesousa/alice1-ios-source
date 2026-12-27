# Provenance

What this repository is made of, where each part came from, and under which licence.

## The game (not here)

*American McGee's Alice* is not in this repository in any form: no programs, no archives, no art, sound or
text, no saves, and no translated or decompiled code. The build translates `alice.exe`, `fgamex86.dll` and
`cgamex86.dll` from your own copy into C++ in your build folder. That output is the game's code in another
form. It is never committed, and an app built from it must stay private.

Facts read out of the game's programs for the port are in the source as numbers, names and comments: a few
addresses, the names of the functions the game imports, the SHA-256 of the three programs, one console line
that is changed to skip the legal notice, and the layout of the compiler's exception tables.

## Upstream: scimitar-recomp

| What | Source | Licence |
|---|---|---|
| Everything not listed below: `recomp/`, `runtime/`, `platform/`, `games/ac1`, `games/ac2`, `games/acb`, `games/acr`, `games/pop`, `games/common`, `tests/`, `tools/`, `docs/`, `fixtures/`, `CMakeLists.txt`, `CLAUDE.md`, `LICENSE` | [T01iK/scimitar-recomp](https://github.com/T01iK/scimitar-recomp), commit `4f36655b2279205e36de9262e680687ccee3b6dc`, by Anatoliy Shulika. This repository's history is that commit's, with one commit on top | GPL-2.0-or-later |

Upstream's own third-party parts (its LZO test fixtures and vectors, its screenshots in `docs/images/`) are
described in its README and in `docs/FIXTURES.md`. This fork did not change them.

## Added by this fork (GPL-2.0-or-later)

Written for this fork and its owner's other ports on the same tree. Nothing was copied from another project
except where the table of third-party code says so.

| What | Notes |
|---|---|
| `games/alice1/main.cpp`, `port.h`, `host.h`, `shim_modules.cpp`, `shim_win.cpp`, `unused.cpp`, `CMakeLists.txt` | The port's start-up, module loading and Win32 functions |
| `games/alice1/shim_gl.cpp` | OpenGL 1.1 on OpenGL ES 3, written against the public OpenGL and OpenGL ES specifications |
| `games/alice1/gl_table.inc` | Made by `games/alice1/tools/gen_gl_table.py` from Mesa's `GL/gl.h`: only the names of the OpenGL 1.1 functions and the size of their arguments, which are facts of the API. No text of the header |
| `games/alice1/shim_mss.cpp` | A stand-in for the Miles Sound System, written from the names of the functions the game asks for and from what the game does with the results. No Miles code, headers or files |
| `games/alice1/overrides.cpp` | Two functions in the port's own words: the engine's box-and-plane test (hand-written assembly in the game that the translator cannot follow; written from what it computes) and the C runtime's `longjmp` |
| `games/alice1/host_egl.cpp` | The headless Linux host for tests |
| `games/alice1/ios/shell.mm`, `start_menu.h`, `start_menu_test.cpp`, `Info.plist`, `build.sh` | The iPhone app. Adapted from the app shell of the same author's Hotline Miami 2 port on this tree, which grew from the shell of the same author's HM Player (github.com/aadesousa/hm-player-ios, `ios/shell.mm`) |
| `games/alice1/ios/icon.py`, `games/alice1/ios/icons/*.png` | The icon: a keyhole, drawn by the script. No game art |
| `games/alice1/tools/gen.sh`, `build.sh`, `gen_gl_table.py` | The scripts used to translate and build |
| `platform/win32/cxx_eh.cpp` | C++ exceptions for translated code, written from the documented layout of the Microsoft compiler's exception tables. No code copied |
| Changes in `recomp/src/`, `runtime/`, `platform/win32/`, `platform/include/scimitar/guest_heap.h`, `platform/src/metal/backend.mm` | Exception tables and resume points in the translator, the exception frame in the runtime, fixes to the Windows layer |
| `games/acb/saves.cpp`, `games/common/haptics_ios.*`, `games/common/visible_saves.h`, and small changes in `games/acb`, `games/common`, `games/ac2/ios/ios.cmake`, `CMakeLists.txt` | Additions for *Assassin's Creed Brotherhood* on iPhone, also published in [aadesousa/scimitar-recomp](https://github.com/aadesousa/scimitar-recomp) |

## Third-party code

| What | Where | Licence | Use |
|---|---|---|---|
| [minimp3](https://github.com/lieff/minimp3) by lieff | `games/alice1/third_party/minimp3.h`, unchanged | CC0 1.0 (public domain) | Decodes the game's MP3 music and film sound. Compiled into the app |
| [Zydis and Zycore](https://github.com/zyantific/zydis) by zyantific | Not in the tree: a system package | MIT | The translator's x86 decoder. A build tool, not in the app |
| Mesa `GL/gl.h` | Not in the tree: read by `gen_gl_table.py` | MIT | Function names and argument sizes for `gl_table.inc` |
| Apple SDK frameworks (UIKit, OpenGL ES, GameController, AVFAudio, AudioToolbox and others) | Not in the tree: Xcode | Apple's SDK licence | Linked by the app |
| Mesa/EGL, a C++ compiler, lld, CMake, Ninja, ccache | Not in the tree | Their own free licences | Building and testing |

## Not used

- No open-source engine (ioquake3, FAKK2, OpenMoHAA and the like) and no code from one.
- No emulator and no run-time translator.
- No Miles Sound System files: `mss32.dll` and the files in `bin/SndDrivers` are neither loaded nor shipped.
- No code from other iPhone ports' repositories.

## Left out of the public tree

- The translated game code, the game, IPAs, logs, test output and working notes.
- A second game's port that shares the working tree, which is not published.
- The private build workflow, which needs the translated game code.
- The test scripts that drive the Linux host (start, control, screenshots, long sessions): they are written
  for one private machine.
