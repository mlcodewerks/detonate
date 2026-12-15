# n64emu

USF playback sources from [n64emu](https://github.com/mlcodewerks/n64emu/tree/b9fb312ea396544caef2f7a55813f803824b71b3),
revision `b9fb312ea396544caef2f7a55813f803824b71b3`. The snapshot includes the
USF build's source files and vendored dependencies, with their license notices.
The ROM database includes its original MiSTer data and license.

Meson builds the upstream `USF=1` configuration as an internal static library.
`private_symbols.h` isolates its libretro entry points and shared utility names
from the player. The public USF header supports `N64EMU_USF_STATIC` for this build.
