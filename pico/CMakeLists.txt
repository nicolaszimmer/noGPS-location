# SPDX-License-Identifier: AGPL-3.0-or-later
# cmake -S pico -B build/pico && make -C build/pico; then: picotool load -f -x build/pico/lte_bridge.elf (or lte_scan.elf)
# Needs cmake, gcc-arm-none-eabi and libnewlib-arm-none-eabi. The Pico SDK is downloaded into the build folder unless PICO_SDK_PATH says
# where one is.
cmake_minimum_required(VERSION 3.17)
set(PICO_BOARD pico_w CACHE STRING "the board")
if(DEFINED ENV{PICO_SDK_PATH} AND NOT PICO_SDK_PATH)
	set(PICO_SDK_PATH $ENV{PICO_SDK_PATH})
endif()
if(NOT PICO_SDK_PATH)
	set(PICO_SDK_PATH ${CMAKE_BINARY_DIR}/pico-sdk)
	if(NOT EXISTS ${PICO_SDK_PATH}/pico_sdk_init.cmake)
		execute_process(COMMAND git clone -q --depth 1 -b 2.1.1 https://github.com/raspberrypi/pico-sdk ${PICO_SDK_PATH} COMMAND_ERROR_IS_FATAL ANY)
	endif()
	if(NOT EXISTS ${PICO_SDK_PATH}/lib/mbedtls/library)		# also in a copy that an older version of this has fetched
		execute_process(COMMAND git -C ${PICO_SDK_PATH} submodule update -q --init --depth 1 lib/tinyusb lib/cyw43-driver lib/lwip lib/mbedtls COMMAND_ERROR_IS_FATAL ANY)
	endif()
endif()
include(${PICO_SDK_PATH}/pico_sdk_init.cmake)
project(lte_bridge C CXX ASM)
set(CMAKE_C_STANDARD 11)
pico_sdk_init()

# The Wi-Fi chip's bus: the SDK's program for the PIO, without the SDK's driver and without the firmware in it
function(pico_program name about)
	add_executable(${name} ${ARGN} bus.c)
	pico_generate_pio_header(${name} ${PICO_SDK_PATH}/src/rp2_common/pico_cyw43_driver/cyw43_bus_pio_spi.pio)
	target_compile_options(${name} PRIVATE -Wall -Wextra)
	target_compile_definitions(${name} PRIVATE PICO_STACK_SIZE=0x1000)
	target_link_libraries(${name} pico_stdlib pico_stdio_usb hardware_pio hardware_dma)
	pico_enable_stdio_usb(${name} 1)
	pico_enable_stdio_uart(${name} 0)
	pico_set_program_name(${name} "${name}")
	pico_set_program_description(${name} "${about}")
endfunction()

pico_program(lte_bridge "the Pico W's Wi-Fi chip over USB" bridge.c)
target_compile_definitions(lte_bridge PRIVATE CFG_TUD_CDC_RX_BUFSIZE=4096 CFG_TUD_CDC_TX_BUFSIZE=4096)

# This one holds the chip's patched firmware. It is downloaded for it and is not to be passed on.
set(DATA ${CMAKE_BINARY_DIR}/chip.bin)
file(GLOB PATCH ${CMAKE_SOURCE_DIR}/../pi5scan/*.py)
add_custom_command(OUTPUT ${DATA} COMMAND ${CMAKE_SOURCE_DIR}/../pi5-lte-scan pico --data ${DATA} DEPENDS ${PATCH})
set_source_files_properties(data.S PROPERTIES OBJECT_DEPENDS ${DATA} COMPILE_DEFINITIONS "DATA=\"${DATA}\"")
pico_program(lte_scan "finds LTE cells with the Pico W's Wi-Fi chip" main.c logger.c log.c battery.c sleep.c scan.c round.c radio.c sync.c ident.c decode.c upload.c wifi.c roots.S
	../dsp/grant.c ../dsp/fec.c ../dsp/mib.c ../dsp/sib1.c data.S)
target_compile_options(lte_scan PRIVATE $<$<COMPILE_LANGUAGE:C>:-O2 -fwrapv>)
set_source_files_properties(roots.S PROPERTIES OBJECT_DEPENDS ${CMAKE_SOURCE_DIR}/roots.pem COMPILE_DEFINITIONS "ROOTS=\"${CMAKE_SOURCE_DIR}/roots.pem\"")
target_include_directories(lte_scan PRIVATE ${CMAKE_SOURCE_DIR})	# lwipopts.h, mbedtls_config.h
target_link_libraries(lte_scan pico_cyw43_arch_lwip_poll pico_lwip_mbedtls pico_mbedtls hardware_i2c hardware_flash hardware_watchdog hardware_clocks hardware_pll hardware_timer)
# The log has the flash's last megabyte: the program must end before
file(WRITE ${CMAKE_BINARY_DIR}/room.ld "ASSERT(__flash_binary_end <= 0x100ff000, \"the program reaches into the settings before the log\")\n")
target_link_options(lte_scan PRIVATE ${CMAKE_BINARY_DIR}/room.ld)
