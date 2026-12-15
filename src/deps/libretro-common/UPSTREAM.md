# libretro-common

Vendored subset of https://github.com/libretro/libretro-common at revision
`ae22debd425c33fe355ac2e51d9a140d7e8b3fa6`.

The subset contains the audio codecs, sinc resampler, and supporting utilities
used by Detonate. Individual files retain their upstream license notices.

Detonate fixes two seek regressions in `formats/audio_transfer.c`. An MP3 buffer
with no availability limit supports seeking anywhere in the file. The Ogg
Vorbis seeker calculates its output capacity from the scratch buffer size.
