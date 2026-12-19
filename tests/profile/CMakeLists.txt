cmake_minimum_required(VERSION 3.13)
include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)
project(profile C CXX ASM)
pico_sdk_init()
add_executable(profile profile.c spin.S)
target_link_libraries(profile pico_stdlib pico_multicore)
# The least debug information that still has the call frame information a debugger unwinds with,
# kept in the linker's own output since strip and objcopy lay out the SDK's empty RAM sections wrongly.
target_compile_options(profile PRIVATE -g1)
pico_enable_stdio_usb(profile 0)
pico_enable_stdio_uart(profile 1)
pico_add_extra_outputs(profile)
