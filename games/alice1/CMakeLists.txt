# American McGee's Alice (the 2011 Windows release), recompiled: alice.exe with fgamex86.dll and cgamex86.dll.
# A project of its own: it builds on Linux (for testing) and iOS.
#   cmake -S games/alice1 -B BUILD -G Ninja -DALICE1_GEN_DIR=DIR   (DIR holds the translated exe_*.cpp, fg_*.cpp, cg_*.cpp)
cmake_minimum_required(VERSION 3.20)
project(alice1 CXX C)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
add_compile_options(-ffp-contract=off)
set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(ALICE1_GEN_DIR "" CACHE PATH "The translated game code")
option(ALICE1_OWN_ONLY "Compile the port's own code without the translated game" OFF)
if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
endif()
# arm64: keep x86's order of loads and stores between threads (scimitar/guest_ops.h); A12 and later have ldapr.
if(CMAKE_OSX_ARCHITECTURES STREQUAL arm64 OR CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    add_compile_definitions(SCIMITAR_TSO)
    add_compile_options(-march=armv8.3-a)
endif()
# The DLLs sit at 0x10000000 and 0x30000000: the heap goes above them (guest_heap.h).
add_compile_definitions(SCIMITAR_COMPACT_HEAP_BASE=0x40000000u SCIMITAR_COMPACT_HEAP_SIZE=0x3f000000u)

if(NOT ALICE1_OWN_ONLY)
file(GLOB GEN CONFIGURE_DEPENDS ${ALICE1_GEN_DIR}/exe_*.cpp ${ALICE1_GEN_DIR}/fg_*.cpp ${ALICE1_GEN_DIR}/cg_*.cpp)
if(NOT GEN)
    message(FATAL_ERROR "ALICE1_GEN_DIR holds no translated code")
endif()
add_library(alice1_full OBJECT ${GEN})
target_include_directories(alice1_full PRIVATE ${ROOT}/runtime/include)
target_compile_options(alice1_full PRIVATE -O2 -g0 -w -fno-math-errno)
endif()

find_package(Threads REQUIRED)
file(GLOB OWN CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp)
set(SRC ${OWN}
    ${ROOT}/runtime/src/guest_memory.cpp ${ROOT}/runtime/src/image_loader.cpp ${ROOT}/runtime/src/runtime.cpp
    ${ROOT}/runtime/src/sse.cpp ${ROOT}/runtime/src/x87.cpp
    ${ROOT}/recomp/src/macho.cpp ${ROOT}/recomp/src/pe.cpp ${ROOT}/platform/src/guest_heap.cpp
    ${ROOT}/platform/win32/core.cpp ${ROOT}/platform/win32/kernel32.cpp ${ROOT}/platform/win32/kernel32_file.cpp
    ${ROOT}/platform/win32/kernel32_sync.cpp ${ROOT}/platform/win32/cxx_eh.cpp)
if(APPLE)
    list(APPEND SRC ${CMAKE_CURRENT_SOURCE_DIR}/ios/shell.mm)
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/ios/shell.mm PROPERTIES COMPILE_OPTIONS
        "-fobjc-arc;-Wno-deprecated-declarations")
endif()
add_library(alice1_own OBJECT ${SRC})
target_include_directories(alice1_own PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${ROOT}/runtime/include ${ROOT}/platform/include
    ${ROOT}/platform/win32 ${ROOT}/recomp/src)
target_compile_options(alice1_own PRIVATE -g -O2 -Wall)
if(APPLE)
    target_compile_definitions(alice1_own PRIVATE GLES_SILENCE_DEPRECATION)
endif()
if(ALICE1_OWN_ONLY)
    return()
endif()
add_executable(alice1 $<TARGET_OBJECTS:alice1_own> $<TARGET_OBJECTS:alice1_full>)
target_link_libraries(alice1 PRIVATE Threads::Threads)
if(APPLE)
    foreach(f UIKit Foundation CoreFoundation CoreGraphics QuartzCore OpenGLES AVFAudio AudioToolbox GameController
              CoreHaptics Security)
        target_link_libraries(alice1 PRIVATE "-framework ${f}")
    endforeach()
    target_link_options(alice1 PRIVATE -Wl,-dead_strip)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(EGL REQUIRED IMPORTED_TARGET egl)
    target_link_libraries(alice1 PRIVATE PkgConfig::EGL GLESv2 dl)
    target_link_options(alice1 PRIVATE -fuse-ld=lld -rdynamic)
endif()
