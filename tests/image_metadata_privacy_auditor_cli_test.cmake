file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(input "${TEST_DIRECTORY}/source.webp")
set(cleaned "${TEST_DIRECTORY}/cleaned.webp")
file(REMOVE "${input}" "${cleaned}")

execute_process(
    COMMAND "${IMAGE_METADATA_FIXTURE}" "${input}"
    RESULT_VARIABLE fixture_result
    OUTPUT_VARIABLE fixture_output
    ERROR_VARIABLE fixture_error
)
if(NOT fixture_result EQUAL 0 OR NOT EXISTS "${input}")
    message(FATAL_ERROR "Could not create the bounded WebP metadata fixture: ${fixture_result}\n${fixture_error}\n${fixture_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image metadata-audit "${input}"
        --remove-all-supported --output "${cleaned}" --json
    RESULT_VARIABLE audit_result
    OUTPUT_VARIABLE audit_output
    ERROR_VARIABLE audit_error
)
if(NOT audit_result EQUAL 0 OR NOT EXISTS "${cleaned}")
    message(FATAL_ERROR "WebP metadata audit did not create a verified new output: ${audit_result}\n${audit_error}\n${audit_output}")
endif()
foreach(expected IN ITEMS
        "\"format\": \"webp\""
        "\"selected_removals_fully_applied\": true"
        "\"image_payload_bytes_preserved\": true"
        "\"metadata_values_exposed\": false"
        "\"output_bytes_written\":")
    string(FIND "${audit_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "WebP metadata audit omitted ${expected}:\n${audit_output}")
    endif()
endforeach()

execute_process(
    COMMAND "${NUDGLET_CLI}" image metadata-audit "${cleaned}" --json
    RESULT_VARIABLE recheck_result
    OUTPUT_VARIABLE recheck_output
    ERROR_VARIABLE recheck_error
)
if(NOT recheck_result EQUAL 0)
    message(FATAL_ERROR "The cleaned WebP RIFF container could not be re-read: ${recheck_result}\n${recheck_error}\n${recheck_output}")
endif()
foreach(expected IN ITEMS "\"format\": \"webp\"" "\"metadata_scan_complete\": true")
    string(FIND "${recheck_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "The cleaned WebP report omitted ${expected}:\n${recheck_output}")
    endif()
endforeach()
