# Ogg Vorbis decoding (decodeAudioData, host/audio/decode.cpp, WP-28g): libogg 1.3.6 and libvorbis 1.3.7 from the Xiph
# release tarballs (tools/setup-vorbis.sh), compiled here as one static library: libogg, libvorbis and libvorbisfile
# (read through memory callbacks); not the encoder. Their own CMake is not used: libvorbis's looks for an installed Ogg
# package.
if(NOT EXISTS ${TP}/vorbis/lib/vorbisfile.c OR NOT EXISTS ${TP}/ogg/src/framing.c)
  message(FATAL_ERROR "Ogg Vorbis: third_party/ogg or third_party/vorbis is missing; run tools/setup-vorbis.sh")
endif()
# libogg's config_types.h, which its configure/CMake would write (os_types.h includes it outside MSVC/MinGW).
set(HOST_OGG_GEN ${CMAKE_CURRENT_BINARY_DIR}/ogg-gen)
file(WRITE ${HOST_OGG_GEN}/ogg/config_types.h.tmp
  "#ifndef __CONFIG_TYPES_H__\n#define __CONFIG_TYPES_H__\n#include <stdint.h>\n"
  "typedef int16_t ogg_int16_t;\ntypedef uint16_t ogg_uint16_t;\ntypedef int32_t ogg_int32_t;\n"
  "typedef uint32_t ogg_uint32_t;\ntypedef int64_t ogg_int64_t;\ntypedef uint64_t ogg_uint64_t;\n#endif\n")
configure_file(${HOST_OGG_GEN}/ogg/config_types.h.tmp ${HOST_OGG_GEN}/ogg/config_types.h COPYONLY)
set(HOST_VORBIS_LIB ${TP}/vorbis/lib)
add_library(host_vorbis STATIC
  ${TP}/ogg/src/bitwise.c ${TP}/ogg/src/framing.c
  ${HOST_VORBIS_LIB}/mdct.c ${HOST_VORBIS_LIB}/smallft.c ${HOST_VORBIS_LIB}/block.c ${HOST_VORBIS_LIB}/envelope.c
  ${HOST_VORBIS_LIB}/window.c ${HOST_VORBIS_LIB}/lsp.c ${HOST_VORBIS_LIB}/lpc.c ${HOST_VORBIS_LIB}/analysis.c
  ${HOST_VORBIS_LIB}/synthesis.c ${HOST_VORBIS_LIB}/psy.c ${HOST_VORBIS_LIB}/info.c ${HOST_VORBIS_LIB}/floor1.c
  ${HOST_VORBIS_LIB}/floor0.c ${HOST_VORBIS_LIB}/res0.c ${HOST_VORBIS_LIB}/mapping0.c ${HOST_VORBIS_LIB}/registry.c
  ${HOST_VORBIS_LIB}/codebook.c ${HOST_VORBIS_LIB}/sharedbook.c ${HOST_VORBIS_LIB}/lookup.c ${HOST_VORBIS_LIB}/bitrate.c
  ${HOST_VORBIS_LIB}/vorbisfile.c)
target_include_directories(host_vorbis PUBLIC ${HOST_OGG_GEN} ${TP}/ogg/include ${TP}/vorbis/include PRIVATE ${HOST_VORBIS_LIB})
set_target_properties(host_vorbis PROPERTIES C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
target_compile_definitions(host_vorbis PUBLIC HOST_HAS_VORBIS)
if(MSVC AND NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
  target_compile_options(host_vorbis PRIVATE /w)
  target_compile_definitions(host_vorbis PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
else()
  target_compile_options(host_vorbis PRIVATE -w)
endif()
if(UNIX AND NOT APPLE)
  target_link_libraries(host_vorbis PUBLIC m)
endif()
