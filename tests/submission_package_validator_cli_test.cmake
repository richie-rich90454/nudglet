# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/package")
file(WRITE "${TEST_DIRECTORY}/package/Abstract.txt" "approved text")
file(WRITE "${TEST_DIRECTORY}/package/notes.txt" "extra material")
file(WRITE "${TEST_DIRECTORY}/requirements.json"
    "{\"files\":[{\"path\":\"Abstract.txt\"}],\"report_unlisted_files\":true}")

execute_process(
    COMMAND "${NUDGLET_CLI}" submission validate
        --package "${TEST_DIRECTORY}/package"
        --requirements "${TEST_DIRECTORY}/requirements.json"
        --json
    RESULT_VARIABLE ready_result
    OUTPUT_VARIABLE ready_output
    ERROR_VARIABLE ready_error
)
string(JSON ready_value ERROR_VARIABLE ready_json_error GET "${ready_output}" ready)
string(JSON unexpected_kind ERROR_VARIABLE unexpected_json_error GET "${ready_output}" findings 0 kind)
if(NOT ready_result EQUAL 0 OR ready_json_error OR unexpected_json_error OR NOT ready_value OR
   NOT unexpected_kind STREQUAL "unexpected_file")
    message(FATAL_ERROR "An exact required file with an extra warning should remain ready (${ready_result}): ${ready_error}\n${ready_output}")
endif()
string(FIND "${ready_output}" "${TEST_DIRECTORY}" absolute_path_position)
string(FIND "${ready_output}" "approved text" payload_position)
if(NOT absolute_path_position EQUAL -1 OR NOT payload_position EQUAL -1)
    message(FATAL_ERROR "The readiness report exposed an absolute package path or file contents.\n${ready_output}")
endif()

file(WRITE "${TEST_DIRECTORY}/pdf-password.txt" "not-an-argument-secret\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" submission validate
        --package "${TEST_DIRECTORY}/package"
        --requirements "${TEST_DIRECTORY}/requirements.json"
        --password-file "${TEST_DIRECTORY}/pdf-password.txt"
        --json
    RESULT_VARIABLE password_file_result
    OUTPUT_VARIABLE password_file_output
    ERROR_VARIABLE password_file_error
)
string(JSON password_file_ready ERROR_VARIABLE password_file_json_error GET "${password_file_output}" ready)
string(FIND "${password_file_output}${password_file_error}" "not-an-argument-secret" password_disclosure_position)
if(NOT password_file_result EQUAL 0 OR password_file_json_error OR NOT password_file_ready OR
   NOT password_disclosure_position EQUAL -1)
    message(FATAL_ERROR "A selected password file should be accepted without exposing its contents (${password_file_result}): ${password_file_error}\n${password_file_output}")
endif()

file(WRITE "${TEST_DIRECTORY}/missing.json" "{\"files\":[{\"path\":\"Missing.pdf\"}]}")
execute_process(
    COMMAND "${NUDGLET_CLI}" submission validate
        --package "${TEST_DIRECTORY}/package"
        --requirements "${TEST_DIRECTORY}/missing.json"
        --json
    RESULT_VARIABLE missing_result
    OUTPUT_VARIABLE missing_output
    ERROR_VARIABLE missing_error
)
string(JSON missing_ready ERROR_VARIABLE missing_json_error GET "${missing_output}" ready)
string(JSON missing_kind ERROR_VARIABLE missing_kind_error GET "${missing_output}" findings 0 kind)
if(NOT missing_result EQUAL 1 OR missing_json_error OR missing_kind_error OR missing_ready OR
   NOT missing_kind STREQUAL "missing_file")
    message(FATAL_ERROR "A missing required path should produce a non-ready structured report (${missing_result}): ${missing_error}\n${missing_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" submission validate
        --package "${TEST_DIRECTORY}/package"
        --requirements "${TEST_DIRECTORY}/missing.json"
        --max-entries 1
        --json
    RESULT_VARIABLE limited_result
    OUTPUT_VARIABLE limited_output
    ERROR_VARIABLE limited_error
)
string(JSON truncated ERROR_VARIABLE truncated_json_error GET "${limited_output}" scan_truncated)
if(NOT limited_result EQUAL 1 OR truncated_json_error OR NOT truncated)
    message(FATAL_ERROR "The entry cap should be reported as incomplete coverage (${limited_result}): ${limited_error}\n${limited_output}")
endif()

file(WRITE "${TEST_DIRECTORY}/invalid.json" "{\"files\":[{\"path\":\"../escape.txt\"}]}")
execute_process(
    COMMAND "${NUDGLET_CLI}" submission validate
        --package "${TEST_DIRECTORY}/package"
        --requirements "${TEST_DIRECTORY}/invalid.json"
        --json
    RESULT_VARIABLE invalid_result
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
)
if(NOT invalid_result EQUAL 2 OR NOT invalid_output MATCHES "\"error\"")
    message(FATAL_ERROR "An invalid checklist path should be rejected with structured input error (${invalid_result}): ${invalid_error}\n${invalid_output}")
endif()

file(READ "${TEST_DIRECTORY}/package/Abstract.txt" original_contents)
if(NOT original_contents STREQUAL "approved text")
    message(FATAL_ERROR "Read-only package validation modified the required source file.")
endif()
