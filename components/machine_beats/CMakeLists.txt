file(GLOB SRC_FILES *.c x0x/*.c)

idf_component_register(SRCS ${SRC_FILES}
        INCLUDE_DIRS "./include"
        REQUIRES vfs util json drivers machine audio menu fxrack
        LDFRAGMENTS linker.lf)

target_include_directories(${COMPONENT_LIB} PRIVATE ../ui/include ../menu/include x0x x0x/gen)
# the vendored engine is built as upstream ships it: speed over size, and its
# own warnings are upstream's business
set_source_files_properties(x0x/drum909.c PROPERTIES COMPILE_FLAGS "-O3 -Wno-error")
# the 808 at -O2: its render has to fit in IRAM (linker.lf), and -O3 makes it 19.5 KB
set_source_files_properties(x0x/drum808.c PROPERTIES COMPILE_FLAGS "-Os -Wno-error")
