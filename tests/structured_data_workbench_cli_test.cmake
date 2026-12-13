file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(primary_path "${TEST_DIRECTORY}/primary.json")
set(comparison_path "${TEST_DIRECTORY}/comparison.json")
set(primary_text "{\"b\":2,\"a\":[true,\"value\"]}\n")
file(WRITE "${primary_path}" "${primary_text}")
file(WRITE "${comparison_path}" "{\"a\":[true,\"value\"],\"b\":2}\n")
file(SHA256 "${primary_path}" source_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" data workbench json --file "${primary_path}"
        --compare-file "${comparison_path}" --json
    RESULT_VARIABLE compare_status
    OUTPUT_VARIABLE compare_output
    ERROR_VARIABLE compare_error
)
if(NOT compare_status EQUAL 0)
    message(FATAL_ERROR "Structured Data Workbench rejected valid equivalent JSON documents: ${compare_error}; ${compare_output}")
endif()
string(JSON format GET "${compare_output}" format)
string(JSON valid GET "${compare_output}" valid)
string(JSON equal GET "${compare_output}" semantically_equal)
string(JSON canonical GET "${compare_output}" canonical_text)
string(FIND "${canonical}" "\"a\"" canonical_key_position)
if(NOT format STREQUAL "json" OR NOT valid OR NOT equal OR
   canonical_key_position LESS 0)
    message(FATAL_ERROR "Structured Data Workbench omitted the canonical JSON or semantic comparison: ${compare_output}")
endif()
file(SHA256 "${primary_path}" source_hash_after)
if(NOT source_hash_after STREQUAL source_hash_before)
    message(FATAL_ERROR "Structured Data Workbench modified its source file")
endif()

set(invalid_path "${TEST_DIRECTORY}/invalid.json")
file(WRITE "${invalid_path}" "{\"value\": }\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" data workbench json --file "${invalid_path}" --json
    RESULT_VARIABLE invalid_status
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
)
if(NOT invalid_status EQUAL 1)
    message(FATAL_ERROR "Structured Data Workbench should return findings for invalid JSON: ${invalid_error}; ${invalid_output}")
endif()
string(JSON invalid_valid GET "${invalid_output}" valid)
string(JSON error_line GET "${invalid_output}" error line)
string(JSON error_column GET "${invalid_output}" error column)
if(invalid_valid OR error_line LESS 1 OR error_column LESS 1)
    message(FATAL_ERROR "Structured Data Workbench did not report a precise parser location: ${invalid_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data workbench json --file "${primary_path}"
        --compare-file "${invalid_path}" --json
    RESULT_VARIABLE comparison_error_status
    OUTPUT_VARIABLE comparison_error_output
    ERROR_VARIABLE comparison_error_stderr
)
if(NOT comparison_error_status EQUAL 1)
    message(FATAL_ERROR "Structured Data Workbench should report an invalid comparison document: ${comparison_error_stderr}; ${comparison_error_output}")
endif()
string(JSON comparison_requested GET "${comparison_error_output}" comparison_requested)
string(JSON has_comparison_error TYPE "${comparison_error_output}" comparison_error)
if(NOT comparison_requested OR NOT has_comparison_error STREQUAL "OBJECT")
    message(FATAL_ERROR "Structured Data Workbench omitted the comparison error details: ${comparison_error_output}")
endif()

function(assert_structured_format_comparison format primary_text comparison_text)
    set(format_primary "${TEST_DIRECTORY}/${format}-primary.txt")
    set(format_comparison "${TEST_DIRECTORY}/${format}-comparison.txt")
    file(WRITE "${format_primary}" "${primary_text}")
    file(WRITE "${format_comparison}" "${comparison_text}")
    execute_process(
        COMMAND "${NUDGLET_CLI}" data workbench "${format}" --file "${format_primary}"
            --compare-file "${format_comparison}" --json
        RESULT_VARIABLE format_status
        OUTPUT_VARIABLE format_output
        ERROR_VARIABLE format_error
    )
    if(NOT format_status EQUAL 0)
        message(FATAL_ERROR "Structured Data Workbench rejected equivalent ${format} documents: ${format_error}; ${format_output}")
    endif()
    string(JSON actual_format GET "${format_output}" format)
    string(JSON actual_valid GET "${format_output}" valid)
    string(JSON actual_equal GET "${format_output}" semantically_equal)
    string(JSON canonical_text GET "${format_output}" canonical_text)
    if(NOT "${actual_format}" STREQUAL "${format}" OR NOT actual_valid OR NOT actual_equal OR
       "${canonical_text}" STREQUAL "")
        message(FATAL_ERROR "Structured Data Workbench omitted the valid ${format} canonical comparison: ${format_output}")
    endif()
endfunction()

assert_structured_format_comparison(yaml "b: 2\na: 1\n" "a: 1\nb: 2\n")
assert_structured_format_comparison(toml "z = 2\na = 1\n" "a = 1\nz = 2\n")
assert_structured_format_comparison(xml "<root z=\"2\" a=\"1\"><item/></root>" "<root a=\"1\" z=\"2\"><item></item></root>")
assert_structured_format_comparison(ini "z = 2\na = 1\n[server]\nb = true\n" "a=1\nz=2\n[server]\nb=true\n")

set(stdin_path "${TEST_DIRECTORY}/stdin.json")
file(WRITE "${stdin_path}" "{\"source\":\"stdin\"}\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" data workbench json --stdin --json
    INPUT_FILE "${stdin_path}"
    RESULT_VARIABLE stdin_status
    OUTPUT_VARIABLE stdin_output
    ERROR_VARIABLE stdin_error
)
if(NOT stdin_status EQUAL 0)
    message(FATAL_ERROR "Structured Data Workbench rejected valid JSON from stdin: ${stdin_error}; ${stdin_output}")
endif()
string(JSON stdin_valid GET "${stdin_output}" valid)
if(NOT stdin_valid)
    message(FATAL_ERROR "Structured Data Workbench omitted the stdin validation result: ${stdin_output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
