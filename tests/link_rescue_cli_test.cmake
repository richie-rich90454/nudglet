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
        --decode-component "hello%20world%2Fguide"
        --json
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error)
if(NOT result EQUAL 1)
    message(FATAL_ERROR "Duplicate query parameters should be reported (${result}): ${error}\n${output}")
endif()
if(NOT output MATCHES "removed_tracking_parameters\": 1" OR
   NOT output MATCHES "duplicate_parameters" OR
   NOT output MATCHES "https://example.org/canonical\?story=7" OR
   NOT output MATCHES "hello world/guide")
    message(FATAL_ERROR "The Link Rescue report omitted cleanup, canonical, or decode results: ${output}")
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
