# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(zephyr_m1 LANGUAGES C CXX)

target_include_directories(app PRIVATE
    src
    src/shared
    src/audio_engine
    src/midi_usb
)

target_sources(app PRIVATE
    src/main.cpp
    src/audio_engine/m1_synth.cpp
    src/audio_engine/m1_effects.cpp
    src/audio_engine/m1_rom_loader.cpp
    src/midi_usb/usb_midi_zephyr_c.c
    src/midi_usb/usb_midi_host.cpp
    src/midi_usb/minilab3_ui.cpp
)

# Real-time DSP optimization flags for Xtensa LX7 (ESP32-S3)
target_compile_options(app PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
    -ffast-math
)
