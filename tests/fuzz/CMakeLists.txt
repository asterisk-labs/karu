set(targets resolve http_response credential_response ini)
if(NOT WIN32)
    # Plays the server over a POSIX socket pair.
    list(APPEND targets http_transfer)
endif()

foreach(name IN LISTS targets)
    add_executable(karu_fuzz_${name} fuzz_${name}.cpp)
    target_link_libraries(karu_fuzz_${name} PRIVATE karu::karu)
    target_include_directories(karu_fuzz_${name} PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_compile_options(karu_fuzz_${name} PRIVATE ${KARU_FUZZ_FLAGS} -fsanitize=fuzzer)
    target_link_options(karu_fuzz_${name} PRIVATE -fsanitize=fuzzer)
endforeach()
