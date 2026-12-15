# n64emu

![n64emu](https://user-images.githubusercontent.com/56025978/170892431-f2e70f44-1a40-4dc6-975d-0a89d00a8589.png)

## What?

Personal N64 emulator code playset for anything with:

* **x86/x86-64 CPUs with SSE2, or ARMv7/AArch64 CPUs with NEON**.
* **Modern Windows/modern Linux**
* **GCC/G++ 9 or newer with C++17 support**
* CPU with 2 or more cores.

## How?

Making a garbage fire by hacking on parallel-n64 until almost nothing of the original core remains.

This includes:
- Native RSP execution for graphics, audio and custom microcode.
- Vectorised+threaded LLE RDP (SoftRDP).
- Cycle-based JITs for both RSP and main CPU.
- Cycle-based timing of all components, including RDP stalls/delays.
- Cacheless CPU timing in the optional Cycle timing Off profile.
- Cartridge ROM images up to 252 MiB.
- Aleck64 arcade cartridges and iQue Player game images.
- USF playback support.

Many bits of info was gleaned from CEN64 and Ares. \
SoftRDP is used for the RDP renderer. RSP emulator derived from parallel-rsp. \
Many thanks to the authors of these emulators. \
Thanks to [LongplayArchive](https://www.youtube.com/user/Longplayarchive) for the useful NTSC N64 hardware reference behaviour recordings. \
Thanks also to kev4cards for the verified-as-hardware YouTube recordings for real game analysis.

This emulator fork is based on  **very** extensive tests such as:
- Lemmy's nemu64-test
- Wiseguy's cache timing tests
- Thar0's RDP timing/CPU instruction tests
- Dillonb's rsp-ruination
- Various demoscene demos which exercise RDP/RSP/main CPU timing, and weird Nintendo 64 hardware quirks.

## Building

The compiled ROM database uses save, controller-pak and region metadata from
the [MiSTer N64 ROM Database](https://github.com/MiSTer-devel/N64_ROM_Database).
The [source data and its GPL-3.0 license](data/mister) accompany the generated
header. Run `python tools/update_mister_rom_database.py --check` to verify it.

### Windows x64 standalone

The standalone build uses MSYS2 with UCRT64 GCC/G++, Python, Meson, Ninja,
and GNU Make. From the repository root, run `standalone\build.bat` to build
`standalone\build\n64emu.exe`. Add `-Test` to run the standalone tests after
building. If MSYS2 is installed somewhere other than `C:\msys64`, pass
`-Msys2Root "D:\msys64"` with the installation path.

On a fresh launch without a ROM argument, choose folders in **Set up directories**
and select **Continue** to open the ROM browser. On later launches, the ROM
browser opens directly. Use **Settings → Interface → Directories** to change its
starting folder or the separate savestate and battery save (`.srm`) folders. Both save
locations default to `saves\n64emu` beside the executable. The SRAM location
applies when you next open a ROM.

Open a ZIP or 7z archive directly if it contains a single cartridge ROM,
an iQue `.cmd` and its matching payload, or a complete Aleck64 set. Use
**File → Save screenshot...** to save the current game frame at the emulator's
output resolution. PNG is the default. Use `.jpg` or `.jpeg` in the filename
to save a JPEG. Command-line `--capture` saves the full
emulator window as PNG, JPEG, or BMP.

### Libretro and USF libraries

Linux builds require GNU Make and GCC/G++ 9 or newer. On Debian/Ubuntu, install
`build-essential`.
For an i686 build on an x86-64 host, also install `gcc-multilib g++-multilib`
and the 32-bit C/C++ development libraries. Select GCC 9 explicitly with
`CC=gcc-9 CXX=g++-9` when multiple compiler versions are installed.
The build tracks both compiler versions and target triples and rebuilds objects
when the selected toolchain changes.

| Target | Build command | Libretro output | USF playback library output (`USF=1`) |
| --- | --- | --- | --- |
| Windows x64, MinGW-w64 | `make -j8 platform=win64` | `n64emu_libretro.dll` | `build/usf/x64/n64emu_usf.dll` |
| Windows x86, MinGW-w64 | `make -j8 platform=win32` | `n64emu_libretro.dll` | `build/usf/Win32/n64emu_usf.dll` |
| Linux x86-64 | `make -j8 platform=linux-x86_64` | `n64emu_libretro.so` | `n64emu_usf.so` |
| Linux i686, with multilib and 32-bit development libraries | `make -j8 platform=linux-i686` | `n64emu_libretro.so` | `n64emu_usf.so` |
| Linux ARMv7 hard-float, NEON | `make -j8 platform=unix ARCH=arm` | `n64emu_libretro.so` | `n64emu_usf.so` |
| Linux AArch64 | `make -j8 platform=unix ARCH=aarch64` | `n64emu_libretro.so` | `n64emu_usf.so` |
| Raspberry Pi 4, 64-bit Raspberry Pi OS | `make -j8 platform=rpi4` | `n64emu_libretro.so` | `n64emu_usf.so` |
| Raspberry Pi 5, 64-bit Raspberry Pi OS | `make -j8 platform=rpi5` | `n64emu_libretro.so` | `n64emu_usf.so` |

The Windows aliases select both the architecture and matching MinGW C/C++ tools.
They use MSYS2's `/mingw32/bin` or `/mingw64/bin` when installed; otherwise the
`i686-w64-mingw32-` or `x86_64-w64-mingw32-` tools must be on `PATH`.
Explicit `CC`, `CXX` and `CROSS_COMPILE` overrides remain supported.
`platform=win ARCH=x86` and `platform=win ARCH=x86_64` remain available.
The Linux aliases use the host compiler with `-m64` or `-m32`; the existing
`platform=unix ARCH=x86_64` and `platform=unix ARCH=i686` forms also work.

Libretro frontends that support memory maps can inspect active RDRAM at
physical address `0x00000000` and through its `0x80000000` and `0xA0000000`
aliases. The map exposes aligned 32-bit words in host byte order and reflects
the loaded content's 4 MiB or 8 MiB memory configuration.

### Aleck64 and iQue Player

For Aleck64, open a complete MAME ZIP or 7z set, or a combined program ROM.
In a merged archive, use the set's name or select one of its program chips.
Use Select to insert a coin, L3 for Service, and R3 for Test. Game-specific
DIP switches for Star Soldier, Vivid Dolls and Hi Pai appear under **Arcade**
in Core Options. Mahjong bindings use the first two input ports. In libretro
frontends, A–N, Left Ctrl, Left Alt, Space, Left Shift, and Z can also drive the
Mahjong panel.

Magical Tetris Challenge uses the E90 overlay for its playfield. The block and
separator graphics are reconstructed from palette data. Its board EEPROM
is unimplemented.

For iQue, open a decrypted `.app` or open a game `.cmd` with its `.app` in
the same directory. The core looks for an `.app` with the same base name or
the eight-digit hexadecimal content ID from the metadata. It also recognizes
extensionless CDN downloads named by the content ID in hexadecimal or decimal.
You can open a ZIP or 7z containing one `.cmd` and its matching payload in the
same archive directory. When opening a loose `.app` directly, the core reads
a same-name `.cmd` if present. [iQue metadata format](https://www.iquebrew.org/index.php?title=CMD)

For encrypted `.app` files, put `n64emu_iquekeys.txt` beside `n64emu.exe` in
standalone. The standalone also searches its `system` folder for missing
entries. In libretro, put the file in the frontend's system directory.
Give each title its own line in the form `CONTENT_ID = TITLE_KEY`, using eight
hex digits for the ID and 32 for the key. Blank lines and `#` comments are allowed.
Entries can use `CONTENT_ID.cmd` in place of `CONTENT_ID`. If the metadata ID
has no entry, the core also tries the ID in an eight-digit `.cmd` filename.

Use `common = COMMON_KEY` in the same file for the 32-digit hex iQue common
key. The core uses it to unwrap a once-encrypted title key from the `.cmd`
when no per-title key is available. It also accepts a raw 16-byte
`ique_common_key.bin` when the `common` entry is absent. A raw 16-byte
`.key` with the same name as the game or `<content-id>_title_key.bin` takes
precedence over the list. For archives, put the binary key next to the archive
and give the `.key` file the archive's base name.

The core verifies the decrypted game's SHA-1 against the metadata before
booting. The direct boot path is experimental.

### Cycle timing

**Cycle Timing** appears directly under **Settings → Core** in standalone
and **Core Options** in RetroArch. Enabled is the default and uses Accurate
CPU cache and pipeline timing. Disabled uses cacheless CPU RAM timing and
reduces the RAM allowance during sustained rendering gaps. The lower
allowance takes effect sooner during interlaced output. Short cartridge
DMA bursts retain the usual RAM allowance. Both modes retain RCP timing.
Close and reopen the game to apply the change.

### Compatibility hacks

Open **Settings → Core → Hacks** in standalone or **Core Options → Hacks**
in RetroArch. These settings take effect when content restarts.

**RDP resolution scale** supports 1x, 2x, or 4x. Restart the game to apply it.

**CPU clock multiplier** (`n64emu_cpu_overclock`) supports `1x`,
`2x`, and `4x`. `1x` is the stock clock. All multipliers support the native
CPU JIT with or without cycle timing. At `2x` and `4x`, the 64-bit JITs use
shared CPU timing for their generated integer code and precise handlers for
other instructions. Peripheral clock rates and modeled bus service times
keep their stock scale. Game behavior and host performance can change.
Load save states at the multiplier used to create them.

**Ignore TLB exceptions** (`n64emu_ignore_tlb_exceptions`) skips faulting TLB
accesses for ROM hacks that rely on that behavior. Failed loads leave the
destination register as it was. Address and alignment exceptions still apply.

**Disable Expansion Pak** (`n64emu_disable_expansion_pak`) boots with 4 MiB of
RDRAM. The default is 8 MiB. Load save states with the same memory size.

### Controller accessories

In libretro, use the **Player 1–4 controller pak** core options. In the
standalone app, open **Settings → Input → Player 1–4 → Controller Pak**.
Switch between a **Memory Pak** (Controller Pak) and a **Rumble Pak** while
the game is running. The game sees the old Pak come out before the new one
goes in. Memory Pak saves stay with the port. Rumble uses the libretro
frontend's rumble interface or the standalone app's XInput support.

### Nintendo 64 cheats

Load a RetroArch `.cht` list or paste GameShark codes from **Emulation → Cheats**
in standalone. You can toggle individual entries and press the virtual
GameShark button there. In RetroArch, load and apply codes through the Cheats
menu. Player 1's L3 input is the GameShark button.

The native API in `src/core/api.h` validates and sets the same address/value
pairs by index. Supported codes include 8- and 16-bit writes, conditional
writes, repeaters, boot writes, and GameShark-button codes. Boot codes run on
the first frame or when the game is reset. Disabling a cheat stops future
writes, and unloading the ROM clears the list. Standalone imports `.cht`
entries that use RetroArch's emulator handler and shows unsupported entries
as unavailable.

## foobar2000 USF component

`src/foo_input_usf` builds the foobar2000 component against the USF player.
PSF loading is integrated in `src/usf/usf.cpp` and uses bundled miniz.
The foobar2000 SDK and WTL must be supplied manually; see the
[component build instructions](src/foo_input_usf/README.md).
