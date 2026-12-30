set(DF_COOP_TESTS
    test_protocol
    test_session_8p
    test_interpolation
    test_coop_manager
    test_sdk_and_scanner
    test_maps
    test_characters)

foreach(test_target ${DF_COOP_TESTS})
    add_executable(${test_target} ${test_target}.cpp)
    target_link_libraries(${test_target} PRIVATE df_coop_core ws2_32)
    df_binary(${test_target})
    add_test(NAME ${test_target} COMMAND ${test_target})
    set_tests_properties(${test_target} PROPERTIES TIMEOUT 300)
endforeach()
