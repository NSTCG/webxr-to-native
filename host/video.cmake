# Video element support (host.json video.elements): VP9/VP8 decoding through libvpx, WebM demuxing (shared with
# audio), frame pacing, and __native.video JS binding. Games without video.elements compile none of this.
function(host_enable_video target)
  set(src
    ${CMAKE_CURRENT_SOURCE_DIR}/video/decode.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/video/player.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/video/video_bind.cpp)
  target_sources(${target} PRIVATE ${src})
  target_compile_definitions(${target} PRIVATE HOST_HAS_VPX)

  # libvpx: prefer a system/prebuilt package; fall back to building from source.
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(VPX IMPORTED_TARGET vpx)
  endif()
  if(VPX_FOUND)
    target_link_libraries(${target} PkgConfig::VPX)
  else()
    # Android NDK or vendored: expect libvpx headers under third_party/libvpx.
    set(VPX_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libvpx)
    if(EXISTS ${VPX_DIR})
      target_include_directories(${target} PRIVATE ${VPX_DIR}/include)
      target_link_directories(${target} PRIVATE ${VPX_DIR}/lib/${ANDROID_ABI})
      target_link_libraries(${target} vpx)
    else()
      message(FATAL_ERROR "libvpx not found. Install it (pkg-config vpx) or place it under third_party/libvpx/.")
    endif()
  endif()

  message(STATUS "${target}: video elements (VP9/VP8 decoding, <video> playback)")
endfunction()
