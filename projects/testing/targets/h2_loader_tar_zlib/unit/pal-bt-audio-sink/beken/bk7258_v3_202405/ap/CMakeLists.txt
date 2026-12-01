include("$ENV{H2_GIZOS_ROOT}/tools/bazel/native/native_component.cmake")
h2_bazel_native_component_sources(H2_COMPONENT_SOURCES ap ap)

armino_component_register(
  SRCS ${H2_COMPONENT_SOURCES}
  PRIV_REQUIRES h2_bk_target_task_policy h2_bk7258_board h2_firmware_lib
                h2_pal_bt_audio_sink h2_pal_core bk_cli)

target_compile_options(${COMPONENT_LIB} PRIVATE -std=c11 -Wall -Wextra -Werror)
