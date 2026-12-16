# Detonate

A libretro audio player with a software-rendered Dear ImGui file browser.
Requires a frontend accepting XRGB8888 software video; no hardware graphics
context is requested. Video is 1280 x 720 at 60 Hz, with stereo 44.1 kHz audio.
Windows/MSYS2 and Linux builds use C++20, Meson and Ninja.

USF and miniUSF playback uses the bundled n64emu backend. Supported CPUs
provide SSE2 on x86 or NEON on ARM. The system audio dependencies are WavPack,
libopenmpt, and zlib. The SDL standalone loader and hardware tests use SDL3.
[Vendored dependency revisions](src/deps/UPSTREAM.md)

<img width="1282" height="752" alt="Screenshot 2026-09-22 020004" src="https://github.com/user-attachments/assets/e0625bfe-ded1-4835-81de-fa4f1938ee51" />

