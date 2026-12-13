if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
execute_process(
    COMMAND "${NUDGLET_CLI}" image animation-integrity --help
    RESULT_VARIABLE help_result OUTPUT_VARIABLE help_output ERROR_VARIABLE help_error)
if(NOT help_result EQUAL 0)
    message(FATAL_ERROR "Animated image integrity help failed (${help_result}): ${help_error} ${help_output}")
endif()
string(FIND "${help_output}" "GIF, APNG, and animated WebP" feature_found)
string(FIND "${help_output}" "--max-frame-pixels" limits_found)
if(feature_found EQUAL -1 OR limits_found EQUAL -1)
    message(FATAL_ERROR "CLI help omitted supported formats or explicit pixel limits: ${help_output}")
endif()

set(input_file "${TEST_DIRECTORY}/unsupported-image.bin")
file(WRITE "${input_file}" "not-an-animation")
execute_process(
    COMMAND "${NUDGLET_CLI}" image animation-integrity "${input_file}" --json
    RESULT_VARIABLE invalid_result OUTPUT_VARIABLE invalid_output ERROR_VARIABLE invalid_error)
if(NOT invalid_result EQUAL 2)
    message(FATAL_ERROR "Unknown image bytes should return the input error code 2 (got ${invalid_result}): ${invalid_error} ${invalid_output}")
endif()
string(FIND "${invalid_output}" "unsupported" unsupported_found)
if(unsupported_found EQUAL -1)
    message(FATAL_ERROR "Unknown image output did not identify unsupported input: ${invalid_output}")
endif()
