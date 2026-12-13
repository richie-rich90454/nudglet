file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(input "${TEST_DIRECTORY}/compressed-text.png")
set(cleaned "${TEST_DIRECTORY}/location-removed.png")
file(REMOVE "${input}" "${cleaned}")

execute_process(
    COMMAND "${METADATA_CLEANER_FIXTURE}" "${input}"
    RESULT_VARIABLE fixture_result
    OUTPUT_VARIABLE fixture_output
    ERROR_VARIABLE fixture_error
)
if(NOT fixture_result EQUAL 0 OR NOT EXISTS "${input}")
    message(FATAL_ERROR "Could not create the compressed PNG fixture: ${fixture_result}\n${fixture_error}\n${fixture_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media metadata-clean "${input}" --remove-location --output "${cleaned}" --json
    RESULT_VARIABLE clean_result
    OUTPUT_VARIABLE clean_output
    ERROR_VARIABLE clean_error
)
if(NOT clean_result EQUAL 0 OR NOT EXISTS "${cleaned}")
    message(FATAL_ERROR "Metadata cleaner did not publish a new PNG: ${clean_result}\n${clean_error}\n${clean_output}")
endif()
foreach(expected IN ITEMS
        "\"compressed_png_text_streams_validated\": 2"
        "\"removed_block_count\": 1"
        "\"selection_fully_applied\": true")
    string(FIND "${clean_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Metadata cleaner omitted ${expected}:\n${clean_output}")
    endif()
endforeach()
string(FIND "${clean_output}" "37.7749,-122.4194" leaked_location)
if(NOT leaked_location EQUAL -1)
    message(FATAL_ERROR "Metadata cleaner exposed a compressed text value:\n${clean_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media metadata-clean "${cleaned}" --json
    RESULT_VARIABLE recheck_result
    OUTPUT_VARIABLE recheck_output
    ERROR_VARIABLE recheck_error
)
if(NOT recheck_result EQUAL 0)
    message(FATAL_ERROR "The cleaned PNG could not be inspected again: ${recheck_result}\n${recheck_error}\n${recheck_output}")
endif()
foreach(expected IN ITEMS "\"compressed_png_text_streams_validated\": 1" "\"removed_block_count\": 0")
    string(FIND "${recheck_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "The recheck omitted ${expected}:\n${recheck_output}")
    endif()
endforeach()

file(SHA256 "${cleaned}" before_overwrite_attempt)
execute_process(
    COMMAND "${NUDGLET_CLI}" media metadata-clean "${input}" --remove-location --output "${cleaned}" --json
    RESULT_VARIABLE overwrite_result
    OUTPUT_VARIABLE overwrite_output
    ERROR_VARIABLE overwrite_error
)
if(overwrite_result EQUAL 0)
    message(FATAL_ERROR "Metadata cleaner unexpectedly replaced an existing output:\n${overwrite_output}")
endif()
file(SHA256 "${cleaned}" after_overwrite_attempt)
if(NOT before_overwrite_attempt STREQUAL after_overwrite_attempt)
    message(FATAL_ERROR "The existing cleaned image changed after a rejected overwrite attempt.")
endif()
