if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED NUDGLET_SOURCE_DIR OR
   NOT DEFINED SCREEN_TABLE_FIXTURE OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "The CLI executable, source directory, raster fixture, and test directory are required.")
endif()
file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(manifest_file "${NUDGLET_SOURCE_DIR}/examples/table-rescue-evidence.json")
set(output_file "${TEST_DIRECTORY}/table.csv")
execute_process(
    COMMAND "${NUDGLET_CLI}" table rescue --manifest "${manifest_file}" --candidate 0
        --header-row 1 --numeric-convention decimal_point_no_grouping --set-cell "2,2=12.50"
        --format csv --output "${output_file}"
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if(NOT "${result}" STREQUAL "0")
    message(FATAL_ERROR "table rescue returned ${result}, expected 0.\n${output}\n${error}")
endif()
if(NOT EXISTS "${output_file}")
    message(FATAL_ERROR "table rescue did not create the requested CSV.")
endif()
file(READ "${output_file}" csv_content)
if(NOT "${csv_content}" MATCHES "Item,Price" OR NOT "${csv_content}" MATCHES "Widget,12.50")
    message(FATAL_ERROR "table rescue did not preserve reviewed cell text and numeric formatting.\n${csv_content}")
endif()

set(raster_file "${TEST_DIRECTORY}/table-source.png")
execute_process(
    COMMAND "${SCREEN_TABLE_FIXTURE}" "${raster_file}"
    RESULT_VARIABLE fixture_result
    OUTPUT_VARIABLE fixture_output
    ERROR_VARIABLE fixture_error
)
if(NOT fixture_result EQUAL 0)
    message(FATAL_ERROR "The bounded raster fixture could not be created (${fixture_result}): ${fixture_error}\n${fixture_output}")
endif()
execute_process(
    COMMAND "${NUDGLET_CLI}" table rescue --source "${raster_file}" --source-kind screenshot
        --region 10 10 80 40 --format json
    RESULT_VARIABLE raster_result
    OUTPUT_VARIABLE raster_output
    ERROR_VARIABLE raster_error
)
if(NOT raster_result EQUAL 0)
    message(FATAL_ERROR "Table Rescue should extract the selected raster crop (${raster_result}).\n${raster_output}\n${raster_error}")
endif()
string(JSON raster_candidate_count GET "${raster_output}" candidate_count)
string(JSON raster_source_kind GET "${raster_output}" candidates 0 source_kind)
string(JSON raster_rows GET "${raster_output}" candidates 0 row_count)
string(JSON raster_columns GET "${raster_output}" candidates 0 column_count)
string(JSON raster_coverage_count LENGTH "${raster_output}" provider_coverage)
if(NOT raster_candidate_count EQUAL 1 OR NOT raster_source_kind STREQUAL "screenshot" OR
   NOT raster_rows EQUAL 2 OR NOT raster_columns EQUAL 2 OR raster_coverage_count LESS 1)
    message(FATAL_ERROR "Direct raster extraction should preserve the selected source kind, crop grid, and coverage disclosure.\n${raster_output}")
endif()
