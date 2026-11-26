add_executable(oss4_selftest oss4_selftest.c)
target_include_directories(oss4_selftest PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(oss4_selftest PRIVATE m)

# ALSA config that routes everything to the "null" plugin so no hardware is needed
configure_file(asoundrc.in ${CMAKE_CURRENT_BINARY_DIR}/asoundrc @ONLY)

add_test(NAME oss4_selftest
  COMMAND ${CMAKE_COMMAND} -E env
    ALSA_CONFIG_PATH=${CMAKE_CURRENT_BINARY_DIR}/asoundrc
    AOSS4_NO_HW=1
    LD_PRELOAD=$<TARGET_FILE:aoss4>
    $<TARGET_FILE:oss4_selftest>)

add_test(NAME aoss4_enum
  COMMAND ${CMAKE_COMMAND} -E env
    ALSA_CONFIG_PATH=${CMAKE_CURRENT_BINARY_DIR}/asoundrc
    AOSS4_NO_HW=1
    LD_PRELOAD=$<TARGET_FILE:aoss4>
    $<TARGET_FILE:aoss4-enum> -v)
