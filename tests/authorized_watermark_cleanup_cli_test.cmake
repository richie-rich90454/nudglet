if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(input "${TEST_DIRECTORY}/source.png")
set(mask "${TEST_DIRECTORY}/mask.pgm")
set(output "${TEST_DIRECTORY}/repaired.png")
set(preview "${TEST_DIRECTORY}/preview.png")
file(WRITE "${input}" "not a PNG image")
file(WRITE "${mask}" "P2\n2 2\n255\n0 255 255 0\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" image watermark-cleanup "${input}"
        --mask "${mask}" --output "${output}" --preview "${preview}"
    RESULT_VARIABLE missing_confirmation_result
    OUTPUT_VARIABLE missing_confirmation_output
    ERROR_VARIABLE missing_confirmation_error)
if(missing_confirmation_result EQUAL 0 OR
   NOT "${missing_confirmation_output}${missing_confirmation_error}" MATCHES "confirm-authorized-edit")
    message(FATAL_ERROR "Cleanup must require explicit authority confirmation (${missing_confirmation_result}): ${missing_confirmation_error}\n${missing_confirmation_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image watermark-cleanup "${input}"
        --mask "${mask}" --output "${output}" --preview "${preview}" --confirm-authorized-edit
    RESULT_VARIABLE unsupported_input_result
    OUTPUT_VARIABLE unsupported_input_output
    ERROR_VARIABLE unsupported_input_error)
if(NOT unsupported_input_result EQUAL 2 OR
   NOT "${unsupported_input_output}${unsupported_input_error}" MATCHES "PNG inputs only")
    message(FATAL_ERROR "Unsupported input must fail closed before publishing artifacts (${unsupported_input_result}): ${unsupported_input_error}\n${unsupported_input_output}")
endif()

if(NOT EXISTS "${input}" OR NOT EXISTS "${mask}" OR EXISTS "${output}" OR EXISTS "${preview}")
    message(FATAL_ERROR "A rejected cleanup operation changed a selected input or published an output")
endif()
