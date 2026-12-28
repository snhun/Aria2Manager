cmake_minimum_required(VERSION 3.20)

set(APP_VERSION "1.1.3" CACHE STRING "Release version (MAJOR.MINOR.PATCH)")
string(REGEX MATCH "^v?([0-9]+)\\.([0-9]+)\\.([0-9]+)$" _ver_match "${APP_VERSION}")
if(_ver_match)
    set(APP_VER_MAJOR "${CMAKE_MATCH_1}")
    set(APP_VER_MINOR "${CMAKE_MATCH_2}")
    set(APP_VER_PATCH "${CMAKE_MATCH_3}")
else()
    message(FATAL_ERROR "Invalid APP_VERSION '${APP_VERSION}': expected MAJOR.MINOR.PATCH (e.g. 1.1.3)")
endif()
set(APP_VERSION_CLEAN "${APP_VER_MAJOR}.${APP_VER_MINOR}.${APP_VER_PATCH}")

project(Aria2Manager VERSION ${APP_VERSION_CLEAN} LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# ---------------------------------------------------------------------------
# 主程序（仅 Windows 目标；下方的可移植单元测试可在任意宿主平台编译运行，
# 以便 Linux/Windows CI 用 ASan/UBSan 持续验证核心解析与协议逻辑）。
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
        src/rpc_proto.c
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
    )

    if(MSVC)
        # 静态链接 CRT（/MT），兑现“单文件绿色、零 VCRUNTIME140.dll 依赖”承诺；Debug 仍可正常调试。
        set_property(TARGET Aria2Manager PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(Aria2Manager PRIVATE
            /utf-8 /W4 /WX
            $<$<NOT:$<CONFIG:Debug>>:/O1 /GL /Gy /Gw /GF /Zc:inline>
        )
        target_link_options(Aria2Manager PRIVATE
            /SUBSYSTEM:WINDOWS /MANIFEST:NO
            $<$<NOT:$<CONFIG:Debug>>:/LTCG /OPT:REF /OPT:ICF>
        )
        set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} /c65001")
    else()
        target_compile_options(Aria2Manager PRIVATE
            -finput-charset=UTF-8 -fexec-charset=UTF-8 -Wall -Wextra
            $<$<NOT:$<CONFIG:Debug>>:-DNDEBUG -Os -ffunction-sections -fdata-sections>
        )
        target_link_options(Aria2Manager PRIVATE
            -municode -mwindows
            $<$<NOT:$<CONFIG:Debug>>:-s -Wl,--gc-sections>
        )
        set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} --codepage=65001")
    endif()
endif()

# ---------------------------------------------------------------------------
# 可移植单元测试：cmake -B build-tests && cmake --build build-tests && ctest --test-dir build-tests --output-on-failure
# ---------------------------------------------------------------------------
option(ARIA2_BUILD_TESTS "Build the portable unit tests" ON)

if(ARIA2_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
    enable_testing()

    function(aria2_add_unit_test name)
        add_executable(test_${name} tests/test_${name}.c ${ARGN})
        target_compile_definitions(test_${name} PRIVATE _CRT_SECURE_NO_WARNINGS)
        if(MSVC)
            target_compile_options(test_${name} PRIVATE /utf-8 /W4 /WX)
        else()
            target_compile_options(test_${name} PRIVATE -Wall -Wextra)
        endif()
        add_test(NAME ${name} COMMAND test_${name})
    endfunction()

    aria2_add_unit_test(conf_text src/conf_text.c)
    aria2_add_unit_test(retry     src/retry.c)
    aria2_add_unit_test(rpc_proto src/rpc_proto.c src/conf_text.c)
    aria2_add_unit_test(text_util src/text_util.c)
endif()
