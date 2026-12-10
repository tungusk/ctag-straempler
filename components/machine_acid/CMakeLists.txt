file(GLOB SRC_FILES *.c x0x/*.c)

idf_component_register(SRCS ${SRC_FILES}
        INCLUDE_DIRS "./include"
        REQUIRES vfs util json drivers machine audio menu
        LDFRAGMENTS linker.lf)

target_include_directories(${COMPONENT_LIB} PRIVATE ../ui/include ../menu/include x0x ../machine_beats/x0x)
set_source_files_properties(x0x/bass303.c x0x/tb3po.c PROPERTIES COMPILE_FLAGS "-O3 -Wno-error")
