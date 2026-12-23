add_executable(rtc_tests rtc_test.cpp rtc_negotiation_test.cpp audio_buffer_test.cpp rtc_sctp_test.cpp)
target_link_libraries(rtc_tests PRIVATE meili_rtc GTest::gtest_main LibDataChannel::LibDataChannel)
target_include_directories(rtc_tests PRIVATE ../../src/rtc)
option(MEILI_TEST_TURN "Run the loopback TURN server tests with libjuice" OFF)
if(MEILI_TEST_TURN)
  find_path(JUICE_INCLUDE_DIR juice/juice.h REQUIRED)
  find_library(JUICE_LIBRARY NAMES juice REQUIRED)
  target_sources(rtc_tests PRIVATE rtc_turn_test.cpp)
  target_include_directories(rtc_tests PRIVATE "${JUICE_INCLUDE_DIR}")
  target_compile_definitions(rtc_tests PRIVATE JUICE_STATIC)
  target_link_libraries(rtc_tests PRIVATE "${JUICE_LIBRARY}")
  if(WIN32)
    target_link_libraries(rtc_tests PRIVATE bcrypt)
  endif()
endif()
if(WIN32)
  target_link_libraries(rtc_tests PRIVATE ws2_32)
endif()
option(MEILI_TEST_PION "Verify UDP to TCP restart with LiveKit's Pion forks" OFF)
set(MEILI_LIVEKIT_SOURCE "" CACHE PATH "Optional LiveKit Server source tree for PCTransport interop")
if(MEILI_TEST_PION OR MEILI_LIVEKIT_SOURCE)
  find_program(GO_EXECUTABLE go REQUIRED)
  add_executable(rtc_pion_caller pion_caller.cpp)
  target_link_libraries(rtc_pion_caller PRIVATE meili_rtc)
  add_dependencies(l2_tests rtc_pion_caller)
endif()
if(MEILI_TEST_PION)
  add_test(NAME rtc_pion.switch_udp_to_tcp
    COMMAND "${CMAKE_COMMAND}" -E env "MEILI_RTC_CALLER=$<TARGET_FILE:rtc_pion_caller>"
            "${GO_EXECUTABLE}" test -mod=readonly -count=1 -timeout=30s .
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/pion")
  set_tests_properties(rtc_pion.switch_udp_to_tcp PROPERTIES TIMEOUT 180)
endif()
if(MEILI_LIVEKIT_SOURCE)
  if(NOT EXISTS "${MEILI_LIVEKIT_SOURCE}/pkg/rtc/transport.go" OR NOT EXISTS "${MEILI_LIVEKIT_SOURCE}/go.mod")
    message(FATAL_ERROR "MEILI_LIVEKIT_SOURCE must point at a LiveKit Server module")
  endif()
  # Go requires named test files in one directory. Compile against the server's
  # own go.mod and replacements, without writing into its source tree.
  configure_file(pion/peer_test.go livekit/peer_test.go COPYONLY)
  configure_file(livekit/transport_test.go livekit/transport_test.go COPYONLY)
  add_test(NAME rtc_livekit.switch_udp_to_tcp
    COMMAND "${CMAKE_COMMAND}" -E env "MEILI_RTC_CALLER=$<TARGET_FILE:rtc_pion_caller>"
            "${GO_EXECUTABLE}" test -mod=readonly -count=1 -timeout=30s
            "${CMAKE_CURRENT_BINARY_DIR}/livekit/peer_test.go"
            "${CMAKE_CURRENT_BINARY_DIR}/livekit/transport_test.go"
    WORKING_DIRECTORY "${MEILI_LIVEKIT_SOURCE}")
  set_tests_properties(rtc_livekit.switch_udp_to_tcp PROPERTIES TIMEOUT 900 FAIL_REGULAR_EXPRESSION "no tests to run")
endif()
include(GoogleTest)
gtest_discover_tests(rtc_tests DISCOVERY_MODE PRE_TEST PROPERTIES TIMEOUT 30)
add_dependencies(l2_tests rtc_tests)

add_executable(rtc_data_benchmark data_benchmark.cpp)
target_link_libraries(rtc_data_benchmark PRIVATE meili_rtc Threads::Threads)
add_dependencies(l2_tests rtc_data_benchmark)
add_test(NAME rtc_load.concurrent_echo COMMAND rtc_data_benchmark 4 128 128 8)
set_tests_properties(rtc_load.concurrent_echo PROPERTIES TIMEOUT 30)
