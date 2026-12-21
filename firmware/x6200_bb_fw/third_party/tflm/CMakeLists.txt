add_library(Tflm STATIC)

file(GLOB_RECURSE TFLM_CPP_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tensorflow/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/signal/*.cc"
)
file(GLOB_RECURSE TFLM_C_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/cmsis_nn/Source/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/kissfft/*.c"
)

target_sources(Tflm PRIVATE
    ${TFLM_CPP_SOURCES}
    ${TFLM_C_SOURCES}
)

target_include_directories(Tflm SYSTEM PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/flatbuffers/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cmsis_nn/Include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/kissfft
)

target_compile_definitions(Tflm PRIVATE PROJECT_GENERATION CMSIS_NN)

target_compile_options(Tflm PRIVATE
    -ffunction-sections
    -fdata-sections
    -fno-threadsafe-statics
    -Wno-unused-parameter
)

set_target_properties(Tflm PROPERTIES LINKER_LANGUAGE CXX)
