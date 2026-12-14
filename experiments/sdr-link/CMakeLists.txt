# SPDX-License-Identifier: GPL-3.0-or-later
# Test executables only. Keep the sample injection and linker wrappers
# out of the daemon and the native drivers.
add_executable(fart-rx-load rx_load.c)
target_include_directories(fart-rx-load PRIVATE
  ${PROJECT_SOURCE_DIR}/platform ${PROJECT_SOURCE_DIR}/src/mac)
if(FART_PLATFORM_B210)
  target_include_directories(fart-rx-load PRIVATE ${UHD_INCLUDE_DIR})
endif()
target_compile_definitions(fart-rx-load PRIVATE
  HAVE_B210=$<BOOL:${FART_PLATFORM_B210}>
  HAVE_BLADERF=$<BOOL:${FART_PLATFORM_BLADERF}>)
target_link_libraries(fart-rx-load PRIVATE fart_daemon)

add_executable(fart-ack-station ${PROJECT_SOURCE_DIR}/src/daemon/main.c ack_capture.c)
target_compile_definitions(fart-ack-station PRIVATE FART_VERSION="${FART_VERSION}")
target_link_libraries(fart-ack-station PRIVATE fart_daemon)
target_link_options(fart-ack-station PRIVATE "LINKER:--wrap=fart_radio_send_burst")
add_executable(test_ack_queue test_ack_queue.c)
add_dependencies(fart-rx-load fartd fart-ack-station test_ack_queue)

add_test(NAME radio_rx_load COMMAND fart-rx-load --self-test)
add_test(NAME radio_rx_ack_queue COMMAND test_ack_queue)
add_test(NAME radio_rx_ack COMMAND ${Python3_EXECUTABLE} -B
  ${CMAKE_CURRENT_SOURCE_DIR}/qualify_ack.py
  $<TARGET_FILE:fart-rx-load> $<TARGET_FILE:fartd> offline)
add_test(NAME radio_rx_timed_ack COMMAND ${Python3_EXECUTABLE} -B
  ${CMAKE_CURRENT_SOURCE_DIR}/qualify_ack.py
  $<TARGET_FILE:fart-rx-load> $<TARGET_FILE:fart-ack-station> offline --timed)
set_tests_properties(radio_rx_load radio_rx_ack radio_rx_ack_queue
  radio_rx_timed_ack PROPERTIES TIMEOUT 15)

if(FART_PLATFORM_B210 AND FART_PLATFORM_BLADERF)
  add_executable(fart-sdr-station ${PROJECT_SOURCE_DIR}/src/daemon/main.c virtual_device.c)
  target_compile_definitions(fart-sdr-station PRIVATE FART_VERSION="offline-sdr-test")
  target_include_directories(fart-sdr-station PRIVATE ${PROJECT_SOURCE_DIR}/platform)
  target_link_libraries(fart-sdr-station PRIVATE fart_daemon)
  target_link_options(fart-sdr-station PRIVATE "LINKER:--wrap=fart_radio_send"
    "LINKER:--wrap=fart_radio_close")
  add_dependencies(fart-sdr-station fart-channeld)
  add_test(NAME radio_sdr_interop COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/interop.py ${PROJECT_BINARY_DIR})
  set_tests_properties(radio_sdr_interop PROPERTIES TIMEOUT 180)
endif()
