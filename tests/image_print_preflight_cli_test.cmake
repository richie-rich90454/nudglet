if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "The CLI and test directories must be provided.")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
execute_process(
    COMMAND "${NUDGLET_CLI}" image print-preflight --pixels 3000 2400 --metadata-dpi 300 300
            --print-size 10 8 --minimum-ppi 300 --json
    RESULT_VARIABLE valid_exit
    OUTPUT_VARIABLE valid_output
    ERROR_VARIABLE valid_error
)
if(NOT valid_exit EQUAL 0)
    message(FATAL_ERROR "Valid print facts failed (${valid_exit}): ${valid_error}\n${valid_output}")
endif()
string(FIND "${valid_output}" "\"pixel_dimensions_are_sufficient\": true" sufficient_index)
string(FIND "${valid_output}" "\"resampling_quality_can_be_assessed\": false" quality_index)
if(sufficient_index EQUAL -1 OR quality_index EQUAL -1)
    message(FATAL_ERROR "Print preflight omitted the resolution decision or claimed an unsupported quality estimate.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image print-preflight --pixels 0 2400 --json
    RESULT_VARIABLE invalid_exit
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
)
if(invalid_exit EQUAL 0)
    message(FATAL_ERROR "Zero-pixel image facts were accepted: ${invalid_output}")
endif()
