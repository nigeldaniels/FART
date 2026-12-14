find_path(UHD_INCLUDE_DIR uhd.h)
find_library(UHD_LIBRARY NAMES uhd)
if(NOT UHD_INCLUDE_DIR OR NOT UHD_LIBRARY)
  message(FATAL_ERROR "Set UHD_INCLUDE_DIR and UHD_LIBRARY for UHD")
endif()

set(rx_includes ${UHD_INCLUDE_DIR} ${PROJECT_SOURCE_DIR}/src/radio)
fart_radio_backend(fd_backend_b210_rx backend_rx.c device.c)
target_include_directories(fart_daemon PRIVATE ${rx_includes})
target_link_libraries(fart_daemon PRIVATE ${UHD_LIBRARY} Threads::Threads)

if(BUILD_TESTING)
  # Isolate the native adapter from USB, including its transmit entry points.
  add_executable(test_b210_duplex test_duplex.c duplex.c
    ${PROJECT_SOURCE_DIR}/src/daemon/log.c)
  target_include_directories(test_b210_duplex PRIVATE
    ${rx_includes} ${PROJECT_SOURCE_DIR}/src/daemon ${PROJECT_SOURCE_DIR}/include)
  target_link_libraries(test_b210_duplex PRIVATE m)
  add_test(NAME radio_b210_duplex COMMAND test_b210_duplex)
  set_tests_properties(radio_b210_duplex PROPERTIES TIMEOUT 10)

  # Resolve the native calls against test_rx.c only. No board is needed.
  add_executable(test_b210_rx test_rx.c device.c ../rx_queue.c
    ${PROJECT_SOURCE_DIR}/src/daemon/log.c)
  target_include_directories(test_b210_rx PRIVATE
    ${rx_includes} ${PROJECT_SOURCE_DIR}/src/daemon)
  target_link_libraries(test_b210_rx PRIVATE fart_radio fart_phy fart_dsp Threads::Threads m)
  add_test(NAME radio_b210_rx COMMAND test_b210_rx)
  set_tests_properties(radio_b210_rx PROPERTIES TIMEOUT 10)

  set(ini ${PROJECT_SOURCE_DIR}/experiments/sdr-link/b210-rx.ini)
  add_test(NAME b210_config COMMAND fartd --check-config -c ${ini})
  add_test(NAME b210_profile_override COMMAND fartd --check-config -c ${ini}
    -o radio.radio_rate=500000 -o profile8.radio_rate=250000)
  foreach(setting safety.tx_enable=yes phy.profile=7 radio.radio_rate=500000
          profile8.block_len=128 profile8.radio_rate=500000 radio.center_hz=0
          radio.rx_device=A,addr=x radio.tx_device=unused radio.rx_conj=yes
          net.tun=yes radio.ctl_cmd=unused radio.rx_sleep=yes test.traffic=2,1,64)
    string(MAKE_C_IDENTIFIER "b210_reject_${setting}" name)
    add_test(NAME ${name} COMMAND fartd --check-config -c ${ini} -o ${setting})
    set_tests_properties(${name} PROPERTIES WILL_FAIL TRUE)
  endforeach()
endif()
