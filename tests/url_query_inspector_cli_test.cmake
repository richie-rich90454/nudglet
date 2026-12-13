if(NOT DEFINED NUDGLET_CLI)
    message(FATAL_ERROR "NUDGLET_CLI is required")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project inspect-query
        --url "https://example.org/search?token=secret&q=tea&q=coffee&flag"
        --compare "https://example.org/search?token=other&q=tea&new=yes&flag="
        --edit "set:q=books" --edit "append:page=2" --edit "remove:token" --json
    RESULT_VARIABLE review_result OUTPUT_VARIABLE review_output ERROR_VARIABLE review_error)
if(NOT review_result EQUAL 1 OR NOT review_output MATCHES "\"duplicate_parameter_count\": 1" OR
   NOT review_output MATCHES "\"missing_value_count\": 1" OR
   NOT review_output MATCHES "q=books" OR NOT review_output MATCHES "page=2")
    message(FATAL_ERROR "Default-redacted query inspection or ordered edit preview failed (${review_result}): ${review_error} ${review_output}")
endif()
if(review_output MATCHES "secret" OR review_output MATCHES "other")
    message(FATAL_ERROR "Sensitive URL values escaped the default redaction policy: ${review_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project inspect-query --url "https://example.org/?token=visible" --reveal-sensitive --json
    RESULT_VARIABLE reveal_result OUTPUT_VARIABLE reveal_output ERROR_VARIABLE reveal_error)
if(NOT reveal_result EQUAL 0 OR NOT reveal_output MATCHES "visible" OR
   NOT reveal_output MATCHES "\"sensitive_values_revealed\": true")
    message(FATAL_ERROR "Explicit sensitive-value opt-in failed (${reveal_result}): ${reveal_error} ${reveal_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project inspect-query --url "https://example.org/?q=a+b" --plus-literal --json
    RESULT_VARIABLE plus_result OUTPUT_VARIABLE plus_output ERROR_VARIABLE plus_error)
if(NOT plus_result EQUAL 0 OR NOT plus_output MATCHES "q=a%2Bb")
    message(FATAL_ERROR "Literal-plus query handling failed (${plus_result}): ${plus_error} ${plus_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project inspect-query --url "file:///private/data" --json
    RESULT_VARIABLE invalid_result OUTPUT_VARIABLE invalid_output ERROR_VARIABLE invalid_error)
if(NOT invalid_result EQUAL 2 OR NOT invalid_output MATCHES "invalid_input")
    message(FATAL_ERROR "A non-HTTP URL was not rejected (${invalid_result}): ${invalid_error} ${invalid_output}")
endif()
