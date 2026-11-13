# The config walker is generated from config/config_schema.json. Every section
# there $refs the schema owned by the component that consumes it, resolved by
# component name -- so the reference does not depend on where those components
# live.
#
# The guard is mandatory: ESP-IDF re-runs this file in `cmake -P` script mode to
# collect requirements, and js2c_generate_sections() does not exist in that pass.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    js2c_generate_sections("${CMAKE_CURRENT_LIST_DIR}/../config/config_schema.json"
                           BASENAME app_config OUT_C GEN_C)
    get_filename_component(GEN_DIR "${GEN_C}" DIRECTORY)

    # User-visible text lives on the `res` partition, not in the image. This
    # writes the ids C refers to strings by under BUILD_DIR, and the .sr blobs
    # into fs/str/, which is where littlefs_create_partition_image() in the root
    # CMakeLists.txt will find them when it packs fs/ -- so the strings a build
    # produces and the firmware that reads them always ship together.
    strres_generate("${CMAKE_CURRENT_LIST_DIR}/../strings"
                    IMAGE_DIR "${CMAKE_CURRENT_LIST_DIR}/../fs/str"
                    OUT_C STRRES_C OUT_INCLUDE_DIR STRRES_DIR)
endif()

# No REQUIRES, deliberately: project.cmake grants main an implicit dependency on
# every component in the build only while REQUIRES and PRIV_REQUIRES are both
# unset. Naming one component here would silently strip the rest.

#
# The subdirectories under main/ are plain source folders, NOT ESP-IDF
# components: IDF only auto-discovers components under components/ or
# EXTRA_COMPONENT_DIRS, so an idf_component_register() in main/gpio/ would be
# silently ignored and those files never compiled. A new file must be added to
# SRCS below or it does not get built, silently.
#
idf_component_register(
    SRCS         "main.c"
                 "app_bringup.c"
                 "config_reader.c"
                 "app_console.c"
                 "app_http.c"
                 "app_status.c"
                 "audio/audio.c"
                 "audio/i2s_bus.c"
                 "audio/tone.c"
                 "audio/capture.c"
                 "audio/codec_es8311.c"
                 "audio/codec_nau8822.c"
                 "audio/codec_ns4168.c"
                 "audio/codec_sph0645.c"
                 "audio/pcm_stats.c"
                 "audio/audio_bench.c"
                 "audio/usb_stream.c"
                 "audio/net_stream.c"
                 "audio/stream_common.c"
                 "board/board.c"
                 "display/display.c"
                 "display/panel_st7789.c"
                 "gpio/gpio.c"
                 "gpio/pwm.c"
                 "i2c/i2c.c"
                 "i2c/i2c_parts.c"
                 "i2c/aw9523b_cmd.c"
                 "i2c/ina219_cmd.c"
                 "i2c/ina226_cmd.c"
                 "i2c/ina237_cmd.c"
                 "i2c/lm75bdp_cmd.c"
                 "i2c/nau7802_cmd.c"
                 "i2c/pi4ioe5v6408_cmd.c"
                 "i2c/rx8130ce_cmd.c"
                 "i2c/sht4x_cmd.c"
                 "led/led.c"
                 "led/led_drv.c"
                 "loadcell/hx711_cmd.c"
                 "sd/sd.c"
                 "spi/spi.c"
                 "sys/sys_hw.c"
                 "touch/touch.c"
                 "uart/uart.c"
                 "wifi/wifi.c"
                 "wifi/wifi_test.c"
                 "${GEN_C}"
                 "${STRRES_C}"
    INCLUDE_DIRS "."
                 "audio"
                 "board"
                 "display"
                 "gpio"
                 "i2c"
                 "led"
                 "loadcell"
                 "sd"
                 "spi"
                 "sys"
                 "touch"
                 "uart"
                 "wifi"
                 "${GEN_DIR}"
                 "${STRRES_DIR}")

target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)

# LOG_ERROR must be in scope before js2c_builtins.h inside the generated unit
# only, so hand-written sources keep their own error handling.
set_source_files_properties("${GEN_C}" TARGET_DIRECTORY ${COMPONENT_LIB}
    PROPERTIES COMPILE_OPTIONS "-include;js2c_error_capture.h")

# The capture statistics run over every received sample. At the project's -Og
# they cannot keep up with a 300 kHz stream and the receiver overruns, which
# shows as a noise floor 20 dB too high. The decimator itself is the
# pdm_decimator component, which builds itself -O2.
set_source_files_properties("audio/pcm_stats.c" "audio/audio_bench.c" "audio/capture.c" TARGET_DIRECTORY ${COMPONENT_LIB}
    PROPERTIES COMPILE_OPTIONS "-O2;-Wno-maybe-uninitialized")
