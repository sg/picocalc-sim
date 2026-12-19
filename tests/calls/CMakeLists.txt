cmake_minimum_required(VERSION 3.13)
include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)
project(calls C CXX ASM)
pico_sdk_init()
add_executable(calls calls.c)
target_link_libraries(calls pico_stdlib pico_multicore)
# The least debug information that still has the call frame information a debugger unwinds with,
# kept in the linker's own output since strip and objcopy lay out the SDK's empty RAM sections wrongly.
target_compile_options(calls PRIVATE -g1)
pico_enable_stdio_usb(calls 0)
pico_enable_stdio_uart(calls 1)
pico_add_extra_outputs(calls)
