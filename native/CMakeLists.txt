cmake_minimum_required(VERSION 3.16)
project(airplaybridge C CXX OBJCXX)

if(NOT APPLE)
  message(FATAL_ERROR "airplaybridge currently only supports macOS")
endif()

set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_FLAGS "-O2 ${CMAKE_C_FLAGS}")

# Homebrew pkg-config paths (arm64 + intel + keg-only openssl)
set(ENV{PKG_CONFIG_PATH} "/opt/homebrew/lib/pkgconfig:/opt/homebrew/opt/openssl@3/lib/pkgconfig:/usr/local/lib/pkgconfig:/usr/local/opt/openssl@3/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")

find_package(PkgConfig REQUIRED)
pkg_check_modules(GST REQUIRED
  gstreamer-1.0>=1.20
  gstreamer-app-1.0
  gstreamer-video-1.0
  gstreamer-sdp-1.0
  glib-2.0
  gobject-2.0)
pkg_check_modules(PLIST REQUIRED libplist-2.0)
pkg_check_modules(OPENSSL_PC REQUIRED openssl>=3.0.0)

message(STATUS "GStreamer ${GST_VERSION}, libplist ${PLIST_VERSION}, openssl ${OPENSSL_PC_VERSION}")

# ---- UxPlay core (vendored, LGPL-2.1+; GPLv3 parts replaced by gplfree/) ---

file(GLOB UXPLAY_LIB_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/*.c)

set(UXPLAY_SOURCES
  ${UXPLAY_LIB_SOURCES}
  uxplay/lib/dns_sd/dns_sd.c
  uxplay/lib/llhttp/api.c
  uxplay/lib/llhttp/http.c
  uxplay/lib/llhttp/llhttp.c
  uxplay/lib/playfair/hand_garble.c
  uxplay/lib/playfair/modified_md5.c
  uxplay/lib/playfair/omg_hax.c
  uxplay/lib/playfair/playfair.c
  uxplay/lib/playfair/sap_hash.c
  gplfree/crypto.c
  gplfree/audio_renderer.c
  gplfree/au_output.c
  gplfree/video_renderer.c
)

add_library(uxplaycore STATIC ${UXPLAY_SOURCES})

target_include_directories(uxplaycore PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/gplfree
  ${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib
  ${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/playfair
  ${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/llhttp
  ${GST_INCLUDE_DIRS}
  ${PLIST_INCLUDE_DIRS}
  ${OPENSSL_PC_INCLUDE_DIRS}
)

# mirrors UxPlay's own build flags for Apple + Bonjour discovery
target_compile_definitions(uxplaycore PUBLIC NOHOLD EXTERNAL_DNS_SD)
if(PLIST_VERSION VERSION_GREATER_EQUAL 2.1.0)
  target_compile_definitions(uxplaycore PUBLIC PLIST_210)
endif()
if(PLIST_VERSION VERSION_GREATER_EQUAL 2.3.0)
  target_compile_definitions(uxplaycore PUBLIC PLIST_230)
endif()

target_link_directories(uxplaycore PUBLIC ${GST_LIBRARY_DIRS} ${PLIST_LIBRARY_DIRS} ${OPENSSL_PC_LIBRARY_DIRS})
target_link_libraries(uxplaycore PUBLIC
  ${GST_LINK_LIBRARIES}
  ${PLIST_LINK_LIBRARIES}
  ${OPENSSL_PC_LINK_LIBRARIES}
  pthread
)

# ---- bridge shared library --------------------------------------------------

add_library(airplaybridge SHARED airplay_bridge.mm)
target_include_directories(airplaybridge PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${GST_INCLUDE_DIRS}
)
target_link_libraries(airplaybridge PRIVATE uxplaycore
  "-framework Cocoa" "-framework QuartzCore" "-framework CoreAudio" "-framework AudioToolbox" "-framework UserNotifications"
  "-framework IOKit")
set_target_properties(airplaybridge PROPERTIES
  OUTPUT_NAME "airplaybridge"
  PREFIX "lib"
)

# ---- focused native regression tests ---------------------------------------

option(AIRMIRROR_BUILD_TESTS "Build AirMirror native regression tests" OFF)
if(AIRMIRROR_BUILD_TESTS)
  enable_testing()
  add_executable(rebuild_blankout_test tests/rebuild_blankout_test.mm)
  target_include_directories(rebuild_blankout_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${GST_INCLUDE_DIRS}
  )
  target_link_libraries(rebuild_blankout_test PRIVATE uxplaycore
    "-framework Cocoa" "-framework QuartzCore" "-framework CoreAudio" "-framework CoreFoundation"
    "-framework AudioToolbox" "-framework UserNotifications" "-framework IOKit")
  add_test(NAME rebuild_blankout_test COMMAND rebuild_blankout_test)
  add_test(NAME rebuild_blankout_glimagesink_test COMMAND rebuild_blankout_test)
  set_tests_properties(rebuild_blankout_glimagesink_test PROPERTIES
    ENVIRONMENT "AIRMIRROR_TEST_SINK=glimagesink")

  add_executable(audio_error_recovery_test tests/audio_error_recovery_test.mm)
  target_include_directories(audio_error_recovery_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${GST_INCLUDE_DIRS}
  )
  target_link_libraries(audio_error_recovery_test PRIVATE uxplaycore
    "-framework Cocoa" "-framework QuartzCore" "-framework CoreAudio" "-framework CoreFoundation"
    "-framework AudioToolbox" "-framework UserNotifications" "-framework IOKit")
  add_test(NAME audio_error_recovery_test COMMAND audio_error_recovery_test)

  add_executable(video_input_state_test tests/video_input_state_test.mm)
  target_include_directories(video_input_state_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${GST_INCLUDE_DIRS}
  )
  target_link_libraries(video_input_state_test PRIVATE uxplaycore
    "-framework Cocoa" "-framework QuartzCore" "-framework CoreAudio" "-framework CoreFoundation"
    "-framework AudioToolbox" "-framework UserNotifications" "-framework IOKit")
  add_test(NAME video_input_state_test COMMAND video_input_state_test)

  add_executable(au_output_test tests/au_output_test.c)
  target_include_directories(au_output_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(au_output_test PRIVATE
    "-framework CoreAudio" "-framework AudioToolbox")
  add_test(NAME au_output_test COMMAND au_output_test)
endif()
