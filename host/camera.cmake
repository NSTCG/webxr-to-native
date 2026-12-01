# Camera capture on Android, only in a build for a game whose host.json says media.camera (HOST_CAMERA:
# tools/pack.mjs through Gradle's host.camera). Adds host/camera/ (the NDK camera source, the tracks, __native.camera)
# to the target: a build without it compiles none of it, and the APK's manifest has no camera permission
# (android/app/src/camera/AndroidManifest.xml, merged only then). The hosts without a headset compile camera.cpp and
# camera_bind.cpp always (the test pattern needs nothing of the platform) and install them when host.json asks.
function(host_enable_camera target)
  target_sources(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/camera/camera.cpp ${CMAKE_CURRENT_SOURCE_DIR}/camera/camera_ndk.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/camera/camera_bind.cpp)
  # The YUV conversion (camera/yuv.h, inlined into camera_ndk.cpp) runs on every pixel of every frame: optimised in
  # a debug build too, where at -O0 its NEON intrinsics are calls and a 1728x1728 camera comes out at 15 frames a second.
  set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/camera/camera_ndk.cpp PROPERTIES COMPILE_OPTIONS "-O2")
  target_link_libraries(${target} camera2ndk)
  target_compile_definitions(${target} PRIVATE HOST_HAS_CAMERA)
  message(STATUS "${target}: camera capture (getUserMedia video)")
endfunction()
