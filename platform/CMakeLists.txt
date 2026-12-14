# Board support: one directory per board (see README.md). Each platform
# has an option FART_PLATFORM_<BOARD>, ON by default: every part of it
# that can be built on this host is built, as the core is. A part that
# needs a library of the board (for example liblinht-ctrl) is skipped
# when the library is missing.
foreach(board linht rpi-sx1255 generic)
  string(MAKE_C_IDENTIFIER ${board} _board)
  string(TOUPPER ${_board} _board)
  option(FART_PLATFORM_${_board} "Build platform/${board}" ON)
  if(FART_PLATFORM_${_board})
    add_subdirectory(${board})
  endif()
endforeach()

# Experimental, requires a matched native library and header.
option(FART_PLATFORM_BLADERF "Build the native bladeRF backends" OFF)
if(FART_PLATFORM_BLADERF)
  add_subdirectory(bladerf)
  fart_radio_backend(fd_backend_bladerf bladerf/duplex.c)
endif()

option(FART_PLATFORM_B210 "Build the native UHD B210 backends" OFF)
if(FART_PLATFORM_B210)
  add_subdirectory(b210)
  fart_radio_backend(fd_backend_b210 b210/duplex.c)
endif()

if(FART_PLATFORM_BLADERF OR FART_PLATFORM_B210)
  target_sources(fart_daemon PRIVATE rx_queue.c sdr/stream.c sdr/backend.c)
  target_compile_definitions(fart_daemon PRIVATE
    HAVE_B210=$<BOOL:${FART_PLATFORM_B210}>
    HAVE_BLADERF=$<BOOL:${FART_PLATFORM_BLADERF}>)
  if(BUILD_TESTING)
    add_executable(test_sdr_stream sdr/test_stream.c)
    target_link_libraries(test_sdr_stream PRIVATE fart_daemon)
    add_test(NAME radio_sdr_stream COMMAND test_sdr_stream)
    set_tests_properties(radio_sdr_stream PROPERTIES TIMEOUT 30)
    if(FART_PLATFORM_B210 AND FART_PLATFORM_BLADERF)
      set(test_dir ${PROJECT_SOURCE_DIR}/experiments/sdr-link)
      add_executable(fart-sdr-station ${PROJECT_SOURCE_DIR}/src/daemon/main.c
        ${test_dir}/virtual_device.c)
      target_compile_definitions(fart-sdr-station PRIVATE FART_VERSION="offline-sdr-test")
      target_include_directories(fart-sdr-station PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
      target_link_libraries(fart-sdr-station PRIVATE fart_daemon)
      target_link_options(fart-sdr-station PRIVATE "LINKER:--wrap=fart_radio_send"
        "LINKER:--wrap=fart_radio_close")
      add_test(NAME radio_sdr_interop COMMAND ${Python3_EXECUTABLE} -B
        ${test_dir}/interop.py ${CMAKE_BINARY_DIR})
      set_tests_properties(radio_sdr_interop PROPERTIES TIMEOUT 180)
    endif()
    foreach(board b210 bladerf)
      string(TOUPPER ${board} board_id)
      if(FART_PLATFORM_${board_id})
        set(ini ${PROJECT_SOURCE_DIR}/experiments/sdr-link/${board}.ini)
        foreach(profile RANGE 1 13)
          add_test(NAME sdr_${board}_profile_${profile}
            COMMAND fartd --check-config -c ${ini} -o phy.profile=${profile})
        endforeach()
        foreach(setting safety.tx_enable=yes radio.tx_device=arm radio.tx_device=garbage
                phy.profile=14 radio.radio_rate=62500 profile1.block_len=256
                radio.rx_device=AB,addr=x radio.tx_key_lead_us=50000)
          string(MAKE_C_IDENTIFIER "sdr_${board}_reject_${setting}" test_id)
          add_test(NAME ${test_id} COMMAND fartd --check-config -c ${ini} -o ${setting})
          set_tests_properties(${test_id} PROPERTIES WILL_FAIL TRUE)
        endforeach()
      endif()
    endforeach()
    # Digital injection is confined to this separate receiver experiment.
    add_executable(fart-rx-load ${PROJECT_SOURCE_DIR}/experiments/sdr-link/rx_load.c)
    target_include_directories(fart-rx-load PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
      ${PROJECT_SOURCE_DIR}/src/mac)
    target_compile_definitions(fart-rx-load PRIVATE
      HAVE_B210=$<BOOL:${FART_PLATFORM_B210}>
      HAVE_BLADERF=$<BOOL:${FART_PLATFORM_BLADERF}>)
    target_link_libraries(fart-rx-load PRIVATE fart_daemon)
    add_test(NAME radio_rx_load COMMAND fart-rx-load --self-test)
    add_dependencies(fart-rx-load fartd)
    add_test(NAME radio_rx_ack COMMAND ${Python3_EXECUTABLE} -B
      ${PROJECT_SOURCE_DIR}/experiments/sdr-link/qualify_ack.py
      $<TARGET_FILE:fart-rx-load> $<TARGET_FILE:fartd> offline)

    # Instrument only this test station. The installed fartd and radio
    # libraries keep their normal send_burst dispatch.
    set(bench_dir ${PROJECT_SOURCE_DIR}/experiments/sdr-link)
    add_executable(fart-ack-station ${PROJECT_SOURCE_DIR}/src/daemon/main.c
      ${bench_dir}/ack_capture.c)
    target_compile_definitions(fart-ack-station PRIVATE FART_VERSION="${FART_VERSION}")
    target_link_libraries(fart-ack-station PRIVATE fart_daemon)
    target_link_options(fart-ack-station PRIVATE "LINKER:--wrap=fart_radio_send_burst")
    add_executable(test_ack_queue ${bench_dir}/test_ack_queue.c)
    add_dependencies(fart-rx-load fart-ack-station test_ack_queue)
    add_test(NAME radio_rx_ack_queue COMMAND test_ack_queue)
    add_test(NAME radio_rx_timed_ack COMMAND ${Python3_EXECUTABLE} -B
      ${bench_dir}/qualify_ack.py $<TARGET_FILE:fart-rx-load>
      $<TARGET_FILE:fart-ack-station> offline --timed)
    set_tests_properties(radio_rx_load radio_rx_ack radio_rx_ack_queue
      radio_rx_timed_ack PROPERTIES TIMEOUT 15)
  endif()
endif()
