# In-process Xiaozhi core for the DeskBot LVGL 9 application.
# Display is intentionally excluded: the native LVGL page consumes DisplayModel
# snapshots through src/port/xiaozhi_native_bridge.h.

set(ZHIBOT_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." CACHE INTERNAL "ZhiBot source root")
set(ZHIBOT_SRC "${ZHIBOT_ROOT}/src")
set(ZHIBOT_THIRD "${ZHIBOT_ROOT}/third_party")

find_package(Threads REQUIRED)
find_package(ALSA REQUIRED)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_FRAMEWORK OFF CACHE BOOL "" FORCE)
set(OPUS_CUSTOM_MODES OFF CACHE BOOL "" FORCE)
set(OPUS_ENABLE_FLOAT_API ON CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
add_subdirectory("${ZHIBOT_THIRD}/opus" "${CMAKE_BINARY_DIR}/zhibot_opus" EXCLUDE_FROM_ALL)

file(GLOB ZHIBOT_MBEDTLS_SOURCES "${ZHIBOT_THIRD}/mbedtls/library/*.c")

set(ZHIBOT_CORE_SOURCES
    "${ZHIBOT_SRC}/agent/agent_app.cc"
    "${ZHIBOT_SRC}/agent/audio_gain.cc"
    "${ZHIBOT_SRC}/agent/xiaozhi_protocol.cc"
    "${ZHIBOT_SRC}/agent/xiaozhi_backend.cc"
    "${ZHIBOT_SRC}/agent/ws_client.cc"
    "${ZHIBOT_SRC}/agent/audio_codec.cc"
    "${ZHIBOT_SRC}/agent/voice_activity.cc"
    "${ZHIBOT_SRC}/agent/wake_word.cc"
    "${ZHIBOT_SRC}/agent/external_wake_word.cc"
    "${ZHIBOT_SRC}/agent/vad_wake_word.cc"
    "${ZHIBOT_SRC}/display/display_model.cc"
    "${ZHIBOT_SRC}/display/ui_history.cc"
    "${ZHIBOT_SRC}/hal/hal_audio.cc"
    "${ZHIBOT_SRC}/hal/hal_audio_alsa.cc"
    "${ZHIBOT_SRC}/hal/hal_log.cc"
    "${ZHIBOT_SRC}/hal/hal_net.cc"
    "${ZHIBOT_SRC}/hal/hal_system.cc"
    "${ZHIBOT_SRC}/hal/hal_gpio_led.cc"
    "${ZHIBOT_SRC}/hal/hal_motor.cc"
    "${ZHIBOT_SRC}/hal/hal_servo.cc"
    "${ZHIBOT_SRC}/hal/hal_nod_servo.cc"
    "${ZHIBOT_SRC}/hal/hal_camera.cc"
    "${ZHIBOT_SRC}/hal/rga_accel.cc"
    "${ZHIBOT_SRC}/mcp/mcp_server.cc"
    "${ZHIBOT_SRC}/net/ca_bundle.cc"
    "${ZHIBOT_SRC}/ota/http_client.cc"
    "${ZHIBOT_SRC}/ota/ota_client.cc"
    "${ZHIBOT_SRC}/port/xiaozhi_native_bridge.cc"
    "${ZHIBOT_THIRD}/cJSON/cJSON.c"
    ${ZHIBOT_MBEDTLS_SOURCES}
)

set(ZHIBOT_CA_BUNDLE "${ZHIBOT_ROOT}/assets/certs/ca-certificates.crt")
set(ZHIBOT_CA_BUNDLE_C "${CMAKE_BINARY_DIR}/generated/zhibot_ca_bundle.c")
add_custom_command(
    OUTPUT "${ZHIBOT_CA_BUNDLE_C}"
    COMMAND "${Python3_EXECUTABLE}" "${ZHIBOT_ROOT}/tools/embed_binary_c.py"
            --input "${ZHIBOT_CA_BUNDLE}"
            --output "${ZHIBOT_CA_BUNDLE_C}"
            --symbol zhi_eye_ca_bundle
    DEPENDS "${ZHIBOT_CA_BUNDLE}" "${ZHIBOT_ROOT}/tools/embed_binary_c.py"
    COMMENT "Embedding ZhiBot CA certificate bundle"
    VERBATIM
)

add_library(zhibot_core STATIC ${ZHIBOT_CORE_SOURCES} "${ZHIBOT_CA_BUNDLE_C}")
target_include_directories(zhibot_core
    PUBLIC
        "${ZHIBOT_SRC}"
        "${ZHIBOT_SRC}/port"
    PRIVATE
        "${ZHIBOT_THIRD}/cJSON"
        "${ZHIBOT_THIRD}/mbedtls/include"
        "${ZHIBOT_THIRD}/opus/include"
)
target_compile_definitions(zhibot_core PRIVATE ZHI_EYE_ENABLE_RGA=0 ZHI_EYE_CA_BUNDLE_HAS_SIZE=1)
target_compile_options(zhibot_core PRIVATE -fexceptions)
target_link_libraries(zhibot_core PUBLIC
    opus
    ALSA::ALSA
    Threads::Threads
    ${CMAKE_DL_LIBS}
    m
)

# gui_app is added after this file; make the bridge header visible there.
include_directories("${ZHIBOT_SRC}/port")
