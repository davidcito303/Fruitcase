cmake_minimum_required(VERSION 3.22)
project(Fruitcase VERSION 0.1.3 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static MSVC runtime for every target, so end users need no Visual C++ redistributable.
# Must be set before any target (including JUCE's) is created; all targets must agree.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
if(APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "")
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "")
endif()

option(FRUITCASE_BUILD_PLUGINS "Build the plugins (fetches JUCE)" ON)
option(FRUITCASE_BUILD_TESTS "Build unit tests" ON)
# Developer-only trace log of what the DAW does with the plugin (tools/build.cmd trace). Never in releases:
# tools/build.cmd switches it off unless asked for, so tools/package.cmd never packages a trace build.
option(FRUITCASE_TRACE "Write a trace log of host calls (debug builds for the developer only)" OFF)

# --- framework-free core -----------------------------------------------------
add_library(fruitcase_state STATIC src/state/Flbr.cpp src/state/Fst.cpp)
target_include_directories(fruitcase_state PUBLIC src)
set_target_properties(fruitcase_state PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(FRUITCASE_BUILD_TESTS)
    enable_testing()
    add_executable(state_tests tests/state_tests.cpp)
    target_link_libraries(state_tests PRIVATE fruitcase_state)
    add_test(NAME state COMMAND state_tests ${CMAKE_SOURCE_DIR}/tests/fixtures/legacy)
endif()

# --- Image-Line FL plugin SDK headers ----------------------------------------
# Image-Line no longer distributes the SDK. Its headers (fp_plugclass.h, fp_def.h) carry no licence,
# so they're not vendored. They're fetched at configure time from the fpsdk crate (pinned by
# hash), which ships an unmodified copy. See docs/SDK.md.
include(FetchContent)
FetchContent_Declare(fl_sdk
    URL https://crates.io/api/v1/crates/fpsdk/1.0.3/download
    URL_HASH SHA256=bddd75860dd531e0b277f1b6aa8bb0df702d45a3005f7ded675964e24804d4ee
    DOWNLOAD_NAME fpsdk-1.0.3.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP ON)
FetchContent_MakeAvailable(fl_sdk)
add_library(fl_sdk INTERFACE)
target_include_directories(fl_sdk SYSTEM INTERFACE ${fl_sdk_SOURCE_DIR}/src/cxx)

# --- FL host (framework-free) ------------------------------------------------
add_library(fruitcase_flhost STATIC src/flhost/FlInstall.cpp)
target_include_directories(fruitcase_flhost PUBLIC src)
set_target_properties(fruitcase_flhost PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(WIN32)
    target_sources(fruitcase_flhost PRIVATE src/flhost/win/HostedPluginWin.cpp)
    target_link_libraries(fruitcase_flhost PRIVATE fl_sdk version user32 ole32 shell32 uuid)
    target_compile_definitions(fruitcase_flhost PRIVATE UNICODE _UNICODE)

    add_executable(flprobe tools/flprobe/main.cpp)
    target_link_libraries(flprobe PRIVATE fruitcase_flhost fruitcase_state user32)
    target_link_options(flprobe PRIVATE /MAP)
else()
    target_sources(fruitcase_flhost PRIVATE src/flhost/HostedPluginStub.cpp)
endif()

if(FRUITCASE_BUILD_TESTS)
    add_executable(flhost_tests tests/flhost_tests.cpp)
    target_link_libraries(flhost_tests PRIVATE fruitcase_flhost)
    add_test(NAME flhost COMMAND flhost_tests)
endif()

# --- plugins -----------------------------------------------------------------
if(FRUITCASE_BUILD_PLUGINS)
    include(FetchContent)
    FetchContent_Declare(juce
        GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
        GIT_TAG 8.0.15
        GIT_SHALLOW ON
        # Fruitcase patches to JUCE: cmake/patches/*.patch (the trace hooks compile to nothing unless FRUITCASE_TRACE is on).
        PATCH_COMMAND ${CMAKE_COMMAND} -DPATCH_DIR=${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches
                      -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/apply_patch.cmake)
    FetchContent_Declare(clap_juce_extensions
        GIT_REPOSITORY https://github.com/free-audio/clap-juce-extensions.git
        GIT_TAG 6bde108329ff9fc24404b79b8b397261a75cf6a8)
    FetchContent_MakeAvailable(juce clap_juce_extensions)

    add_subdirectory(src/plugin)

    if(FRUITCASE_BUILD_TESTS)
        # ctest runs only the offline part; "update_tests --live" does a real check and download from GitHub.
        juce_add_console_app(update_tests PRODUCT_NAME update_tests)
        target_sources(update_tests PRIVATE
            tests/update_tests.cpp src/update/UpdateInfo.cpp src/update/UpdateChecker.cpp)
        target_include_directories(update_tests PRIVATE src)
        target_compile_definitions(update_tests PRIVATE
            FRUITCASE_VERSION="${PROJECT_VERSION}" JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1)
        target_link_libraries(update_tests PRIVATE
            juce::juce_core juce::juce_cryptography juce::juce_data_structures juce::juce_events
            juce::juce_recommended_config_flags)
        add_test(NAME update COMMAND update_tests)

        juce_add_console_app(midi_tests PRODUCT_NAME midi_tests)
        target_sources(midi_tests PRIVATE tests/midi_tests.cpp)
        target_include_directories(midi_tests PRIVATE src)
        target_compile_definitions(midi_tests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
        target_link_libraries(midi_tests PRIVATE juce::juce_audio_basics juce::juce_recommended_config_flags)
        add_test(NAME midi COMMAND midi_tests)
    endif()
endif()
