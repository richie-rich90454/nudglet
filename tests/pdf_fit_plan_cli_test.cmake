if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED NUDGLET_SOURCE_DIR)
    message(FATAL_ERROR "The CLI executable and source directory are required.")
endif()
set(manifest_file "${NUDGLET_SOURCE_DIR}/examples/pdf-image-measurements.json")
execute_process(
    COMMAND "${NUDGLET_CLI}" pdf fit-plan --manifest "${manifest_file}"
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if(NOT "${result}" STREQUAL "0")
    message(FATAL_ERROR "pdf fit-plan returned ${result}, expected 0.\n${output}\n${error}")
endif()
string(FIND "${output}" "target_feasible" feasible_offset)
string(FIND "${output}" "\"pdf_written\": false" writer_offset)
string(FIND "${output}" "\"estimated_output_bytes\": 60000" size_offset)
if(feasible_offset EQUAL -1 OR writer_offset EQUAL -1 OR size_offset EQUAL -1)
    message(FATAL_ERROR "pdf fit-plan output omitted the planned target or explicit no-writer result.\n${output}")
endif()
