if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

execute_process(
    COMMAND "${NUDGLET_CLI}" project redirect-audit
        --url "http://127.0.0.1/health"
        --json
    RESULT_VARIABLE consent_result
    OUTPUT_VARIABLE consent_output
    ERROR_VARIABLE consent_error)
if(NOT consent_result EQUAL 2 OR NOT consent_output MATCHES "permission_denied")
    message(FATAL_ERROR "Redirect auditing must require explicit network consent (${consent_result}): ${consent_error}\n${consent_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project redirect-audit
        --url "http://127.0.0.1/health"
        --confirm-network
        --json
    RESULT_VARIABLE blocked_result
    OUTPUT_VARIABLE blocked_output
    ERROR_VARIABLE blocked_error)
if(NOT blocked_result EQUAL 1 OR NOT blocked_output MATCHES "blocked_address" OR
   NOT blocked_output MATCHES "127\.0\.0\.1")
    message(FATAL_ERROR "A private redirect-audit target should be rejected before a request (${blocked_result}): ${blocked_error}\n${blocked_output}")
endif()
if(NOT blocked_error MATCHES "Network disclosure")
    message(FATAL_ERROR "Explicit network consent should show the request disclosure: ${blocked_error}")
endif()
