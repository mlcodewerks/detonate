n64emu_root = 'n64emu/'
n64emu_rsp = n64emu_root + 'src/device/rcp/rsp/p_rsp/'
n64emu_inc = include_directories('n64emu/deps', 'n64emu/deps/libretro-common/include',
  'n64emu/custom', 'n64emu/custom/osal', 'n64emu/src', 'n64emu/src/device/rcp/rdp',
  n64emu_rsp + 'arch/simd/rsp')
n64emu_sources = files(
  'n64emu/src/usf/usf.cpp', 'n64emu/src/usf/pj64_state.c', 'n64emu/src/usf/rdp_stubs.c',
  'n64emu/src/core/audio.c', 'n64emu/src/core/backend.c', 'n64emu/src/core/clock.c',
  'n64emu/src/core/controller.c', 'n64emu/src/core/file.c', 'n64emu/src/core/input.c',
  'n64emu/src/core/lifecycle.c', 'n64emu/src/core/log.c', 'n64emu/src/core/runtime.c',
  'n64emu/src/core/storage.c', 'n64emu/src/device/aleck64.c', 'n64emu/src/device/cart.c',
  'n64emu/src/device/controllers.c',
  'n64emu/src/device/dd_controller.c', 'n64emu/src/device/device.c', 'n64emu/src/device/disk.c',
  'n64emu/src/device/gb.c', 'n64emu/src/device/memory.c', 'n64emu/src/device/pif.c',
  'n64emu/src/device/r4300/cp0.c', 'n64emu/src/device/r4300/cp1.c',
  'n64emu/src/device/r4300/cpu_ops.c', 'n64emu/src/device/r4300/fpu_native.c',
  'n64emu/src/device/r4300/idec.c', 'n64emu/src/device/r4300/interrupt.c',
  'n64emu/src/device/r4300/jit_runtime.c', 'n64emu/src/device/r4300/r4300_core.c',
  'n64emu/src/device/r4300/tlb.c', 'n64emu/src/device/rcp/rcp.c',
  'n64emu/src/device/rcp/rsp/rsp_core.c', 'n64emu/src/device/rcp/rsp/rsp_dma_memory.c',
  'n64emu/src/device/rdram.c', 'n64emu/src/main/main.c', 'n64emu/src/main/rom.c',
  'n64emu/src/main/rom_database.c', 'n64emu/src/main/savestates.c', 'n64emu/src/main/util.c',
  'n64emu/src/libretro.c', 'n64emu/src/renderer_options.c', 'n64emu/deps/miniz/miniz.c',
)

foreach source : [
  'audio/conversion/float_to_s16.c', 'audio/conversion/s16_to_float.c',
  'audio/resampler/audio_resampler.c', 'audio/resampler/drivers/nearest_resampler.c',
  'audio/resampler/drivers/sinc_resampler.c', 'compat/compat_posix_string.c',
  'compat/compat_strcasestr.c', 'compat/compat_strl.c', 'compat/fopen_utf8.c',
  'encodings/encoding_crc32.c', 'encodings/encoding_utf.c', 'features/features_cpu.c',
  'file/config_file.c', 'file/config_file_userdata.c', 'file/file_path.c',
  'file/file_path_io.c', 'lists/string_list.c', 'memmap/memalign.c',
  'streams/file_stream.c', 'streams/file_stream_transforms.c', 'string/stdstring.c',
  'time/rtime.c', 'utils/md5.c', 'vfs/vfs_implementation.c',
]
  n64emu_sources += files(n64emu_root + 'deps/libretro-common/' + source)
endforeach

n64emu_leaves = files(n64emu_rsp + 'rsp/ls.cpp', n64emu_rsp + 'rsp/vfunctions.cpp',
  n64emu_rsp + 'arch/simd/rsp/rsp_core.cpp')
n64emu_sources += n64emu_leaves + files(n64emu_rsp + 'parallel.cpp', n64emu_rsp + 'rsp_disasm.cpp',
  n64emu_rsp + 'jit_allocator.cpp', n64emu_rsp + 'rsp/cp0.cpp', n64emu_rsp + 'rsp/cp2.cpp',
  n64emu_rsp + 'rsp/reciprocal.cpp', n64emu_rsp + 'rsp_jit.cpp', n64emu_rsp + 'jit_vector.cpp')

n64emu_flags = common_flags + ['-DN64EMU_USF', '-DN64EMU_USF_STATIC', '-DN64EMU_VERSION="b9fb312"',
  '-DRETRO_API=RETRO_CALLCONV',
  '-D__LIBRETRO__', '-DHAVE_PARALLEL_RSP', '-DPARALLEL_INTEGRATION', '-DNDEBUG',
  '-DMINIZ_NO_ARCHIVE_APIS', '-DMINIZ_NO_STDIO', '-DMINIZ_NO_ZLIB_COMPATIBLE_NAMES',
  '-DSINC_LOWER_QUALITY', '-fsigned-char', '-fcommon', '-fno-strict-aliasing',
  '-include', meson.current_source_dir() / 'private_symbols.h']
n64emu_machine = host_machine.cpu_family()
n64emu_system = host_machine.system()
n64emu_links = []
n64emu_jit = []
if n64emu_system == 'windows'
  n64emu_flags += ['-DOS_WINDOWS', '-DMINGW', '-DUNICODE', '-DHAVE_LLE']
  n64emu_inc = [n64emu_inc, include_directories('n64emu/deps/mman')]
  n64emu_sources += files('n64emu/deps/mman/sys/mman.c')
elif n64emu_system == 'linux'
  n64emu_flags += ['-DOS_LINUX', '-D_GNU_SOURCE']
endif

if n64emu_machine in ['x86', 'x86_64']
  n64emu_x86_flags = ['-mno-avx', '-mno-avx2', '-mno-fma', '-mno-sse4.2', '-mno-sse4.1',
    '-mno-ssse3', '-mno-sse3', '-msse2']
  if n64emu_machine == 'x86'
    n64emu_x86_flags += '-mfpmath=sse'
    n64emu_jit = files('n64emu/src/device/r4300/jit/n64emujit_x86.cpp')
  else
    n64emu_jit = files('n64emu/src/device/r4300/jit/n64emujit_x64.cpp')
  endif
  n64emu_flags += n64emu_x86_flags
  n64emu_inc = [n64emu_inc, include_directories('n64emu/deps/xbyak')]
  n64emu_sources += files(n64emu_rsp + 'simd_dispatch.cpp')
  foreach variant, isa : {'ssse3': '-mssse3', 'sse41': '-msse4.1', 'sse42': '-msse4.2'}
    n64emu_links += static_library('n64emu-rsp-' + variant, n64emu_leaves,
      include_directories: n64emu_inc, gnu_symbol_visibility: 'hidden',
      cpp_args: n64emu_flags + [isa, '-DRSP_SIMD_SUFFIX=_' + variant,
        '-include', meson.current_source_dir() / n64emu_rsp / 'simd_rename.hpp'],
      override_options: ['cpp_std=c++17', 'warning_level=0'])
  endforeach
  n64emu_flags += '-DN64EMU_RSP_SIMD_DISPATCH'
elif n64emu_machine == 'aarch64'
  n64emu_inc = [n64emu_inc, include_directories('n64emu/deps/xbyak_aarch64', 'n64emu/deps/xbyak_aarch64/xbyak_aarch64')]
  n64emu_sources += files('n64emu/deps/xbyak_aarch64/src/xbyak_aarch64_impl.cpp')
  if n64emu_system == 'linux'
    n64emu_jit = files('n64emu/src/device/r4300/jit/n64emujit_arm64.cpp')
  endif
elif n64emu_machine == 'arm'
  n64emu_flags += ['-march=armv7-a', '-mfpu=neon']
  if n64emu_system == 'linux'
    n64emu_jit = files('n64emu/src/device/r4300/jit/n64emujit_arm32.cpp')
  endif
else
  error('n64emu USF requires x86 with SSE2 or ARM with NEON')
endif

if n64emu_jit.length() > 0
  n64emu_flags += '-DHAVE_N64EMUJIT'
else
  n64emu_flags += '-DN64EMU_CPU_INTERPRETER'
endif

replay_libs += static_library('replay-n64emu', n64emu_sources + n64emu_jit,
  include_directories: n64emu_inc, link_whole: n64emu_links, dependencies: [math, threads],
  c_args: n64emu_flags, cpp_args: n64emu_flags + cpp.get_supported_arguments('-fpermissive'),
  gnu_symbol_visibility: 'hidden', override_options: ['c_std=gnu99', 'cpp_std=c++17', 'warning_level=0'])
