set(APP_NN_MODEL_DATA_C ${CMAKE_CURRENT_BINARY_DIR}/app_nn_model_data.c)
add_custom_command(
    OUTPUT ${APP_NN_MODEL_DATA_C}
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/gen_model_data.py
            ${APP_NN_MODEL_FILE} ${APP_NN_MODEL_DATA_C}
            --symbol cofilite_model_tflite
    DEPENDS ${APP_NN_MODEL_FILE} ${CMAKE_SOURCE_DIR}/tools/gen_model_data.py
    COMMENT "Generating model data from ${APP_NN_MODEL_FILE}"
    VERBATIM
)

add_library(App STATIC
    app_main.c
    app_event.c
    app_alc.c
    app_alc_probe.c
    app_housekeeping.c
    app_protect.c
    app_ptt.c
    app_radio.c
    app_mic_pre.c
    app_radio_state.c
    app_radio_rfpath.c
    app_atu.c
    app_periph.c
    app_power.c
    app_nvram.c
    app_pa_temp_comp.c
    app_telemetry.c
    app_tx_monitor.c
    app_hostcmd.c
    app_hostlink.c
    app_hostlink_ext.c
    app_cobs.c
    app_stream.c
    app_scheduler.c
    app_fpga.c
    ${APP_NN_MODEL_DATA_C}
)

if(APP_CONSOLE_ENABLE)
    target_sources(App PRIVATE
        app_console.c
        app_prof.c
        app_cal_bias.c
        app_cal_alc.c
        app_cal_comp.c
        app_cal_tandem.c
    )
    if(APP_IMD_ENABLE)
        target_sources(App PRIVATE app_cal_imd.c)
    endif()
endif()

target_include_directories(App PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)

target_link_libraries(App PUBLIC
    Devices
    Platform
    Tflm
)

option(APP_ALC_PROBE "Enable the ALC/TX diagnostic logging probe" OFF)
if(APP_ALC_PROBE)
    target_compile_definitions(App PRIVATE APP_ALC_PROBE=1)
endif()

add_subdirectory(SDR)
