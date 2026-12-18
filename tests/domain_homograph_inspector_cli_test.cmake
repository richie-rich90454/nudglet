if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

# Capture stdout through a file: execute_process re-encodes non-ASCII child output on
# Windows, while OUTPUT_FILE keeps the raw UTF-8 JSON bytes that file(READ) returns.

execute_process(
    COMMAND "${NUDGLET_CLI}" project domain-inspect
        --domain example.com
        --json
    RESULT_VARIABLE clean_result
    OUTPUT_FILE "${TEST_DIRECTORY}/clean.json"
    ERROR_VARIABLE clean_error)
file(READ "${TEST_DIRECTORY}/clean.json" clean_output)
if(NOT clean_result EQUAL 0)
    message(FATAL_ERROR "An ordinary ASCII domain should have no findings (${clean_result}): ${clean_error}\n${clean_output}")
endif()
if(NOT clean_output MATCHES "\"unicode_domain\": \"example.com\"" OR
   NOT clean_output MATCHES "\"ascii_domain\": \"example.com\"" OR
   NOT clean_output MATCHES "\"findings\": \\[\\]")
    message(FATAL_ERROR "The clean domain report omitted normalized forms or unexpectedly included findings: ${clean_output}")
endif()

# This Punycode label decodes to a mixed-script spelling of "paypal" with Cyrillic small a.
execute_process(
    COMMAND "${NUDGLET_CLI}" project domain-inspect
        --domain xn--pypal-4ve.example
        --json
    RESULT_VARIABLE suspicious_result
    OUTPUT_FILE "${TEST_DIRECTORY}/suspicious.json"
    ERROR_VARIABLE suspicious_error)
file(READ "${TEST_DIRECTORY}/suspicious.json" suspicious_output)
if(NOT suspicious_result EQUAL 1)
    message(FATAL_ERROR "A mixed-script confusable should return findings (${suspicious_result}): ${suspicious_error}\n${suspicious_output}")
endif()
if(NOT suspicious_output MATCHES "mixed_scripts" OR
   NOT suspicious_output MATCHES "confusable_character" OR
   NOT suspicious_output MATCHES "paypal\\.exarnple")
    message(FATAL_ERROR "The mixed-script report omitted its findings or ASCII skeleton candidate: ${suspicious_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project domain-inspect
        --domain https://example.com/path
        --json
    RESULT_VARIABLE malformed_result
    OUTPUT_FILE "${TEST_DIRECTORY}/malformed.json"
    ERROR_VARIABLE malformed_error)
file(READ "${TEST_DIRECTORY}/malformed.json" malformed_output)
if(NOT malformed_result EQUAL 2 OR
   NOT malformed_output MATCHES "invalid_input" OR
   NOT malformed_output MATCHES "bare domain")
    message(FATAL_ERROR "A URL must be rejected where a bare domain is required (${malformed_result}): ${malformed_error}\n${malformed_output}")
endif()
