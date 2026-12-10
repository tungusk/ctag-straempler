file(GLOB SRC_FILES *.c x0x/*.c)

idf_component_register(SRCS ${SRC_FILES}
        INCLUDE_DIRS "./include"
        REQUIRES vfs util json drivers machine audio menu fxrack machine_beats machine_acid)

target_include_directories(${COMPONENT_LIB} PRIVATE ../ui/include ../menu/include
        ../machine_beats ../machine_beats/x0x ../machine_beats/x0x/gen ../machine_acid ../machine_acid/x0x x0x)
set_source_files_properties(x0x/master.c PROPERTIES COMPILE_FLAGS "-O3 -Wno-error")
# (fastmath.h / x0x_param.h: the one copy in machine_beats/x0x)
