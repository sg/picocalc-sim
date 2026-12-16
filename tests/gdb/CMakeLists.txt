cmake_minimum_required(VERSION 3.13)
include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)
project(gdb C CXX ASM)
pico_sdk_init()
add_executable(gdb gdb.c)
target_link_libraries(gdb pico_stdlib)
# Symbols without debug information keep the committed files small; the linker leaves it out, as
# strip lays out the SDK's empty RAM sections wrongly.
target_link_options(gdb PRIVATE -Wl,-S)
pico_enable_stdio_usb(gdb 0)
pico_enable_stdio_uart(gdb 1)
pico_add_extra_outputs(gdb)
