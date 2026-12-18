if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(html_file "${TEST_DIRECTORY}/article.html")
file(WRITE "${html_file}" "<html><head><link rel=\"canonical\" href=\"https://example.org/canonical?utm_medium=mail&amp;story=7\"></head></html>")

execute_process(
    COMMAND "${NUDGLET_CLI}" project link-rescue
        --url "https://example.org/page?utm_source=mail&id=42&id=43"
        --canonical-html "${html_file}"
        --json
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error)
if(NOT result EQUAL 1)
    message(FATAL_ERROR "Duplicate query parameters should be reported (${result}): ${error}\n${output}")
endif()
if(NOT output MATCHES "removed_tracking_parameters\": 1" OR
   NOT output MATCHES "duplicate_parameters" OR
   NOT output MATCHES "https://example.org/canonical[?]story=7")
    message(FATAL_ERROR "The Link Rescue report omitted cleanup or canonical results: ${output}")
endif()

# A percent-encoded space is a valid URL component byte and must decode to a space.
execute_process(
    COMMAND "${NUDGLET_CLI}" project link-rescue
        --decode-component "hello%20world%2Fguide"
        --json
    RESULT_VARIABLE decode_result
    OUTPUT_VARIABLE decode_output
    ERROR_VARIABLE decode_error)
if(NOT decode_result EQUAL 0 OR
   NOT decode_output MATCHES "\"decoded_component\": \"hello world/guide\"")
    message(FATAL_ERROR "A percent-encoded component should decode (${decode_result}): ${decode_error}\n${decode_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project link-rescue
        --url "https://example.org/short"
        --resolve-short-links
        --json
    RESULT_VARIABLE consent_result
    OUTPUT_VARIABLE consent_output
    ERROR_VARIABLE consent_error)
if(NOT consent_result EQUAL 2 OR NOT consent_output MATCHES "permission_denied")
    message(FATAL_ERROR "Short-link resolution must require explicit network consent (${consent_result}): ${consent_error}\n${consent_output}")
endif()
