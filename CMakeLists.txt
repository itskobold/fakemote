cmake_minimum_required(VERSION 3.13)

find_program(STRIPIOS stripios REQUIRED)

set(FAKEMOTE_MAJOR 0)
set(FAKEMOTE_MINOR 5)
set(FAKEMOTE_PATCH 1)
execute_process(COMMAND
    git describe --dirty --always --exclude "*"
    OUTPUT_VARIABLE FAKEMOTE_HASH
    OUTPUT_STRIP_TRAILING_WHITESPACE
)

project(
    fakemote
    VERSION ${FAKEMOTE_MAJOR}.${FAKEMOTE_MINOR}.${FAKEMOTE_PATCH}
    LANGUAGES ASM C
)

set(ARCH -mcpu=arm926ej-s -mthumb -mthumb-interwork -mbig-endian)

set(CMAKE_C_STANDARD 11)

add_compile_options(
    ${ARCH}
    -Os
    -g3
    -ffreestanding
    -fomit-frame-pointer
    -ffunction-sections
    -Wall
    -fno-builtin
)

# The module has a fixed amount of room (see link.ld), so everything is built
# for size (-Os above)

add_executable(fakemote
    source/start.s
    source/main.c
    source/dbglog.c
    source/hci_state.c
    source/injmessage.c
    source/input_device.c
    source/button_map.c
    source/fake_wiimote.c
    source/fake_wiimote_mgr.c
    source/libc.c
    source/wiimote_crypto.c
    source/conf.c
    source/bt_ds4.c
    source/sbc_enc.c
)

target_include_directories(fakemote PRIVATE
    include
)

target_compile_definitions(fakemote PRIVATE
    FAKEMOTE_MAJOR=${FAKEMOTE_MAJOR}
    FAKEMOTE_MINOR=${FAKEMOTE_MINOR}
    FAKEMOTE_PATCH=${FAKEMOTE_PATCH}
    FAKEMOTE_HASH=${FAKEMOTE_HASH}
)

target_link_libraries(fakemote PRIVATE
    cios-lib
    gcc
    embedded-game-controller
)

target_link_options(fakemote PRIVATE
    ${ARCH}
    -nostartfiles
    -nostdlib
    -Wl,-T,${CMAKE_CURRENT_SOURCE_DIR}/link.ld,-Map,${CMAKE_PROJECT_NAME}.map
    -Wl,--gc-sections
    -Wl,-static
)

add_custom_target(app ALL
    DEPENDS ${CMAKE_BINARY_DIR}/FAKEMOTE.app
)

add_custom_command(
    DEPENDS ${CMAKE_PROJECT_NAME}
    OUTPUT ${CMAKE_BINARY_DIR}/FAKEMOTE.app
    COMMAND ${STRIPIOS} ${CMAKE_PROJECT_NAME}.elf ${CMAKE_BINARY_DIR}/FAKEMOTE.app
)

# Fixes to embedded-game-controller's USB backend and drivers that aren't
# upstream yet (see patches/): applied to the submodule's working tree, once.
# .gitmodules ignores the submodule's changes, so the tree (and the version
# hash) stays clean.
set(EGC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/embedded-game-controller)
set(EGC_PATCHES ${CMAKE_CURRENT_SOURCE_DIR}/patches/egc-usb-fixes.patch)
foreach(EGC_PATCH ${EGC_PATCHES})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${EGC_PATCH})
    # (safe.directory: the tree may belong to another user, in a container)
    execute_process(
        COMMAND git -c safe.directory=* -C ${EGC_DIR} apply --reverse --check ${EGC_PATCH}
        RESULT_VARIABLE EGC_PATCH_APPLIED
        OUTPUT_QUIET ERROR_QUIET
    )
    if(NOT EGC_PATCH_APPLIED EQUAL 0)
        execute_process(
            COMMAND git -c safe.directory=* -C ${EGC_DIR} apply ${EGC_PATCH}
            RESULT_VARIABLE EGC_PATCH_FAILED
        )
        if(NOT EGC_PATCH_FAILED EQUAL 0)
            message(FATAL_ERROR "Can't apply ${EGC_PATCH} to ${EGC_DIR}: "
                "refresh the patch, or drop it if egc has the fixes now")
        endif()
        message(STATUS "Applied ${EGC_PATCH}")
    endif()
endforeach()

add_subdirectory(embedded-game-controller)
