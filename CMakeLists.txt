cmake_minimum_required(VERSION 3.18)
project(simple-audio-chat LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(sac_core STATIC
    src/fec.cpp
    src/protocol.cpp
    src/modem.cpp
)
target_include_directories(sac_core PUBLIC src)

if(WIN32)
    add_executable(simple-audio-chat WIN32
        src/audio_wasapi.cpp
        src/config.cpp
        src/main_gui.cpp
        src/resource.rc
    )
    target_compile_definitions(simple-audio-chat PRIVATE UNICODE _UNICODE)
    target_link_libraries(simple-audio-chat PRIVATE
        sac_core
        comctl32 ole32 uuid avrt shell32 gdi32 user32 uxtheme
    )
    if(MINGW)
        target_link_options(simple-audio-chat PRIVATE -static -municode -s)
    endif()
endif()

add_executable(modem_tests tests/modem_tests.cpp)
target_link_libraries(modem_tests PRIVATE sac_core)
