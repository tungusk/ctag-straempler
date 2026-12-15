file(GLOB SRC_FILES
        ESP32_TFT_library/components/tft/*.c
        ESP32_TFT_library/components/spidriver/*.c
        )

idf_component_register(SRCS ${SRC_FILES}
        INCLUDE_DIRS ESP32_TFT_library/components/tft ESP32_TFT_library/components/spidriver
        REQUIRES )

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-function -Wno-unused-but-set-variable -Wno-unused-variable)


# the library's IRAM_ATTRs off: see tft_noiram.h
target_compile_options(${COMPONENT_LIB} PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/tft_noiram.h)
