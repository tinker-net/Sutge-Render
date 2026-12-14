cmake_minimum_required(VERSION 3.18)
project(SutgeRender VERSION 0.2.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
include(CTest)
include(FetchContent)
include(GNUInstallDirs)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl>=7.85)
pkg_check_modules(AUDIO REQUIRED IMPORTED_TARGET alsa libavformat libavcodec libavutil)
pkg_check_modules(WEB REQUIRED IMPORTED_TARGET libmicrohttpd>=0.9.71)

# Pin a release with the GENA subscription cleanup fix. Keep its libraries
# private to sutge-play so the installation does not replace system libupnp.
set(UPNP_BUILD_SAMPLES OFF)
set(UPNP_BUILD_SHARED OFF)
set(UPNP_BUILD_STATIC ON)
set(UPNP_ENABLE_TESTING OFF)
set(UPNP_ENABLE_TESTING_INTEGRATION OFF)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
FetchContent_Declare(pupnp
    URL https://codeload.github.com/pupnp/pupnp/tar.gz/refs/tags/release-22.4.0
    URL_HASH SHA256=0ee6fd99baac3fd8d96738af9bcfb916b0a1c2c0516f315905f14a4daa436cf7
    SOURCE_SUBDIR _populate_only
    PATCH_COMMAND "${CMAKE_COMMAND}" "-DPUPNP_SOURCE_DIR=<SOURCE_DIR>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/PatchPupnp.cmake"
)
FetchContent_MakeAvailable(pupnp)
add_subdirectory("${pupnp_SOURCE_DIR}" "${pupnp_BINARY_DIR}" EXCLUDE_FROM_ALL)

add_library(sutge_http STATIC src/http.cpp)
target_include_directories(sutge_http PUBLIC include)
target_link_libraries(sutge_http PRIVATE PkgConfig::CURL Threads::Threads)

add_library(sutge_audio STATIC src/audio.cpp src/alsa.cpp src/decoder.cpp src/mixer.cpp src/packing.cpp src/renderer.cpp src/settings.cpp)
target_include_directories(sutge_audio PUBLIC include)
target_link_libraries(sutge_audio PRIVATE sutge_http PkgConfig::AUDIO Threads::Threads)

add_library(sutge_upnp STATIC src/upnp.cpp src/upnp_services.cpp)
target_link_libraries(sutge_upnp PUBLIC sutge_audio PRIVATE UPNP::Static Threads::Threads)

add_executable(sutge-play src/main.cpp src/web.cpp src/panel.cpp)
target_compile_definitions(sutge-play PRIVATE SUTGE_RENDER_VERSION="${PROJECT_VERSION}")
target_link_libraries(sutge-play PRIVATE sutge_upnp PkgConfig::AUDIO PkgConfig::WEB Threads::Threads)
install(TARGETS sutge-play RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(FILES "${pupnp_SOURCE_DIR}/COPYING" DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/sutge-render"
        RENAME pupnp-COPYING)

if(BUILD_TESTING)
    add_executable(http_test tests/http.cpp)
    target_link_libraries(http_test PRIVATE sutge_http Threads::Threads)
    add_test(NAME http_faults COMMAND http_test)
    set_tests_properties(http_faults PROPERTIES TIMEOUT 20)

    add_executable(audio_test tests/audio.cpp)
    target_include_directories(audio_test PRIVATE src)
    target_link_libraries(audio_test PRIVATE sutge_audio PkgConfig::AUDIO Threads::Threads)
    add_test(NAME audio_integrity COMMAND audio_test)
    set_tests_properties(audio_integrity PROPERTIES TIMEOUT 20)

    add_library(asound_module_ctl_sutge_test MODULE tests/mixer_control.cpp)
    target_compile_definitions(asound_module_ctl_sutge_test PRIVATE PIC)
    target_link_libraries(asound_module_ctl_sutge_test PRIVATE PkgConfig::AUDIO)
    add_executable(mixer_test tests/mixer.cpp)
    target_link_libraries(mixer_test PRIVATE sutge_audio PkgConfig::AUDIO ${CMAKE_DL_LIBS})
    add_test(NAME hardware_mixer
             COMMAND mixer_test $<TARGET_FILE_DIR:asound_module_ctl_sutge_test> $<TARGET_FILE:sutge-play>)
    set_tests_properties(hardware_mixer PROPERTIES TIMEOUT 10)
    add_executable(web_test tests/web.cpp)
    target_link_libraries(web_test PRIVATE sutge_audio PkgConfig::CURL Threads::Threads)
    add_test(NAME web_settings COMMAND web_test $<TARGET_FILE:sutge-play>
             $<TARGET_FILE_DIR:asound_module_ctl_sutge_test>)
    add_test(NAME version COMMAND sutge-play --version)
    set_tests_properties(version PROPERTIES PASS_REGULAR_EXPRESSION "Sutge-Render ${PROJECT_VERSION}")
    set_tests_properties(web_settings PROPERTIES TIMEOUT 15)
    add_executable(renderer_test tests/renderer.cpp)
    target_include_directories(renderer_test PRIVATE src)
    target_link_libraries(renderer_test PRIVATE sutge_upnp PkgConfig::CURL UPNP::Static Threads::Threads)
    add_test(NAME upnp_controls COMMAND renderer_test)
    add_test(NAME upnp_wire COMMAND renderer_test --wire)
    set_tests_properties(upnp_controls upnp_wire PROPERTIES TIMEOUT 20)
    set_tests_properties(upnp_wire PROPERTIES SKIP_RETURN_CODE 77)
endif()
