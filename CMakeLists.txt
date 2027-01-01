cmake_minimum_required(VERSION 3.25)
project(ReplayBuffer VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
  message(FATAL_ERROR "ReplayBuffer is a Windows-only project")
endif()

option(REPLAY_BUILD_TESTS "Build unit tests" ON)
option(REPLAY_ENABLE_WGC "Compile the Windows.Graphics.Capture backend" ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG IMPORTED_TARGET libavcodec libavformat libavutil libswresample libswscale)

add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
add_compile_options(-Wall -Wextra -Wpedantic -Wno-unused-parameter -Wno-missing-field-initializers)

add_library(replay_common STATIC
  src/common/util.cpp
  src/common/settings.cpp
  src/common/quota.cpp
  src/common/bounded_file.cpp
  src/common/process.cpp
  src/common/hotkey.cpp
  src/common/detector.cpp
  src/common/ipc.cpp
  src/common/manifest.cpp
)
target_include_directories(replay_common PUBLIC src)
target_link_libraries(replay_common PUBLIC ole32 oleaut32 shell32 shlwapi bcrypt dwmapi user32 gdi32 advapi32)

add_library(replay_media STATIC
  src/media/ffmpeg_util.cpp
  src/media/d3d11_util.cpp
  src/media/video_encoder.cpp
  src/media/screen_capture.cpp
  src/media/wasapi_capture.cpp
  src/media/audio_encoder.cpp
  src/media/ts_writer.cpp
  src/media/exporter.cpp
)
target_include_directories(replay_media PUBLIC src)
target_link_libraries(replay_media PUBLIC replay_common PkgConfig::FFMPEG d3d11 dxgi windowsapp runtimeobject ksuser)

add_executable(replay_probe tools/probe_main.cpp)
target_link_libraries(replay_probe PRIVATE replay_media)

add_executable(replay_worker src/worker/worker_main.cpp src/worker/capture_session.cpp)
target_link_libraries(replay_worker PRIVATE replay_media)
target_link_options(replay_worker PRIVATE -municode)
set_target_properties(replay_worker PROPERTIES OUTPUT_NAME "ReplayWorker")
add_executable(replay_app WIN32
  src/app/main.cpp
  src/app/player.cpp
)
target_link_libraries(replay_app PRIVATE replay_media comctl32 uuid)
target_link_options(replay_app PRIVATE -municode)
set_target_properties(replay_app PROPERTIES OUTPUT_NAME "Replay")

add_executable(replay_integration tools/integration_main.cpp)
target_link_libraries(replay_integration PRIVATE replay_media)
target_link_options(replay_integration PRIVATE -municode)
add_executable(game_fixture WIN32 tools/fixture_main.cpp)
target_link_options(game_fixture PRIVATE -municode)
set_target_properties(game_fixture PROPERTIES OUTPUT_NAME "GameFixture")
if(REPLAY_BUILD_TESTS)
  add_executable(replay_tests tests/test_main.cpp)
  target_link_libraries(replay_tests PRIVATE replay_common)
  enable_testing()
  add_test(NAME replay_unit_tests COMMAND replay_tests)
endif()
