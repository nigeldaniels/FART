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
endif()

option(FART_PLATFORM_B210 "Build the native UHD B210 backends" OFF)
if(FART_PLATFORM_B210)
  add_subdirectory(b210)
endif()

if(FART_PLATFORM_BLADERF OR FART_PLATFORM_B210)
  target_sources(fart_daemon PRIVATE rx_queue.c sdr/stream.c)
  if(BUILD_TESTING)
    add_executable(test_sdr_stream sdr/test_stream.c)
    target_link_libraries(test_sdr_stream PRIVATE fart_daemon)
    add_test(NAME radio_sdr_stream COMMAND test_sdr_stream)
    set_tests_properties(radio_sdr_stream PROPERTIES TIMEOUT 30)
  endif()
endif()
