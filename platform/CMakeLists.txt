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
    foreach(board b210 bladerf)
      string(TOUPPER ${board} board_id)
      if(FART_PLATFORM_${board_id})
        set(ini ${CMAKE_CURRENT_SOURCE_DIR}/${board}/configs/fartd.ini)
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
  endif()
endif()
