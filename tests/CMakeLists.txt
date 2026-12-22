function(karu_instrument_test target)
    if(KARU_SANITIZE AND NOT MSVC)
        target_compile_options(${target} PRIVATE
            -fsanitize=${KARU_SANITIZE}
            -g
            -fno-omit-frame-pointer)
    endif()
endfunction()

function(karu_configure_cpp_test target)
    karu_instrument_test(${target})
    target_compile_definitions(${target} PRIVATE
        $<$<PLATFORM_ID:Windows>:_CRT_SECURE_NO_WARNINGS;NOMINMAX;WIN32_LEAN_AND_MEAN>)
    target_compile_options(${target} PRIVATE
        $<$<CXX_COMPILER_ID:MSVC>:/W4;/utf-8>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic;-Wshadow>
        $<$<AND:$<BOOL:${KARU_WERROR}>,$<CXX_COMPILER_ID:MSVC>>:/WX>
        $<$<AND:$<BOOL:${KARU_WERROR}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-Werror>)
endfunction()

add_executable(karu_tests
    test_main.cpp
    test_support.cpp
    test_uri_config.cpp
    test_s3.cpp
    test_gcs.cpp
    test_azure.cpp
    test_hugging_face.cpp
    test_source.cpp
    test_planner_property.cpp
    test_status_and_paths.cpp
    test_engine.cpp
    test_resolver.cpp)
target_link_libraries(karu_tests PRIVATE karu::karu)
target_include_directories(karu_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
karu_configure_cpp_test(karu_tests)
add_test(NAME karu COMMAND karu_tests)

add_executable(karu_c_api_test test_c_api.c)
set_target_properties(karu_c_api_test PROPERTIES LINKER_LANGUAGE CXX)
target_compile_features(karu_c_api_test PRIVATE c_std_11)
target_link_libraries(karu_c_api_test PRIVATE karu::karu)
karu_instrument_test(karu_c_api_test)
add_test(NAME karu_c_api COMMAND karu_c_api_test)

# The canonical skill documents one release. Keep its portable .agents wrapper, links,
# public documentation versions and configuration option inventories honest without a build step.
add_test(NAME karu_agent_skill
    COMMAND ${CMAKE_COMMAND} -DKARU_SOURCE_DIR=${PROJECT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/agent_skill.cmake)

# The network suites run against loopback servers written in Python.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_executable(karu_oom_test test_oom.cpp)
target_link_libraries(karu_oom_test PRIVATE karu::karu)
karu_configure_cpp_test(karu_oom_test)
add_test(NAME karu_oom
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/http_server.py
            $<TARGET_FILE:karu_oom_test>)

add_executable(karu_http_test
    test_http.cpp
    test_http_credentials.cpp
    test_http_responses.cpp
    http_support.cpp)
target_link_libraries(karu_http_test PRIVATE karu::karu)
karu_configure_cpp_test(karu_http_test)
add_test(NAME karu_http
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/http_server.py
            $<TARGET_FILE:karu_http_test>)

add_executable(karu_tls_test test_tls.cpp test_support.cpp)
target_link_libraries(karu_tls_test PRIVATE karu::karu)
target_include_directories(karu_tls_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
karu_configure_cpp_test(karu_tls_test)
add_test(NAME karu_tls
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tls_server.py
            $<TARGET_FILE:karu_tls_test>)

# Credential discovery is driven entirely by loopback fixtures and files in
# a temporary tree, so it never reads the developer's real profiles.
add_executable(karu_credentials_test
    test_credentials_main.cpp
    test_support.cpp
    credential_support.cpp
    test_credentials_helpers.cpp
    test_credentials_aws.cpp
    test_credentials_gcs.cpp
    test_credentials_azure.cpp
    test_credentials_transport.cpp
    test_credentials_gaps.cpp)
target_link_libraries(karu_credentials_test PRIVATE karu::karu)
target_include_directories(karu_credentials_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
karu_configure_cpp_test(karu_credentials_test)
add_test(NAME karu_credentials
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/credential_server.py
            $<TARGET_FILE:karu_credentials_test>)

# Reads against independent implementations of the storage protocols. The test
# reports ctest's skip status when no emulator is listening, so it is inert
# until tests/emulators/up.sh has been run.
add_executable(karu_emulator_test test_emulators.cpp)
target_link_libraries(karu_emulator_test PRIVATE karu::karu)
karu_configure_cpp_test(karu_emulator_test)
add_test(NAME karu_emulators COMMAND karu_emulator_test)
set_tests_properties(karu_emulators PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
