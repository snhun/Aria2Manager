cmake_minimum_required(VERSION 3.16)

set(APP_VERSION "1.0.0" CACHE STRING "Release version (MAJOR.MINOR.PATCH)")
string(REGEX MATCH "^v?([0-9]+)\\.([0-9]+)\\.([0-9]+)" _ver_match "${APP_VERSION}")
if(_ver_match)
    set(APP_VER_MAJOR "${CMAKE_MATCH_1}")
    set(APP_VER_MINOR "${CMAKE_MATCH_2}")
    set(APP_VER_PATCH "${CMAKE_MATCH_3}")
else()
    set(APP_VER_MAJOR 1)
    set(APP_VER_MINOR 0)
    set(APP_VER_PATCH 0)
endif()
set(APP_VERSION_CLEAN "${APP_VER_MAJOR}.${APP_VER_MINOR}.${APP_VER_PATCH}")

project(Aria2Manager VERSION ${APP_VERSION_CLEAN} LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/res/app.manifest.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated_app.manifest"
    @ONLY
)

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

target_include_directories(Aria2Manager PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}"
)

target_compile_definitions(Aria2Manager PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0601
    WINVER=0x0601
    _CRT_SECURE_NO_WARNINGS
    APP_VER_MAJOR=${APP_VER_MAJOR}
    APP_VER_MINOR=${APP_VER_MINOR}
    APP_VER_PATCH=${APP_VER_PATCH}
    USE_GENERATED_MANIFEST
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
        /utf-8 /W4 /O1 /GL /Gy /GF /Zc:inline
    )
    target_link_options(Aria2Manager PRIVATE
        /LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /MANIFEST:NO
        /DELAYLOAD:ws2_32.dll /DELAYLOAD:ole32.dll
    )
    set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} /c65001")
else()
    target_compile_options(Aria2Manager PRIVATE
        -finput-charset=UTF-8 -fexec-charset=UTF-8 -DNDEBUG -Wall -Wextra -Os
        -ffunction-sections -fdata-sections
    )
    target_link_options(Aria2Manager PRIVATE
        -municode -mwindows -s -Wl,--gc-sections
    )
    set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} --codepage=65001")
endif()
