cmake_minimum_required(VERSION 3.13)

if (NOT DEFINED PICO_SDK_PATH OR "${PICO_SDK_PATH}" STREQUAL "")
    if (DEFINED ENV{PICO_SDK_PATH} AND NOT "$ENV{PICO_SDK_PATH}" STREQUAL "")
        set(PICO_SDK_PATH "$ENV{PICO_SDK_PATH}")
    else()
        set(PICO_SDK_PATH "${CMAKE_CURRENT_LIST_DIR}/third_party/pico-sdk")
    endif()
endif()

include(${PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(usb_sniffer_lite C CXX ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

pico_sdk_init()

add_executable(usb_sniffer_lite
    firmware/main.c
    firmware/utils.c
    firmware/capture.c
    firmware/command.c
    firmware/stream.c
    firmware/usb.c
    firmware/usb_std.c
    firmware/usb_descriptors.c
)

target_include_directories(usb_sniffer_lite PRIVATE firmware)

target_compile_definitions(usb_sniffer_lite PRIVATE
    PICO_CORE1_STACK_SIZE=0x800
)

target_link_libraries(usb_sniffer_lite PRIVATE
    pico_stdlib
    pico_multicore
    pico_unique_id
    hardware_pio
    hardware_clocks
    hardware_timer
    hardware_resets
)

pico_add_extra_outputs(usb_sniffer_lite)
