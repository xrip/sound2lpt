cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 23)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(OUTPUT_DIR "${CMAKE_SOURCE_DIR}/bin/")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${OUTPUT_DIR}")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${OUTPUT_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${OUTPUT_DIR}")

set(PICO_FLASH_SIZE_BYTES 16777216)
#set(PICO_PLATFORM rp2040)
#set(PICO_PLATFORM rp2350-arm-s)
#set(PICO_BOARD WEACT_STUDIO_RP2350B_CORE)

include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(sound2lpt C CXX ASM)
SET(BUILD_NAME "${PROJECT_NAME}")
pico_sdk_init()

add_compile_options(
        -flto
        -fwhole-program
        -ffunction-sections
        -fdata-sections
        -Ofast
)


add_link_options(-flto -fwhole-program)

add_executable(${PROJECT_NAME}
        src/main.c

        src/tandy/tandy.c
        src/cms/cms.c
        src/covox/covox.c
        src/dss/dss.c
        opl/emu8950.c
        opl/tll_table_flash.c
        opl/slot_render.cpp
        opl/slot_render_pico.S
        opl/opl_pico.c
)

pico_define_boot_stage2(slower_boot2 ${PICO_DEFAULT_BOOT_STAGE2_FILE})
target_compile_definitions(slower_boot2 PRIVATE PICO_FLASH_SPI_CLKDIV=4)

pico_generate_pio_header(${PROJECT_NAME}
        ${CMAKE_CURRENT_SOURCE_DIR}/src/lpt.pio
        OUTPUT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src/
)

target_include_directories(${PROJECT_NAME} PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}
        ${CMAKE_CURRENT_LIST_DIR}/opl
        ${CMAKE_CURRENT_LIST_DIR}/opl/ymfm/src
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
        USE_EMU8950_OPL=1
        EMU8950_ASM=1
        EMU8950_TLL_FLASH=1
        EMU8950_NO_FLOAT=1
        EMU8950_NO_RATECONV=1
        EMU8950_NO_TIMER=1
        EMU8950_NO_TEST_FLAG=1
        EMU8950_NO_WARNINGS=1
)

target_compile_options(${PROJECT_NAME} PRIVATE -fms-extensions)

target_link_libraries(${PROJECT_NAME} PRIVATE
        pico_stdlib
        pico_runtime
        pico_multicore
        hardware_pio
        hardware_pwm
        hardware_timer
        hardware_interp
)

# Post-build step: increment build number and copy firmware files with incremental suffix
#[[add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND}
        -DPROJECT_NAME=${BUILD_NAME}
        -DOUTPUT_DIR=${OUTPUT_DIR}
        -DBUILD_NUMBER_FILE=${CMAKE_SOURCE_DIR}/.build_number
        -P ${CMAKE_SOURCE_DIR}/rename_with_build_number.cmake
        COMMENT "Appending incremental build number to firmware filenames"
)]]
execute_process(
        COMMAND git rev-parse --abbrev-ref HEAD
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_BRANCH
        OUTPUT_STRIP_TRAILING_WHITESPACE
)

execute_process(
        COMMAND git rev-parse --short HEAD
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_COMMIT_HASH
        OUTPUT_STRIP_TRAILING_WHITESPACE
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
        PICO_BUILD_NAME="${BUILD_NAME}"
        PICO_GIT_BRANCH="${GIT_BRANCH}"
        PICO_GIT_COMMIT="${GIT_COMMIT_HASH}"


        PICO_FLASH_SIZE_BYTES=16777216
        PICO_PRINTF_ALWAYS_INCLUDED=0
        PICO_PANIC_FUNCTION=0
)

pico_set_program_name(${PROJECT_NAME} "${PROJECT_NAME}")
pico_set_program_version(${PROJECT_NAME} "${GIT_BRANCH} ${GIT_COMMIT_HASH}")
pico_set_printf_implementation(${PROJECT_NAME} none)

set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME "${BUILD_NAME}")

#pico_set_linker_script(${PROJECT_NAME} "${CMAKE_SOURCE_DIR}/memmap.ld")
target_link_options(${PROJECT_NAME} PRIVATE
        -Xlinker
        --print-memory-usage
        --data-sections
        --function-sections
        #        -fanalyzer # try to find bugs
        -Wl,--wrap=atexit,--wrap=abort,--strip-all,--gc-sections # size optimizations
)

#pico_set_binary_type(${PROJECT_NAME} copy_to_ram)
pico_add_extra_outputs(${PROJECT_NAME})
