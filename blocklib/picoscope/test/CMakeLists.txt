# for manual usage, not run by ctest
function(add_ut_test_tool TEST_NAME)
  add_executable(${TEST_NAME} ${TEST_NAME}.cc)
  target_include_directories(${TEST_NAME} PRIVATE ${CMAKE_BINARY_DIR}/include ${CMAKE_CURRENT_BINARY_DIR}
                                                  ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(
    ${TEST_NAME}
    PRIVATE gnuradio4::gnuradio-core
            gnuradio4::gr-testing
            gnuradio4::gr-basic
            fair-picoscope
            ut
            gnuradio4::gnuradio-blocklib-core
            gnuradio4::GrBasicBlocksShared)
endfunction()

function(add_ut_test TEST_NAME)
  add_ut_test_tool(${TEST_NAME})
  add_test(NAME ${TEST_NAME} COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} ${CMAKE_CURRENT_BINARY_DIR}/${TEST_NAME})
endfunction()

# a test of attached hardware: it skips itself without the device; with one, these run one at a time (a PicoScope serves
# one process), and a driver call that never returns fails the test after TIMEOUT_S, not the run
function(add_ut_device_test TEST_NAME TIMEOUT_S)
  add_ut_test(${TEST_NAME})
  set_tests_properties(
    ${TEST_NAME}
    PROPERTIES RESOURCE_LOCK
               picoscope
               TIMEOUT
               ${TIMEOUT_S})
endfunction()

add_ut_device_test(qa_Picoscope 900)
set_tests_properties(qa_Picoscope PROPERTIES ENVIRONMENT QA_PICOSCOPE_RUN_ALL=1) # no prompt nobody sees
add_ut_device_test(qa_PicoscopeAPI 600)
add_ut_test_tool(qa_PicoscopePerformanceMonitor)
add_ut_test(qa_TimingMatcher)
add_ut_test(qa_PicoscopeFunctions)
add_ut_device_test(qa_PicoscopeDriverContract 300)
add_ut_test(qa_SimulatedPicoscope)
add_ut_test(qa_PicoscopeSignalGenerator)

if(NOT EMSCRIPTEN AND NOT CLANG)
  add_ut_device_test(qa_PicoscopeTiming 1200) # a family's scenarios skip themselves without its PicoScope or a timing
                                              # receiver
  target_link_libraries(qa_PicoscopeTiming PRIVATE timing)
endif()
