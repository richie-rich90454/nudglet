# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED SCREEN_TABLE_FIXTURE OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI, SCREEN_TABLE_FIXTURE, and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(image "${TEST_DIRECTORY}/table.png")
set(output "${TEST_DIRECTORY}/table.csv")

execute_process(
    COMMAND "${SCREEN_TABLE_FIXTURE}" "${image}"
    RESULT_VARIABLE fixture_result
    OUTPUT_VARIABLE fixture_output
    ERROR_VARIABLE fixture_error
)
if(NOT fixture_result EQUAL 0)
    message(FATAL_ERROR "The bounded PNG fixture could not be created (${fixture_result}): ${fixture_error}\n${fixture_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" screen table "${image}" --region 10 10 80 40
        --format csv --output "${output}" --json-summary
    RESULT_VARIABLE extract_result
    OUTPUT_VARIABLE extract_output
    ERROR_VARIABLE extract_error
)
if(NOT extract_result EQUAL 0)
    message(FATAL_ERROR "The selected table crop should produce a complete export (${extract_result}): ${extract_error}\n${extract_output}")
endif()
string(JSON rows GET "${extract_output}" row_count)
string(JSON columns GET "${extract_output}" column_count)
string(JSON cells LENGTH "${extract_output}" cells)
if(NOT rows EQUAL 2 OR NOT columns EQUAL 2 OR NOT cells EQUAL 4)
    message(FATAL_ERROR "The JSON summary should preserve the detected two-by-two editable cell matrix.\n${extract_output}")
endif()
if(NOT EXISTS "${output}")
    message(FATAL_ERROR "The selected export should be written to a new file.")
endif()
file(SIZE "${output}" original_size)
if(original_size LESS 4)
    message(FATAL_ERROR "The table export should contain all four cells and row separators.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" screen table "${image}" --region 10 10 80 40
        --format csv --output "${output}"
    RESULT_VARIABLE overwrite_result
    OUTPUT_VARIABLE overwrite_output
    ERROR_VARIABLE overwrite_error
)
if(overwrite_result EQUAL 0)
    message(FATAL_ERROR "Screen-to-Table must refuse to replace an existing export.")
endif()
file(SIZE "${output}" after_size)
if(NOT after_size EQUAL original_size)
    message(FATAL_ERROR "A rejected overwrite must leave the original export unchanged.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" screen table "${image}" --region 99 69 20 10 --json-summary
    RESULT_VARIABLE invalid_region_result
    OUTPUT_VARIABLE invalid_region_output
    ERROR_VARIABLE invalid_region_error
)
if(invalid_region_result EQUAL 0)
    message(FATAL_ERROR "An out-of-bounds crop must be rejected.")
endif()
