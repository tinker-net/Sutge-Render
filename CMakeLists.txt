cmake_minimum_required(VERSION 3.16)
project(SutgeRender VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl>=7.85)
pkg_check_modules(AUDIO REQUIRED IMPORTED_TARGET alsa libavformat libavcodec libavutil)
pkg_check_modules(WEB REQUIRED IMPORTED_TARGET libmicrohttpd>=0.9.71)

add_library(sutge_http STATIC src/http.cpp)
target_include_directories(sutge_http PUBLIC include)
target_link_libraries(sutge_http PRIVATE PkgConfig::CURL Threads::Threads)

add_library(sutge_audio STATIC src/audio.cpp src/alsa.cpp src/decoder.cpp src/mixer.cpp src/packing.cpp src/settings.cpp)
target_include_directories(sutge_audio PUBLIC include)
target_link_libraries(sutge_audio PRIVATE sutge_http PkgConfig::AUDIO Threads::Threads)

add_executable(sutge-play src/main.cpp src/web.cpp src/panel.cpp)
target_link_libraries(sutge-play PRIVATE sutge_audio PkgConfig::AUDIO PkgConfig::WEB Threads::Threads)
install(TARGETS sutge-play RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
    add_executable(transport_test tests/transport.cpp)
    target_include_directories(transport_test PRIVATE include)
    target_link_libraries(transport_test PRIVATE Threads::Threads)
    add_test(NAME transport COMMAND transport_test)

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
    set_tests_properties(web_settings PROPERTIES TIMEOUT 15)
endif()
