cmake_minimum_required(VERSION 3.20)

set(APP_VERSION "1.1.3" CACHE STRING "Release version (MAJOR.MINOR.PATCH)")
string(REGEX MATCH "^v?(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)$" _ver_match "${APP_VERSION}")
if(_ver_match)
    set(APP_VER_MAJOR "${CMAKE_MATCH_1}")
    set(APP_VER_MINOR "${CMAKE_MATCH_2}")
    set(APP_VER_PATCH "${CMAKE_MATCH_3}")
    foreach(_ver_part APP_VER_MAJOR APP_VER_MINOR APP_VER_PATCH)
        string(LENGTH "${${_ver_part}}" _ver_part_len)
        if(_ver_part_len GREATER 5)
            message(FATAL_ERROR "Invalid APP_VERSION '${APP_VERSION}': component ${_ver_part} exceeds 5 digits")
        endif()
    endforeach()
    if("${APP_VER_MAJOR}" GREATER "65535" OR "${APP_VER_MINOR}" GREATER "65535" OR "${APP_VER_PATCH}" GREATER "65535")
        message(FATAL_ERROR "Invalid APP_VERSION '${APP_VERSION}': each component must be <= 65535")
    endif()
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
        # Replace CMake's default Release /O2 with /O1 up front to avoid D9025 option override warnings.
        string(REPLACE "/O2" "/O1" CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE}")
        # 静态链接 CRT（/MT），兑现“单文件绿色、零 VCRUNTIME140.dll 依赖”承诺；Debug 仍可正常调试。
        set_property(TARGET Aria2Manager PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(Aria2Manager PRIVATE
            /utf-8 /W4 /WX
            $<$<NOT:$<CONFIG:Debug>>:/GL /Gy /Gw /GF /Zc:inline>
        )
        target_link_options(Aria2Manager PRIVATE
            /SUBSYSTEM:WINDOWS /MANIFEST:NO
            $<$<NOT:$<CONFIG:Debug>>:/LTCG /OPT:REF /OPT:ICF>
        )
        set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} /c65001")
    else()
        target_compile_options(Aria2Manager PRIVATE
            -finput-charset=UTF-8 -fexec-charset=UTF-8 -Wall -Wextra -Werror
            # Release already defines NDEBUG via CMake toolchain flags; keep size-oriented -Os.
            $<$<NOT:$<CONFIG:Debug>>:-Os -ffunction-sections -fdata-sections>
        )
        target_link_options(Aria2Manager PRIVATE
            # add_executable(... WIN32) already supplies -mwindows for MinGW.
            -municode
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
            set_property(TARGET test_${name} PROPERTY
                MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
            target_compile_options(test_${name} PRIVATE /utf-8 /W4 /WX)
        else()
            target_compile_options(test_${name} PRIVATE -Wall -Wextra -Werror)
        endif()
        add_test(NAME ${name} COMMAND test_${name})
    endfunction()

    aria2_add_unit_test(conf_text src/conf_text.c)
    aria2_add_unit_test(retry     src/retry.c)
    aria2_add_unit_test(rpc_proto src/rpc_proto.c src/conf_text.c)
    aria2_add_unit_test(text_util src/text_util.c)

    if(NOT WIN32)
        # Win32/Winsock mock 回归测试：通过 tests/mock_win 桩头文件编译，绝不能在
        # 真实 Windows SDK 下构建（否则真实 windows.h 与 mock 定义冲突）。
        # 新增此类「直接 #include 被测 .c」的白盒测试时，只列测试源文件，不再重复添加被测 .c。
        add_executable(test_proc_mock tests/test_proc_mock.c
            src/conf_text.c src/rpc_proto.c src/retry.c)
        target_include_directories(test_proc_mock PRIVATE tests/mock_win src)
        target_compile_definitions(test_proc_mock PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_compile_options(test_proc_mock PRIVATE -Wall -Wextra -Werror)
        add_test(NAME proc_mock COMMAND test_proc_mock)

        add_executable(test_conf_watch tests/test_conf_watch.c)
        target_include_directories(test_conf_watch PRIVATE tests/mock_win src)
        target_compile_definitions(test_conf_watch PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_compile_options(test_conf_watch PRIVATE -Wall -Wextra -Werror)
        add_test(NAME conf_watch COMMAND test_conf_watch)
    endif()
endif()
