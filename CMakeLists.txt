cmake_minimum_required(VERSION 3.20)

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

# ---------------------------------------------------------------------------
# The application itself (Windows only; the unit tests below build everywhere,
# which is what lets the Linux CI job exercise the portable parsing code).
# ---------------------------------------------------------------------------
if(WIN32)
    add_executable(Aria2Manager WIN32
        src/main.c
        src/aria2_proc.c
        src/conf_watch.c
        src/crash.c
        src/log_viewer.c
        src/tracker_updater.c
        src/conf_text.c
        src/retry.c
        src/text_util.c
        src/shell_open.c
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
        APP_VER_MAJOR=${APP_VER_MAJOR}
        APP_VER_MINOR=${APP_VER_MINOR}
        APP_VER_PATCH=${APP_VER_PATCH}
    )

    target_link_libraries(Aria2Manager PRIVATE
        user32
        gdi32
        shell32
        advapi32
        ws2_32
    )

    if(MSVC)
        target_link_libraries(Aria2Manager PRIVATE delayimp)
        target_compile_options(Aria2Manager PRIVATE
            /utf-8 /W4 /O1 /GL /Gy /Gw /GF /Zc:inline
        )
        target_link_options(Aria2Manager PRIVATE
            /LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /MANIFEST:NO
            /DELAYLOAD:ws2_32.dll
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
endif()

# ---------------------------------------------------------------------------
# Unit tests: `cmake --build <dir> && ctest --test-dir <dir> --output-on-failure`
# ---------------------------------------------------------------------------
#
# The tests only cover the portable modules, so they are built on the host. A
# cross build (CMAKE_CROSSCOMPILING) would produce Windows binaries that this
# machine cannot run, and CI asks for the product only; gating them here keeps
# `-DBUILD_TESTING=OFF` and plain cross builds from compiling them at all.
option(ARIA2_BUILD_TESTS "Build the portable unit tests" ON)

if(ARIA2_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
enable_testing()

add_executable(test_conf_text
    tests/test_conf_text.c
    src/conf_text.c
)

target_compile_definitions(test_conf_text PRIVATE _CRT_SECURE_NO_WARNINGS)

if(MSVC)
    target_compile_options(test_conf_text PRIVATE /W4)
else()
    target_compile_options(test_conf_text PRIVATE -Wall -Wextra)
endif()

add_test(NAME conf_text COMMAND test_conf_text)

add_executable(test_retry
    tests/test_retry.c
    src/retry.c
)

target_compile_definitions(test_retry PRIVATE _CRT_SECURE_NO_WARNINGS)

if(MSVC)
    target_compile_options(test_retry PRIVATE /W4)
else()
    target_compile_options(test_retry PRIVATE -Wall -Wextra)
endif()

add_test(NAME retry COMMAND test_retry)

add_executable(test_text_util
    tests/test_text_util.c
    src/text_util.c
)

target_compile_definitions(test_text_util PRIVATE _CRT_SECURE_NO_WARNINGS)

if(MSVC)
    target_compile_options(test_text_util PRIVATE /W4)
else()
    target_compile_options(test_text_util PRIVATE -Wall -Wextra)
endif()

add_test(NAME text_util COMMAND test_text_util)
endif()
