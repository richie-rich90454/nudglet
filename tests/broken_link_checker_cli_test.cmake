if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/docs")
file(WRITE "${TEST_DIRECTORY}/docs/index.md"
    "[present](present.md) [missing](missing.md) [remote](https://example.org/path)\n")
file(WRITE "${TEST_DIRECTORY}/docs/present.md" "A local page.\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" project check-links
        --path "${TEST_DIRECTORY}/docs"
        --json
    RESULT_VARIABLE local_result
    OUTPUT_VARIABLE local_output
    ERROR_VARIABLE local_error)
if(NOT local_result EQUAL 1 OR
   NOT local_output MATCHES "\"status\": \"local_target\"" OR
   NOT local_output MATCHES "\"status\": \"missing_local_target\"" OR
   NOT local_output MATCHES "\"status\": \"network_not_authorized\"")
    message(FATAL_ERROR "Local and offline link checking omitted expected findings (${local_result}): ${local_error}\n${local_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project check-links
        --url "https://example.org/"
        --json
    RESULT_VARIABLE consent_result
    OUTPUT_VARIABLE consent_output
    ERROR_VARIABLE consent_error)
if(NOT consent_result EQUAL 1 OR NOT consent_output MATCHES "network_not_authorized")
    message(FATAL_ERROR "A remote URL without confirmation should be left unchecked (${consent_result}): ${consent_error}\n${consent_output}")
endif()
