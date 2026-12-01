# Video element support (host.json video.elements): VP9/VP8 decoding through libvpx, WebM demuxing (shared with
# audio), frame pacing, and __native.video JS binding. Games without video.elements compile none of this.
function(host_enable_video target)
  set(src
    ${CMAKE_CURRENT_SOURCE_DIR}/video/decode.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/video/player.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/video/video_bind.cpp)
  target_sources(${target} PRIVATE ${src})
  target_compile_definitions(${target} PRIVATE HOST_HAS_VPX)

  if(ANDROID)
    # The static libvpx tools/setup-video.sh builds with the NDK. Never pkg-config here: under the NDK's toolchain
    # file it still answers for the build machine, and a Mac with `brew install libvpx` would hand the arm64 link
    # a Mach-O library.
    set(VPX_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libvpx)
    if(NOT EXISTS ${VPX_DIR}/lib/${ANDROID_ABI}/libvpx.a)
      message(FATAL_ERROR "libvpx for ${ANDROID_ABI} not found under third_party/libvpx: run tools/setup-video.sh")
    endif()
    target_include_directories(${target} SYSTEM PRIVATE ${VPX_DIR}/include)
    target_link_libraries(${target} ${VPX_DIR}/lib/${ANDROID_ABI}/libvpx.a)
  elseif(CMAKE_CROSSCOMPILING)
    message(FATAL_ERROR "video.elements: no libvpx for this cross build (Android, macOS and Linux hosts only)")
  else()
    # The desktop hosts: the system's libvpx.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(VPX IMPORTED_TARGET vpx)
    endif()
    if(NOT VPX_FOUND)
      message(FATAL_ERROR "video.elements: libvpx not found through pkg-config (macOS: brew install libvpx pkg-config; Linux: the libvpx-dev package)")
    endif()
    target_link_libraries(${target} PkgConfig::VPX)
  endif()

  message(STATUS "${target}: video elements (VP9/VP8 decoding, <video> playback)")
endfunction()
