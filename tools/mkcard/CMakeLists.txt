# The card image code and FatFs, shared by picocalc-sim-mkcard and the window's SD card files.
add_library(picocalc_sim_cardimg STATIC
    cardimg.c
    walk.c
    fatfs/ff.c
    fatfs/ffunicode.c)
# This directory comes first so ff.c picks up the local ffconf.h.
target_include_directories(picocalc_sim_cardimg PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/fatfs)
set_source_files_properties(fatfs/ff.c fatfs/ffunicode.c PROPERTIES COMPILE_OPTIONS "-w")

add_executable(picocalc-sim-mkcard mkcard.c)
target_link_libraries(picocalc-sim-mkcard PRIVATE picocalc_sim_cardimg)

add_executable(picocalc-sim-cardimg-test cardimg-test.c)
target_link_libraries(picocalc-sim-cardimg-test PRIVATE picocalc_sim_cardimg)
