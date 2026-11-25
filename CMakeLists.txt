cmake_minimum_required(VERSION 3.16)
project(Aria2Manager VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(Aria2Manager WIN32
    src/main.c
    src/aria2_proc.c
    src/log_viewer.c
    src/tracker_updater.c
    src/url_parse.c
    src/url_scheme.c
    src/tray.c
    res/app.rc
)

target_compile_definitions(Aria2Manager PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0601
    WINVER=0x0601
    _CRT_SECURE_NO_WARNINGS
)

target_link_libraries(Aria2Manager PRIVATE
    user32
    gdi32
    shell32
    advapi32
    ole32
    ws2_32
)

if(MSVC)
    target_link_libraries(Aria2Manager PRIVATE delayimp)
    target_compile_options(Aria2Manager PRIVATE
        /utf-8 /W4 /O1 /Os /GL /Gy /GF /Zc:inline
    )
    target_link_options(Aria2Manager PRIVATE
        /LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /MANIFEST:NO
        /DELAYLOAD:ws2_32.dll /DELAYLOAD:ole32.dll
    )
    set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} /c65001")
else()
    target_compile_options(Aria2Manager PRIVATE
        -finput-charset=UTF-8 -fexec-charset=UTF-8 -Wall -Wextra -Os -ffunction-sections -fdata-sections
    )
    target_link_options(Aria2Manager PRIVATE
        -municode -mwindows -s -Wl,--gc-sections
    )
endif()
