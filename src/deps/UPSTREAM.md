# Dependency revisions

Detonate builds against the system WavPack, libopenmpt, and zlib libraries.
The SDL loader and optional GPU tests use SDL3. The Windows verification build
used WavPack 5.9.0, libopenmpt 0.8.10, zlib 1.4 (MSYS2 package 1.4-3), and SDL 3.4.22.

| Vendored dependency | Source revision |
| --- | --- |
| Dear ImGui | [`f81df82`](https://github.com/ocornut/imgui/tree/f81df82ba56d69b58adf881525f1f0ca980c3677) |
| ImGuiFileDialog | [`badc2be`](https://github.com/aiekick/ImGuiFileDialog/tree/badc2befb4083cdc3db335d7c9f2408dc25aeb03) |
| Fork Awesome | [1.2.0](https://github.com/ForkAwesome/Fork-Awesome/tree/1.2.0) |
| ImGuiColorTextEdit | [Editor provenance](ImGuiColorTextEdit/UPSTREAM.md) |
| stb | [`2186693`](https://github.com/nothings/stb/tree/21866938dc8288aec83f31bb02e655a0d3847cd7) |
| dr_libs | [`dfbebc3`](https://github.com/mackron/dr_libs/tree/dfbebc36e7a17a0f9511798c1bd77d96f0e74413) |
| minimp4 | [`67a67d0`](https://github.com/lieff/minimp4/tree/67a67d0c5cd96c12131c52c067fe0db2a4fd123f) |
| dirent | [`31db647`](https://github.com/tronkko/dirent/tree/31db6474b5231c180bd4618c8c90e43af50c86d0) |
| cmdline | [`e4cd007`](https://github.com/tanakh/cmdline/tree/e4cd007fb8f0314002d9a5b4d82939106e4144e4) |
| Game Music Emu | [`579fc3b`](https://github.com/libgme/game-music-emu/tree/579fc3b64ae20fe3c1adbd4561c44c9f222136b9) |
| emu2413 | [`cfcf038`](https://github.com/digital-sound-antiques/emu2413/tree/cfcf0386c8bc1eba283cd032c5e27e75ee10d94d) |
| libvgm | [`b27cbcd`](https://github.com/ValleyBell/libvgm/tree/b27cbcd54955513c4a4d88b5f5ebd9e853acca0d) |
| ymfm | [`7c14828`](https://github.com/aaronsgiles/ymfm/tree/7c14828549bcfc0fde5347aa32518eb25386d68b) |
| unarr | [`834ed49`](https://github.com/selmf/unarr/tree/834ed49f82a4a4eba5baab033b72e38d0538793c), with [Detonate patches](unarr/DETONATE-PATCHES.md) |
| libretro-common | [Audio subset provenance](libretro-common/UPSTREAM.md) |
| libretro API header | [`9b5212a`](https://github.com/libretro/RetroArch/tree/9b5212a403dfe5043d8faba8c9c7ccd3e32e28c0/libretro-common/include) |
| rePlayer backends | [`67be78c`](https://github.com/arnaud-neny/rePlayer/tree/67be78cbe7fb50335de3c6a49516d323c55f6ed4/source/Replays), with local patches and component provenance under [replays](replays) |
| n64emu | [USF build provenance](replays/N64Emu/UPSTREAM.md) |
| libsidplayfp | [3.2.0](https://github.com/libsidplayfp/libsidplayfp/releases/tag/v3.2.0) |
| libReSIDfp | [1.3.0](https://github.com/libsidplayfp/libresidfp/releases/tag/v1.3.0), with Detonate's stereo changes |
| klystron | [`989fafc`](https://github.com/kometbomb/klystron/tree/989fafc4fffb1bb881ab677fe52eb34527e08129), with a memory I/O adapter |
| playback-pretracker | [PreTracker provenance](replays/PreTracker/UPSTREAM.md) |
| SpessaSynth Core C | [`da2483b`](https://github.com/kode54/spessasynth_core_c/tree/da2483b51d80b1522a48e5e9882575e5141f8926) |
| S-MU2000 | [`4a28b9f`](https://github.com/tarboh/S-MU2000/tree/4a28b9f073258c090d5677d617c0b6165939dedd) |
| Gearmulator 88emu | [`d567419`](https://github.com/dsp56300/gearmulator/tree/d56741906314bd0e4d3722e2939da8c7b7804aca) |
| DSP56300 support and AsmJit | [`8b73196`](https://github.com/dsp56300/dsp56300/tree/8b731966f9792789adc39fe180a8cf68508f816a) and [its AsmJit pin](https://github.com/dsp56300/asmjit/tree/3577608cab0bc509f856ebf6e41b2f9d9f71acc4) |

The ImGui software renderer by Emil Ernerfeldt and Dear ImGui's OpenGL backend
carry Detonate-specific adaptations. The older V2M and TFMX replayers are local
ports. Musepack's published SV8 source release is r475. [Musepack source releases](https://www.musepack.net/index.php?pg=src)
