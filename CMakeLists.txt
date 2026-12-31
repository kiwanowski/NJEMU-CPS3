cmake_minimum_required(VERSION 3.12)
project(NJEMU_CPS3 VERSION 1.0.2 LANGUAGES C)

# NJEMU CPS3: a Capcom CPS-3 emulator for the Sony PSP.
#
# With the PSPSDK toolchain this builds EBOOT.PBP:
#   cmake -S . -B build_psp -DCMAKE_TOOLCHAIN_FILE=$PSPDEV/psp/share/pspdev.cmake
# With a host compiler it builds the development tools instead: the headless
# CPS3 core runner (tests/cps3_headless.c) and the unit tests (ctest).

include(CTest)
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/NJEMUHostTools.cmake")
njemu_enable_host_tools()

option(GUI "Interactive menus and file browser (OFF: game_name.ini selects the game)" ON)
option(KERNEL_MODE "PSP: kernel-mode build" OFF)
option(RELEASE "Hide bootleg sets in the file browser" OFF)
option(COPY_RESOURCES "Copy resources into the build directory instead of linking" OFF)
option(SH2_TRANSLATOR_O2 "Build the SH-2 recompiler's translator at -O2 without loop unrolling" ON)

if(PSP)
    set(NJEMU_CPS3_PSP ON)
else()
    set(NJEMU_CPS3_PSP OFF)
endif()

# ------------------------------------------------------------------------------
# Version
# ------------------------------------------------------------------------------

include("${CMAKE_SOURCE_DIR}/cmake/NJEMUVersion.cmake")
njemu_derive_version("${CMAKE_SOURCE_DIR}" "${PROJECT_VERSION}")
message(STATUS "NJEMU CPS3 version: ${NJEMU_DISPLAY_VERSION} [artifact ${NJEMU_VERSION}; ${NJEMU_VERSION_SOURCE}]")

# ------------------------------------------------------------------------------
# Compiler flags
# ------------------------------------------------------------------------------

set(COMMON_FLAGS
    -O3
    -ffast-math
    -ffunction-sections
    -fdata-sections
)
if(NJEMU_CPS3_PSP)
    # Allegrex: MIPS II plus ROTR/EXT/INS/SEB/SEH, which the SH-2
    # recompiler's MIPS emitter uses.
    list(APPEND COMMON_FLAGS
        -march=allegrex
        -mtune=allegrex
        -mno-check-zero-division
    )
endif()
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    list(APPEND COMMON_FLAGS
        -fsingle-precision-constant
        -fipa-pta
    )
    # PSP's 16 KB 2-way I-cache (on both main CPU and ME) is easily overflowed
    # by GCC's loop unrolling; hot loops in cps3_video/cps3/cps3_cache are
    # structured explicitly instead.
    if(NOT NJEMU_CPS3_PSP)
        list(APPEND COMMON_FLAGS -funroll-loops)
    endif()
endif()

set(WARNING_OPTIONS
    -Wall
    -Wextra
    -Werror
)

# The SH-2 interpreter/recompiler is imported from PicoDrive largely
# unmodified; keep its diagnostics visible but not fatal.
set(CPS3_SH2_SOURCES
    src/cpu/sh2/sh2.c
    src/cpu/sh2/mame/sh2pico.c
    src/cpu/sh2/compiler.c
    src/cpu/sh2/drc/cmn.c
)
# The translator is large and runs in bursts (code a game runs for the
# first time, mostly at scene changes): -O2 without unrolling keeps it
# smaller for the PSP's 16 KB instruction cache. Translated code is the
# same either way; SH2_TRANSLATOR_O2=OFF builds it like the rest, to
# compare the two on the hardware (the debug log names the one in use).
if(SH2_TRANSLATOR_O2)
    set_property(SOURCE src/cpu/sh2/compiler.c APPEND PROPERTY COMPILE_OPTIONS
        -O2 -fno-unroll-loops)
endif()
set_property(SOURCE ${CPS3_SH2_SOURCES} src/cpu/sh2/mame/sh2dasm.c
    APPEND PROPERTY COMPILE_OPTIONS
    -Wno-error -Wno-unused-parameter -Wno-sign-compare -Wno-unused-function
    -Wno-unused-variable -Wno-unused-but-set-variable -Wno-null-dereference
    -Wno-missing-field-initializers -Wno-implicit-fallthrough -Wno-unused-label
    -Wno-empty-body -Wno-type-limits)

# Platform-neutral CPS3 machine: FBNeo-derived core plus the SH-2 CPU.
set(CPS3_CORE_SOURCES
    src/cps3/cps3.c
    src/cps3/cps3_flash.c
    src/cps3/cps3_games.c
    src/cps3/cps3_sh2soc.c
    src/cps3/cps3_sound.c
    src/cps3/cps3_video.c
    ${CPS3_SH2_SOURCES}
)

# ------------------------------------------------------------------------------
# miniz (ZIP reading)
# ------------------------------------------------------------------------------

find_package(miniz 3.1.2 CONFIG QUIET)
if(TARGET miniz::miniz)
    set(NJEMU_MINIZ_TARGET miniz::miniz)
    get_target_property(MINIZ_INCLUDE_DIRS ${NJEMU_MINIZ_TARGET} INTERFACE_INCLUDE_DIRECTORIES)
    get_target_property(MINIZ_COMPILE_DEFINITIONS ${NJEMU_MINIZ_TARGET} INTERFACE_COMPILE_DEFINITIONS)
    if(NOT MINIZ_INCLUDE_DIRS)
        set(MINIZ_INCLUDE_DIRS "")
    endif()
    if(NOT MINIZ_COMPILE_DEFINITIONS)
        set(MINIZ_COMPILE_DEFINITIONS "")
    endif()
elseif(NJEMU_CPS3_PSP)
    message(FATAL_ERROR "miniz 3.1.2 is required (part of the pspdev toolchain)")
endif()

# ------------------------------------------------------------------------------
# Generated runtime data (built with the native host tool)
# ------------------------------------------------------------------------------

set(GAME_METADATA_SOURCE "${CMAKE_SOURCE_DIR}/metadata/cps3.tsv")
set(GAME_METADATA_OUTPUT "${CMAKE_BINARY_DIR}/game_metadata.cps3")
set(GAMELIST_OUTPUT "${CMAKE_BINARY_DIR}/gamelist_cps3.txt")
add_custom_command(
    OUTPUT "${GAME_METADATA_OUTPUT}" "${GAMELIST_OUTPUT}"
    COMMAND "${NJEMU_HOST_TOOL}"
        game-metadata
        --core cps3
        --source "${GAME_METADATA_SOURCE}"
        --output "${GAME_METADATA_OUTPUT}"
        --gamelist-output "${GAMELIST_OUTPUT}"
    DEPENDS ${NJEMU_HOST_TOOL_TARGET} "${GAME_METADATA_SOURCE}"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    VERBATIM
)
add_custom_target(game_metadata ALL DEPENDS "${GAME_METADATA_OUTPUT}" "${GAMELIST_OUTPUT}")

# ------------------------------------------------------------------------------
# PSP emulator
# ------------------------------------------------------------------------------

if(NJEMU_CPS3_PSP)
    # Runtime build ID (njemu_build_id[]), checked on every build so that it
    # follows commits and uncommitted edits made after CMake was configured;
    # debug_log.txt starts with it.
    set(NJEMU_BUILD_ID_SOURCE "${CMAKE_BINARY_DIR}/generated/build_id.c")
    add_custom_target(build_id
        COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
            "-DRELEASE_VERSION=${PROJECT_VERSION}"
            "-DOUTPUT=${NJEMU_BUILD_ID_SOURCE}"
            -P "${CMAKE_SOURCE_DIR}/cmake/NJEMUBuildId.cmake"
        BYPRODUCTS "${NJEMU_BUILD_ID_SOURCE}"
        VERBATIM
    )

    set(EMU_SOURCES
        src/emumain.c
        src/common/audio_producer_binding_cpu.c
        src/common/audio_producer_cpu.c
        src/common/config.c
        src/common/filer.c
        src/common/font/ascii_14p.c
        src/common/font/bshadow.c
        src/common/font/font_s.c
        src/common/font/graphic.c
        src/common/font/latin1_14.c
        src/common/game_metadata.c
        src/common/icon/cps_l.c
        src/common/icon/cps_s.c
        src/common/input_driver.c
        src/common/input_state.c
        src/common/loadrom.c
        src/common/memory_plan.c
        src/common/platform_memory_info.c
        src/common/power_driver.c
        src/common/sound.c
        src/common/ticker_driver.c
        src/common/ui_draw.c
        src/common/ui_draw_driver.c
        src/common/ui_layout.c
        src/common/ui_text.c
        src/common/ui_utf8.c
        src/common/video_driver.c
        src/common/zip_archive.c
        src/cps3/cps3drv.c
        src/psp/psp_audio.c
        src/psp/psp_cache_storage.c
        src/psp/psp_drivers.c
        src/psp/psp_input.c
        src/psp/psp_jit.c
        src/psp/psp_platform.c
        src/psp/psp_power.c
        src/psp/psp_thread.c
        src/psp/psp_me.c
        src/psp/psp_me_resolve.c
        src/psp/psp_sampler.c
        src/psp/psp_ticker.c
        src/psp/psp_ui_draw.c
        src/psp/psp_video.c
        "${NJEMU_BUILD_ID_SOURCE}"
        ${CPS3_CORE_SOURCES}
    )
    if(GUI)
        list(APPEND EMU_SOURCES
            src/common/icon/menu_extra.c
            src/common/png.c
            src/common/ui.c
            src/common/ui_menu.c
        )
    else()
        list(APPEND EMU_SOURCES src/common/no_gui.c)
    endif()

    add_executable(CPS3 ${EMU_SOURCES})
    add_dependencies(CPS3 game_metadata build_id)
    target_include_directories(CPS3 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_options(CPS3 PRIVATE ${COMMON_FLAGS} ${WARNING_OPTIONS})
    target_compile_definitions(CPS3 PRIVATE
        PLATFORM_STR="PSP"
        TARGET_STR="CPS3"
        VERSION_MAJOR=${NJEMU_VERSION_MAJOR}
        VERSION_MINOR=${NJEMU_VERSION_MINOR}
        VERSION_STR="${NJEMU_RELEASE_VERSION}"
        # Audio runs one priority below the emulation thread.
        NJEMU_MAIN_THREAD_PRIORITY=32
        NJEMU_SOUND_THREAD_PRIORITY=33
        DRC_SH2=1
        # Smaller recompiler descriptor rings for the PSP's memory.
        SH2_DRC_SMALL=1
    )
    if(GUI)
        target_compile_definitions(CPS3 PRIVATE GUI)
    endif()
    if(KERNEL_MODE)
        target_compile_definitions(CPS3 PRIVATE KERNEL_MODE)
    endif()
    if(RELEASE)
        target_compile_definitions(CPS3 PRIVATE RELEASE=1)
    endif()
    if(SH2_TRANSLATOR_O2)
        target_compile_definitions(CPS3 PRIVATE SH2_TRANSLATOR_O2=1)
    endif()

    set_property(TARGET CPS3 PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    # The recompiler keeps SH-2 SR in a fixed host register that the memory
    # handlers access as a global register variable: no LTO for those files.
    set_property(SOURCE src/cpu/sh2/compiler.c src/cps3/cps3.c src/cps3/cps3_sh2soc.c
        APPEND PROPERTY COMPILE_OPTIONS -fno-lto)
    # The sampling profiler's alarm handler runs in the kernel's interrupt
    # context, where $gp is not ours: no $gp-relative data, no LTO.
    set_property(SOURCE src/psp/psp_sampler.c APPEND PROPERTY COMPILE_OPTIONS -G0 -fno-lto)
    # Code the Media Engine runs (psp_me.c's job loop, psp_me_resolve.c's
    # job): no LTO, no $gp-relative data of its own.
    set_property(SOURCE src/psp/psp_me.c src/psp/psp_me_resolve.c
        APPEND PROPERTY COMPILE_OPTIONS -G0 -fno-lto)

    # Keep miniz's usage requirements local to the files that use it.
    set_source_files_properties(
        src/common/zip_archive.c
        src/common/png.c
        PROPERTIES
        INCLUDE_DIRECTORIES "${MINIZ_INCLUDE_DIRS}"
        COMPILE_DEFINITIONS "${MINIZ_COMPILE_DEFINITIONS}"
    )
    target_link_libraries(CPS3 PRIVATE
        pspdisplay
        pspge
        pspctrl
        pspaudio
        pspgu
        psppower
        pspwlan
        pspdebug
        # kuKernelCall and sctrlHENFindFunction (CFW SystemControl): hardware
        # CPU counters and the sampling profiler for debug runs
        pspkubridge
        pspsystemctrl_user
        "$<LINK_ONLY:${NJEMU_MINIZ_TARGET}>"
    )

    # debug_symbols.txt: the program's functions, which the sampling
    # profiler (psp_sampler.c) names its samples with
    set(NJEMU_SYMBOLS_FILE "${CMAKE_BINARY_DIR}/debug_symbols.txt")
    add_dependencies(CPS3 ${NJEMU_HOST_TOOL_TARGET})
    add_custom_command(TARGET CPS3 POST_BUILD
        COMMAND "${NJEMU_HOST_TOOL}" elf-symbols "$<TARGET_FILE:CPS3>" "${NJEMU_SYMBOLS_FILE}"
            --build-id-from "${NJEMU_BUILD_ID_SOURCE}"
        VERBATIM
    )

    include("${CMAKE_SOURCE_DIR}/cmake/NJEMUArtworkValidation.cmake")
    set(BUILD_PRX ON)
    set(PSP_ARTWORK_DIR "${CMAKE_SOURCE_DIR}/data/artwork/cps3")
    create_pbp_file(
        TARGET CPS3
        # The XMB icon (144x80 RGBA, rounded transparent corners); no XMB
        # background or preview images.
        ICON_PATH "${PSP_ARTWORK_DIR}/icon_144_80.png"
        # create_pbp_file() forwards TITLE through a shell command.
        TITLE "NJEMU CPS3 ${NJEMU_RELEASE_VERSION}"
        VERSION "${NJEMU_RELEASE_VERSION}"
        # Request the large user-memory partition.
        MEMSIZE 1
    )

    # The recompiler's tests for the MIPS back end, only when asked for: see
    # src/psp/psp_sh2_tests.c. ARGUMENT is the one the test is run with.
    function(njemu_psp_sh2_test name title argument)
        add_executable(${name} EXCLUDE_FROM_ALL
            tests/${name}.c src/psp/psp_sh2_tests.c src/psp/psp_jit.c ${ARGN})
        set_property(SOURCE tests/${name}.c
            APPEND PROPERTY COMPILE_DEFINITIONS main=sh2_test_main)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_options(${name} PRIVATE ${COMMON_FLAGS} ${WARNING_OPTIONS})
        target_compile_definitions(${name} PRIVATE DRC_SH2=1 SH2_DRC_SMALL=1
            SH2_TEST_NAME="${name}" SH2_TEST_ARGUMENT="${argument}")
        target_link_libraries(${name} PRIVATE pspdebug pspdisplay pspge)
        set_target_properties(${name} PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${name}")
        create_pbp_file(TARGET ${name} TITLE "${title}" MEMSIZE 1)
    endfunction()
    njemu_psp_sh2_test(sh2_random_tests "SH-2 random programs" "-v"
        src/cpu/sh2/mame/sh2dasm.c ${CPS3_SH2_SOURCES})
    njemu_psp_sh2_test(cps3_drc_tests "SH-2 recompiler tests" ""
        ${CPS3_CORE_SOURCES})
    njemu_psp_sh2_test(cps3_ram_code_tests "SH-2 code in RAM" "300"
        src/cpu/sh2/mame/sh2dasm.c ${CPS3_CORE_SOURCES})

    # --------------------------------------------------------------------------
    # Runtime layout
    # --------------------------------------------------------------------------

    set(RESOURCE_DIR "${CMAKE_SOURCE_DIR}/resources/cps3/")
    set(NJEMU_RUNTIME_DATA_DIRS roms config nvram cache)

    set(NJEMU_RUNTIME_LAYOUT_DIR "${CMAKE_BINARY_DIR}/generated/runtime_layout")
    set(NJEMU_DEFAULT_GAME_SELECTOR "${NJEMU_RUNTIME_LAYOUT_DIR}/game_name.ini")
    file(MAKE_DIRECTORY "${NJEMU_RUNTIME_LAYOUT_DIR}")
    file(WRITE "${NJEMU_DEFAULT_GAME_SELECTOR}" "")
    set(NJEMU_RUNTIME_PLACEHOLDER_FILES)
    foreach(_dir IN LISTS NJEMU_RUNTIME_DATA_DIRS)
        set(_placeholder "${NJEMU_RUNTIME_LAYOUT_DIR}/${_dir}/_placeholder")
        file(MAKE_DIRECTORY "${NJEMU_RUNTIME_LAYOUT_DIR}/${_dir}")
        file(WRITE "${_placeholder}" "")
        list(APPEND NJEMU_RUNTIME_PLACEHOLDER_FILES "${_placeholder}")
    endforeach()

    # Development staging: read-only inputs are linked from resources/cps3,
    # mutable ones are copied once so running a build never modifies the tree.
    set(NJEMU_BUILD_RESOURCE_ENTRIES README.md game_name.ini roms config nvram)
    set(MUTABLE_RESOURCE_ENTRIES config nvram game_name.ini)
    foreach(_entry IN LISTS NJEMU_BUILD_RESOURCE_ENTRIES)
        set(_source "${RESOURCE_DIR}${_entry}")
        set(_link "${CMAKE_BINARY_DIR}/${_entry}")
        if(NOT EXISTS "${_source}")
            continue()
        endif()
        list(FIND MUTABLE_RESOURCE_ENTRIES "${_entry}" _mutable)
        if(COPY_RESOURCES OR NOT _mutable EQUAL -1)
            if(NOT EXISTS "${_link}" AND NOT IS_SYMLINK "${_link}")
                file(COPY "${_source}" DESTINATION "${CMAKE_BINARY_DIR}")
            endif()
        elseif(NOT EXISTS "${_link}" AND NOT IS_SYMLINK "${_link}")
            file(CREATE_LINK "${_source}" "${_link}" SYMBOLIC)
        endif()
    endforeach()
    foreach(_dir IN LISTS NJEMU_RUNTIME_DATA_DIRS)
        if(NOT EXISTS "${CMAKE_BINARY_DIR}/${_dir}" AND NOT IS_SYMLINK "${CMAKE_BINARY_DIR}/${_dir}")
            file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/${_dir}")
        endif()
    endforeach()

    # --------------------------------------------------------------------------
    # Install: the memory-stick folder (PSP/GAME/CPS3)
    # --------------------------------------------------------------------------

    # pspdev.cmake presets the prefix to the SDK itself: never install there.
    if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT OR
       CMAKE_INSTALL_PREFIX STREQUAL "${PSPDEV}/psp")
        set(CMAKE_INSTALL_PREFIX "${CMAKE_BINARY_DIR}/install" CACHE PATH "Install path prefix" FORCE)
    endif()
    install(FILES "${CMAKE_BINARY_DIR}/EBOOT.PBP" DESTINATION .)
    install(FILES "${RESOURCE_DIR}README.md" DESTINATION .)
    install(FILES "${GAME_METADATA_OUTPUT}" "${GAMELIST_OUTPUT}" DESTINATION .)
    install(FILES "${NJEMU_DEFAULT_GAME_SELECTOR}" DESTINATION .)
    install(FILES "${NJEMU_SYMBOLS_FILE}" DESTINATION .)
    foreach(_placeholder IN LISTS NJEMU_RUNTIME_PLACEHOLDER_FILES)
        get_filename_component(_dir "${_placeholder}" DIRECTORY)
        get_filename_component(_dir "${_dir}" NAME)
        install(FILES "${_placeholder}" DESTINATION "${_dir}")
    endforeach()
    return()
endif()

# ------------------------------------------------------------------------------
# Host development build: CPS3 core runner and unit tests
# ------------------------------------------------------------------------------

# Boots a set from extracted ROM directories, hashes/dumps frames and audio,
# and compares the interpreter, the recompiler and flash paging.
add_executable(cps3_headless tests/cps3_headless.c ${CPS3_CORE_SOURCES})
target_include_directories(cps3_headless PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(cps3_headless PRIVATE DRC_SH2=1)
target_compile_options(cps3_headless PRIVATE ${COMMON_FLAGS} ${WARNING_OPTIONS})
# CPS3_TEST_RESOLVER=1 runs the second processor's jobs on a thread
find_package(Threads REQUIRED)
target_link_libraries(cps3_headless PRIVATE Threads::Threads)

if(BUILD_TESTING)
    function(njemu_cps3_unit_test name)
        add_executable(${name} tests/${name}.c ${ARGN})
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_options(${name} PRIVATE ${WARNING_OPTIONS})
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    njemu_cps3_unit_test(cps3_flash_tests src/cps3/cps3_flash.c)
    target_compile_definitions(cps3_flash_tests PRIVATE DRC_SH2=1)
    # The recompiler: directed tests; random code in RAM that changes all the
    # time; random programs. The last two compare it with the interpreter.
    njemu_cps3_unit_test(cps3_drc_tests ${CPS3_CORE_SOURCES})
    njemu_cps3_unit_test(cps3_ram_code_tests src/cpu/sh2/mame/sh2dasm.c ${CPS3_CORE_SOURCES})
    njemu_cps3_unit_test(sh2_random_tests src/cpu/sh2/mame/sh2dasm.c ${CPS3_SH2_SOURCES})
    foreach(_test cps3_drc_tests cps3_ram_code_tests sh2_random_tests)
        # Exercise the PSP's smaller recompiler rings on the host.
        target_compile_definitions(${_test} PRIVATE DRC_SH2=1 SH2_DRC_SMALL=1)
        target_compile_options(${_test} PRIVATE ${COMMON_FLAGS})
        target_link_libraries(${_test} PRIVATE Threads::Threads)
        # Wrong code may never end.
        set_tests_properties(${_test} PROPERTIES TIMEOUT 300)
    endforeach()
    njemu_cps3_unit_test(cps3_video_tests src/cps3/cps3_video.c)
    target_compile_definitions(cps3_video_tests PRIVATE DRC_SH2=1)
    target_link_libraries(cps3_video_tests PRIVATE Threads::Threads)
    set_tests_properties(cps3_video_tests PROPERTIES ENVIRONMENT "CPS3_TEST_RESOLVER=1")

    njemu_cps3_unit_test(frame_pacing_tests)
    njemu_cps3_unit_test(game_pacing_defaults_tests)
    njemu_cps3_unit_test(auto_frameskip_tests)
    njemu_cps3_unit_test(sound_output_contract_tests)
    njemu_cps3_unit_test(ui_layout_tests src/common/ui_layout.c src/common/video_driver.c)
    njemu_cps3_unit_test(menu_icon_tests src/common/icon/menu_extra.c)
    njemu_cps3_unit_test(menu_section_rules_tests)
    njemu_cps3_unit_test(ui_text_tests src/common/ui_text.c)
    njemu_cps3_unit_test(ui_utf8_tests src/common/ui_utf8.c)
    njemu_cps3_unit_test(ui_draw_tests src/common/ui_draw.c src/common/ui_draw_driver.c
        src/common/ui_layout.c src/common/ui_utf8.c src/common/video_driver.c
        src/common/font/ascii_14p.c src/common/font/bshadow.c src/common/font/font_s.c
        src/common/font/graphic.c src/common/font/latin1_14.c
        src/common/icon/cps_l.c src/common/icon/cps_s.c src/common/icon/menu_extra.c)
    njemu_cps3_unit_test(filer_tests src/common/ui_text.c)
    target_compile_definitions(filer_tests PRIVATE GUI VERSION_STR="test")
    njemu_cps3_unit_test(config_tests)
    target_compile_definitions(config_tests PRIVATE GUI VERSION_STR="test")
    njemu_cps3_unit_test(snapshot_tests src/common/ui_text.c)
    target_compile_definitions(snapshot_tests PRIVATE GUI PLATFORM_STR="test"
        TARGET_STR="test" VERSION_STR="test")
    njemu_cps3_unit_test(cps3_saving_tests src/common/platform_memory_info.c src/common/ui_text.c)
    target_compile_definitions(cps3_saving_tests PRIVATE GUI PLATFORM_STR="test"
        TARGET_STR="test" VERSION_STR="test" NJEMU_SOUND_THREAD_PRIORITY=1)
    njemu_cps3_unit_test(loadrom_tests src/common/loadrom.c src/common/ui_text.c)
    njemu_cps3_unit_test(platform_memory_info_tests src/common/platform_memory_info.c)
    njemu_cps3_unit_test(memory_plan_tests src/common/memory_plan.c src/common/platform_memory_info.c)
    njemu_cps3_unit_test(input_state_tests src/common/input_state.c)
    njemu_cps3_unit_test(power_driver_tests src/common/power_driver.c)

    add_executable(game_metadata_reader_tests
        tests/game_metadata_reader_tests.c
        src/common/game_metadata.c)
    target_include_directories(game_metadata_reader_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_options(game_metadata_reader_tests PRIVATE ${WARNING_OPTIONS})
    add_dependencies(game_metadata_reader_tests game_metadata)
    add_test(NAME game_metadata_reader_tests
        COMMAND game_metadata_reader_tests "${GAME_METADATA_OUTPUT}")

    if(TARGET miniz::miniz)
        njemu_cps3_unit_test(zip_archive_tests)
        target_include_directories(zip_archive_tests PRIVATE ${MINIZ_INCLUDE_DIRS})
        target_compile_definitions(zip_archive_tests PRIVATE
            ${MINIZ_COMPILE_DEFINITIONS}
            TEST_ZIP_ARCHIVE_PATH="${CMAKE_CURRENT_BINARY_DIR}/zip_archive_tests.zip"
            TEST_ZIP_DIRECTORY="${CMAKE_CURRENT_BINARY_DIR}")
        target_link_libraries(zip_archive_tests PRIVATE "$<LINK_ONLY:${NJEMU_MINIZ_TARGET}>")
        njemu_cps3_unit_test(png_tests src/common/ui_text.c)
        target_include_directories(png_tests PRIVATE ${MINIZ_INCLUDE_DIRS})
        target_compile_definitions(png_tests PRIVATE ${MINIZ_COMPILE_DEFINITIONS}
            GUI PLATFORM_STR="test" TARGET_STR="test" VERSION_STR="test")
        target_link_libraries(png_tests PRIVATE "$<LINK_ONLY:${NJEMU_MINIZ_TARGET}>")
    else()
        message(STATUS "miniz not found: skipping zip_archive_tests and png_tests")
    endif()

    # Host tool self-tests and source validation.
    add_test(NAME host_tool_metadata_tests
        COMMAND "${NJEMU_HOST_TEST}"
            --source-dir "${CMAKE_CURRENT_SOURCE_DIR}"
            --scratch-dir "${CMAKE_BINARY_DIR}/generated/host-tests/metadata"
            --suite metadata)
    add_test(NAME host_tool_elf_tests
        COMMAND "${NJEMU_HOST_TEST}"
            --source-dir "${CMAKE_CURRENT_SOURCE_DIR}"
            --scratch-dir "${CMAKE_BINARY_DIR}/generated/host-tests/elf"
            --suite elf)
    add_test(NAME game_metadata_source_validation
        COMMAND "${NJEMU_HOST_TOOL}" game-metadata --core cps3
            --source "${GAME_METADATA_SOURCE}" --validate-only)
endif()
