cmake_minimum_required(VERSION 3.15)
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
project(vhdbootmgr VERSION 1.0.0 LANGUAGES CXX)

# ---------------------------------------------------------------------------
# C++ standard
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---------------------------------------------------------------------------
# Core object library
# ---------------------------------------------------------------------------
set(LIB_SOURCES
    src/core/logger.cpp
    src/core/proc.cpp
    src/core/sysinfo.cpp
    src/core/utils.cpp
    src/core/validator.cpp
    src/disk/disk_mgr.cpp
    src/vhdx/vhdx_mgr.cpp
    src/bcd/bcd_mgr.cpp
    src/os/dism_mgr.cpp
    src/os/reg_off.cpp
    src/os/unattend.cpp
    src/ui/console.cpp
    src/ui/menus.cpp
    src/ui/screens/screen_vhdx.cpp
    src/ui/screens/screen_iso.cpp
    src/ui/screens/screen_customizer.cpp
    src/ui/screens/screen_bcd.cpp
    src/ui/screens/screen_disk.cpp
    src/ui/screens/screen_diag.cpp
)

option(VHDBOOTMGR_STRICT_ANALYZER "Enable extra compiler static analysis and strict warnings" OFF)
option(VHDBOOTMGR_UBSAN_TRAP "Enable trap-mode UndefinedBehaviorSanitizer checks (MinGW/GCC)" OFF)
option(VHDBOOTMGR_BUILD_TESTS "Build non-elevated CTest unit test executable" ON)

# ---------------------------------------------------------------------------
# Compiler / linker configuration
# ---------------------------------------------------------------------------
if(MSVC)
    # Static CRT (/MT or /MTd)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

    add_compile_options(/W4 /WX /permissive- /utf-8)
    if(VHDBOOTMGR_STRICT_ANALYZER)
        add_compile_options(/analyze)
    endif()
else()
    # MinGW-w64
    add_compile_options(-Wall -Wextra -Werror -Wpedantic)
    if(VHDBOOTMGR_STRICT_ANALYZER)
        # Suppress GCC -fanalyzer C++ libstdc++ SSO/exception-unwind false positives while keeping -Wuninitialized and all other analyzer checks
        add_compile_options(
            -Wshadow
            -Wconversion
            -Wsign-conversion
            -Wnull-dereference
            -Wformat=2
            -fanalyzer
            -Wno-analyzer-use-of-uninitialized-value
            -Wuninitialized
            -Wundef
            -Wlogical-op
            -Wduplicated-cond
            -Wduplicated-branches
            -Wrestrict
            -Wimplicit-fallthrough
            -Woverloaded-virtual
            -Wnon-virtual-dtor
            -Wredundant-decls
            -Wunused
        )
    endif()
    if(VHDBOOTMGR_UBSAN_TRAP)
        add_compile_options(-fsanitize=undefined -fsanitize-undefined-trap-on-error)
    endif()
    add_link_options(-municode -static -static-libgcc -static-libstdc++)
endif()

# Common definitions for both toolchains (explicitly target Windows 10 SDK surface for VirtDisk v2)
add_compile_definitions(
    _UNICODE
    UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
)

add_library(vhdbootmgr_core OBJECT ${LIB_SOURCES})
target_include_directories(vhdbootmgr_core PRIVATE ${CMAKE_SOURCE_DIR}/src)

# ---------------------------------------------------------------------------
# Resources: embed the application manifest and Win32 VS_VERSION_INFO
# ---------------------------------------------------------------------------
set(APP_EXTRA_SOURCES src/main.cpp)
if(MSVC)
    enable_language(RC)
    set_source_files_properties(
        "${CMAKE_SOURCE_DIR}/resources/app.rc"
        PROPERTIES OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/resources/app.manifest"
    )
    list(APPEND APP_EXTRA_SOURCES resources/app.rc)
else()
    set(RC_INPUT  "${CMAKE_SOURCE_DIR}/resources/app.rc")
    set(RC_OUTPUT "${CMAKE_BINARY_DIR}/app_rc.o")
    set(_RC_TOOL  "${CMAKE_RC_COMPILER}")
    if(NOT _RC_TOOL)
        set(_RC_TOOL "windres")
    endif()

    add_custom_command(
        OUTPUT  "${RC_OUTPUT}"
        COMMAND "${_RC_TOOL}" -I "${CMAKE_SOURCE_DIR}/resources" "${RC_INPUT}" -o "${RC_OUTPUT}"
        DEPENDS "${RC_INPUT}"
                "${CMAKE_SOURCE_DIR}/resources/app.manifest"
        COMMENT "Compiling resource file (MinGW windres)"
        VERBATIM
    )
    list(APPEND APP_EXTRA_SOURCES "${RC_OUTPUT}")
endif()

# ---------------------------------------------------------------------------
# Executable target (outputs kept inside build/)
# ---------------------------------------------------------------------------
add_executable(${PROJECT_NAME} ${APP_EXTRA_SOURCES} $<TARGET_OBJECTS:vhdbootmgr_core>)
target_include_directories(${PROJECT_NAME} PRIVATE ${CMAKE_SOURCE_DIR}/src)

# ---------------------------------------------------------------------------
# MSVC: app.rc already embeds RT_MANIFEST (ID 1); suppress linker duplicate
# ---------------------------------------------------------------------------
if(MSVC)
    target_link_options(${PROJECT_NAME} PRIVATE "/MANIFEST:NO")
endif()

# ---------------------------------------------------------------------------
# Link libraries
# ---------------------------------------------------------------------------
set(VHDBOOTMGR_LIBS
    kernel32
    user32
    advapi32
    virtdisk
    uuid
    version
)

target_link_libraries(${PROJECT_NAME} PRIVATE ${VHDBOOTMGR_LIBS})

# ---------------------------------------------------------------------------
# Non-elevated standalone unit tests (no UAC manifest)
# ---------------------------------------------------------------------------
if(VHDBOOTMGR_BUILD_TESTS)
    include(CTest)
    enable_testing()
    add_executable(vhdbootmgr_tests tests/unit_tests.cpp $<TARGET_OBJECTS:vhdbootmgr_core>)
    target_include_directories(vhdbootmgr_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(vhdbootmgr_tests PRIVATE ${VHDBOOTMGR_LIBS})
    add_test(NAME vhdbootmgr_unit_tests COMMAND vhdbootmgr_tests)
endif()

# ---------------------------------------------------------------------------
# Install rule
# ---------------------------------------------------------------------------
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin)
