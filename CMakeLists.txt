# Generated Cmake Pico project file
cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(EXECUTABLE_NAME "ZX_RGBI_TO_VGA_HDMI")

set(PICO_BOARD pico)
set(PICO_PLATFORM rp2040)

# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.3.1)
set(toolchainVersion 15_2_Rel1)
set(picotoolVersion 2.3.1)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

project(ZX_RGBI_TO_VGA_HDMI C CXX ASM)

# Use SPI clock divider 4 in boot_stage2 so 270 MHz (720x576) stays within QSPI Flash limits (67.5 MHz)
add_compile_definitions(PICO_FLASH_SPI_CLKDIV=4)

# Initialize the Raspberry Pi Pico SDK
pico_sdk_init()

add_executable(${EXECUTABLE_NAME})

target_sources(
    ${EXECUTABLE_NAME} PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/src/g_config.c
    ${CMAKE_CURRENT_LIST_DIR}/src/main.c
    ${CMAKE_CURRENT_LIST_DIR}/src/options.c
    ${CMAKE_CURRENT_LIST_DIR}/src/settings.c
    ${CMAKE_CURRENT_LIST_DIR}/src/led.c
    ${CMAKE_CURRENT_LIST_DIR}/src/serial_menu.c
    ${CMAKE_CURRENT_LIST_DIR}/src/osd/osd.c
    ${CMAKE_CURRENT_LIST_DIR}/src/osd/osd_menu.c
    ${CMAKE_CURRENT_LIST_DIR}/src/video/dvi.c
    ${CMAKE_CURRENT_LIST_DIR}/src/video/rgb_capture.c
    ${CMAKE_CURRENT_LIST_DIR}/src/video/v_buf.c
    ${CMAKE_CURRENT_LIST_DIR}/src/video/vga.c
    ${CMAKE_CURRENT_LIST_DIR}/src/video/video_output.c
)

pico_generate_pio_header(${EXECUTABLE_NAME}
    ${CMAKE_CURRENT_LIST_DIR}/src/video/video.pio
    ${CMAKE_CURRENT_LIST_DIR}/src/ws2812.pio
)

pico_enable_stdio_uart(${EXECUTABLE_NAME} 0)
pico_enable_stdio_usb(${EXECUTABLE_NAME} 1)

target_include_directories(${EXECUTABLE_NAME} PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/src
    ${CMAKE_CURRENT_LIST_DIR}/src/video
    ${CMAKE_CURRENT_LIST_DIR}/src/osd
)

target_link_libraries(${EXECUTABLE_NAME}
    hardware_pio
    hardware_dma
    hardware_flash
    pico_multicore
    pico_unique_id
    pico_stdlib
    pico_stdio_usb
)

target_compile_options(${EXECUTABLE_NAME} PRIVATE
    -O3
)

target_compile_definitions(${EXECUTABLE_NAME} PRIVATE
    BOARD_RP2040_ZERO
    OSD_MENU_ENABLE
    OSD_ENABLE
    SERIAL_MENU_ENABLE
)

target_link_options(${EXECUTABLE_NAME} PRIVATE
    -Wl,--print-memory-usage
)

message(STATUS "Output firmware: ${EXECUTABLE_NAME}.uf2")

pico_add_extra_outputs(${EXECUTABLE_NAME})

set_property(DIRECTORY APPEND PROPERTY ADDITIONAL_CLEAN_FILES
    "${CMAKE_BINARY_DIR}/CMakeFiles/${EXECUTABLE_NAME}.dir"
)
