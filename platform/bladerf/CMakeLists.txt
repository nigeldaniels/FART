find_path(BLADERF_INCLUDE_DIR libbladeRF.h)
find_library(BLADERF_LIBRARY NAMES bladeRF)
if(NOT BLADERF_INCLUDE_DIR OR NOT BLADERF_LIBRARY)
  message(FATAL_ERROR "Set BLADERF_INCLUDE_DIR and BLADERF_LIBRARY for libbladeRF 2.6.0")
endif()

set(rx_includes ${BLADERF_INCLUDE_DIR} ${PROJECT_SOURCE_DIR}/src/radio)
fart_radio_backend(fd_backend_bladerf_rx backend_rx.c device.c rx.c)
target_include_directories(fart_daemon PRIVATE ${rx_includes})
target_link_libraries(fart_daemon PRIVATE ${BLADERF_LIBRARY} Threads::Threads)

if(BUILD_TESTING)
  # Isolate the native adapter from USB, including its transmit entry points.
  add_executable(test_bladerf_duplex test_duplex.c duplex.c
    ${PROJECT_SOURCE_DIR}/src/daemon/log.c)
  target_include_directories(test_bladerf_duplex PRIVATE
    ${rx_includes} ${PROJECT_SOURCE_DIR}/src/daemon ${PROJECT_SOURCE_DIR}/include)
  target_link_libraries(test_bladerf_duplex PRIVATE m)
  add_test(NAME radio_bladerf_duplex COMMAND test_bladerf_duplex)
  set_tests_properties(radio_bladerf_duplex PROPERTIES TIMEOUT 10)

  # Resolve the native calls against test_rx.c only. No board is needed.
  add_executable(test_bladerf_rx test_rx.c device.c rx.c ../rx_queue.c
    ${PROJECT_SOURCE_DIR}/src/daemon/log.c)
  target_include_directories(test_bladerf_rx PRIVATE
    ${rx_includes} ${PROJECT_SOURCE_DIR}/src/daemon)
  target_link_libraries(test_bladerf_rx PRIVATE fart_radio fart_phy fart_dsp Threads::Threads m)
  add_test(NAME radio_bladerf_rx COMMAND test_bladerf_rx)
  set_tests_properties(radio_bladerf_rx PROPERTIES TIMEOUT 10)

  set(ini ${PROJECT_SOURCE_DIR}/experiments/sdr-link/bladerf-rx.ini)
  add_executable(test_bladerf_control test_control.c)
  target_link_libraries(test_bladerf_control PRIVATE fart_daemon)
  add_test(NAME bladerf_control COMMAND test_bladerf_control ${ini})
  add_test(NAME bladerf_config COMMAND fartd --check-config -c ${ini})
  add_test(NAME bladerf_profile_override COMMAND fartd --check-config -c ${ini}
    -o radio.radio_rate=500000 -o profile8.radio_rate=1000000)
  foreach(setting safety.tx_enable=yes phy.profile=7 radio.radio_rate=500000
          profile8.block_len=128 profile8.radio_rate=500000 radio.center_hz=0
          net.tun=yes radio.ctl_cmd=unused radio.rx_sleep=yes test.traffic=2,1,64)
    string(MAKE_C_IDENTIFIER "bladerf_reject_${setting}" name)
    add_test(NAME ${name} COMMAND fartd --check-config -c ${ini} -o ${setting})
    set_tests_properties(${name} PROPERTIES WILL_FAIL TRUE)
  endforeach()
endif()
