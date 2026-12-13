if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/package/lib" "${TEST_DIRECTORY}/package/share/app")
set(package_root "${TEST_DIRECTORY}/package")
file(WRITE "${package_root}/VERSION" "1.2.3\n")
file(WRITE "${package_root}/LICENSE" "license text\n")
file(WRITE "${package_root}/lib/libsample.so" "runtime\n")
file(WRITE "${package_root}/share/app/resource.dat" "resource\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" project release-preflight
        --root "${package_root}"
        --platform linux
        --architecture x86_64
        --version 1.2.3
        --runtime-library libsample.so
        --resource share/app/resource.dat
        --license-path LICENSE
        --version-metadata VERSION=plain
        --json
    RESULT_VARIABLE clean_result
    OUTPUT_VARIABLE clean_output
    ERROR_VARIABLE clean_error)
if(NOT clean_result EQUAL 0)
    message(FATAL_ERROR "A complete release package should pass (${clean_result}): ${clean_error}\n${clean_output}")
endif()
if(NOT clean_output MATCHES "\"files_scanned\": 4" OR
   NOT clean_output MATCHES "\"entries_scanned\": 7" OR
   NOT clean_output MATCHES "\"expected_version\": \"1.2.3\"" OR
   NOT clean_output MATCHES "\"findings\": \\[\\]")
    message(FATAL_ERROR "The release preflight report omitted package details: ${clean_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project release-preflight
        --root "${package_root}"
        --platform linux
        --architecture x86_64
        --version 1.2.3
        --runtime-library missing.so
        --version-metadata VERSION=plain
        --json
    RESULT_VARIABLE missing_result
    OUTPUT_VARIABLE missing_output
    ERROR_VARIABLE missing_error)
if(NOT missing_result EQUAL 1 OR NOT missing_output MATCHES "missing_runtime_library")
    message(FATAL_ERROR "A missing runtime library should be reported (${missing_result}): ${missing_error}\n${missing_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project release-preflight
        --root "${package_root}"
        --platform linux
        --architecture x86_64
        --version 1.2.3
        --resource ../outside
        --version-metadata VERSION=plain
        --json
    RESULT_VARIABLE unsafe_result
    OUTPUT_VARIABLE unsafe_output
    ERROR_VARIABLE unsafe_error)
if(NOT unsafe_result EQUAL 2 OR NOT unsafe_output MATCHES "project-relative")
    message(FATAL_ERROR "Unsafe expected paths should be rejected (${unsafe_result}): ${unsafe_error}\n${unsafe_output}")
endif()
