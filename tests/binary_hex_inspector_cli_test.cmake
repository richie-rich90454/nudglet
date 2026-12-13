if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(view_file "${TEST_DIRECTORY}/view.bin")
file(WRITE "${view_file}" "0123456789abcdef")
execute_process(
    COMMAND "${NUDGLET_CLI}" project binary inspect
        --file "${view_file}"
        --offset 3
        --length 10
        --bytes-per-row 8
        --json
    RESULT_VARIABLE inspect_result
    OUTPUT_VARIABLE inspect_output
    ERROR_VARIABLE inspect_error)
if(NOT inspect_result EQUAL 0)
    message(FATAL_ERROR "Binary inspection failed (${inspect_result}): ${inspect_error}\n${inspect_output}")
endif()
if(NOT inspect_output MATCHES "\"total_bytes\": 16" OR
   NOT inspect_output MATCHES "\"view_offset\": 3" OR
   NOT inspect_output MATCHES "\"bytes_shown\": 10" OR
   NOT inspect_output MATCHES "\"view_truncated\": true" OR
   NOT inspect_output MATCHES "33 34 35 36 37 38 39 61" OR
   NOT inspect_output MATCHES "62 63")
    message(FATAL_ERROR "The binary inspection view omitted its offsets, bytes, or truncation state: ${inspect_output}")
endif()
file(READ "${view_file}" view_after)
if(NOT view_after STREQUAL "0123456789abcdef")
    message(FATAL_ERROR "Binary inspection modified its selected input.")
endif()

set(left_file "${TEST_DIRECTORY}/left.bin")
set(right_file "${TEST_DIRECTORY}/right.bin")
file(WRITE "${left_file}" "abcdef")
file(WRITE "${right_file}" "abXdeY")
execute_process(
    COMMAND "${NUDGLET_CLI}" project binary compare
        --left-file "${left_file}"
        --right-file "${right_file}"
        --json
    RESULT_VARIABLE compare_result
    OUTPUT_VARIABLE compare_output
    ERROR_VARIABLE compare_error)
if(NOT compare_result EQUAL 1 OR
   NOT compare_output MATCHES "\"difference_count\": 2" OR
   NOT compare_output MATCHES "\"offset\": 2")
    message(FATAL_ERROR "Binary comparison did not report the expected differences (${compare_result}): ${compare_error}\n${compare_output}")
endif()

set(extract_file "${TEST_DIRECTORY}/extract-source.bin")
set(extract_output_file "${TEST_DIRECTORY}/region.bin")
file(WRITE "${extract_file}" "0123456789")
execute_process(
    COMMAND "${NUDGLET_CLI}" project binary extract
        --file "${extract_file}"
        --offset 2
        --length 4
        --output "${extract_output_file}"
        --json
    RESULT_VARIABLE extract_result
    OUTPUT_VARIABLE extract_output
    ERROR_VARIABLE extract_error)
if(NOT extract_result EQUAL 0 OR
   NOT extract_output MATCHES "\"extracted_bytes\": 4" OR
   NOT extract_output MATCHES "\"exact_byte_readback_verified\": true")
    message(FATAL_ERROR "Explicit binary extraction failed (${extract_result}): ${extract_error}\n${extract_output}")
endif()
file(READ "${extract_output_file}" extracted_hex HEX)
if(NOT extracted_hex STREQUAL "32333435")
    message(FATAL_ERROR "The extraction output had incorrect bytes: ${extracted_hex}")
endif()
file(READ "${extract_file}" extract_source_after)
if(NOT extract_source_after STREQUAL "0123456789")
    message(FATAL_ERROR "Binary extraction modified its source file.")
endif()

set(existing_output "${TEST_DIRECTORY}/existing.bin")
file(WRITE "${existing_output}" "preserve")
execute_process(
    COMMAND "${NUDGLET_CLI}" project binary extract
        --file "${extract_file}"
        --offset 0
        --length 2
        --output "${existing_output}"
    RESULT_VARIABLE existing_result
    OUTPUT_VARIABLE existing_output_text
    ERROR_VARIABLE existing_error)
if(NOT existing_result EQUAL 2 OR NOT existing_output_text MATCHES "already exists")
    message(FATAL_ERROR "Extraction should refuse to overwrite an existing file (${existing_result}): ${existing_error}\n${existing_output_text}")
endif()
file(READ "${existing_output}" existing_after)
if(NOT existing_after STREQUAL "preserve")
    message(FATAL_ERROR "The existing extraction target was modified despite overwrite protection.")
endif()

set(invalid_output "${TEST_DIRECTORY}/invalid-region.bin")
execute_process(
    COMMAND "${NUDGLET_CLI}" project binary extract
        --file "${extract_file}"
        --offset 9
        --length 2
        --output "${invalid_output}"
    RESULT_VARIABLE invalid_extract_result
    OUTPUT_VARIABLE invalid_extract_output
    ERROR_VARIABLE invalid_extract_error)
if(NOT invalid_extract_result EQUAL 2 OR EXISTS "${invalid_output}")
    message(FATAL_ERROR "An invalid extraction range should fail without creating output (${invalid_extract_result}): ${invalid_extract_error}\n${invalid_extract_output}")
endif()
