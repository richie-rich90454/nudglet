if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED NUDGLET_SOURCE_DIR)
    message(FATAL_ERROR "NUDGLET_CLI and NUDGLET_SOURCE_DIR are required")
endif()
if(NOT DEFINED TEST_DIRECTORY)
    # The upload_doctor_cli_workflow registration passes no TEST_DIRECTORY; keep
    # its scratch space separate from the full upload_doctor_cli_workflows run.
    set(TEST_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/upload-doctor-cli-standalone-test")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

execute_process(
    COMMAND "${NUDGLET_CLI}" upload check --help
    RESULT_VARIABLE help_status
    OUTPUT_VARIABLE help_output
    ERROR_VARIABLE help_error
)
if(NOT help_status EQUAL 0)
    message(FATAL_ERROR "Upload Doctor CLI help failed: ${help_error}\n${help_output}")
endif()
string(FIND "${help_output}" "--extension-copy" copy_option_found)
if(copy_option_found EQUAL -1)
    message(FATAL_ERROR "Upload Doctor help omitted the verified extension-copy option: ${help_output}")
endif()

set(manifest "${NUDGLET_SOURCE_DIR}/examples/upload-doctor-profile.json")
execute_process(
    COMMAND "${NUDGLET_CLI}" upload check --manifest "${manifest}" --json
    RESULT_VARIABLE command_status
    OUTPUT_VARIABLE command_output
    ERROR_VARIABLE command_error
)
if(NOT command_status EQUAL 0)
    message(FATAL_ERROR "Expected the complete example profile to pass, got ${command_status}: ${command_error}")
endif()

string(JSON profile_complete GET "${command_output}" profile_checks_complete)
string(JSON profile_compliant GET "${command_output}" profile_compliant)
string(JSON source_mutated GET "${command_output}" source_data_mutated)
string(JSON proposals TYPE "${command_output}" corrected_copy_proposals)
string(JSON copy_requested GET "${command_output}" extension_copy_requested)
if(NOT profile_complete STREQUAL "ON" OR NOT profile_compliant STREQUAL "ON")
    message(FATAL_ERROR "The fully observed example profile was not reported compliant: ${command_output}")
endif()
if(NOT source_mutated STREQUAL "OFF" OR NOT proposals STREQUAL "ARRAY" OR
   NOT copy_requested STREQUAL "OFF")
    message(FATAL_ERROR "Upload Doctor did not preserve the source or report its copy state: ${command_output}")
endif()
string(JSON caller_copy_note GET "${command_output}" correction_note)
string(FIND "${caller_copy_note}" "Caller-facts manifests are read-only" caller_note_found)
if(caller_note_found EQUAL -1)
    message(FATAL_ERROR "Upload Doctor did not disclose that caller-facts manifests are read-only: ${command_output}")
endif()

set(local_manifest "${NUDGLET_SOURCE_DIR}/examples/upload-doctor-local-inspection-profile.json")
set(local_file "${NUDGLET_SOURCE_DIR}/docs/UPLOAD_DOCTOR.md")
execute_process(
    COMMAND "${NUDGLET_CLI}" upload check --manifest "${local_manifest}" --file "${local_file}" --json
    RESULT_VARIABLE local_command_status
    OUTPUT_VARIABLE local_command_output
    ERROR_VARIABLE local_command_error
)
if(NOT local_command_status EQUAL 0)
    message(FATAL_ERROR "Expected bounded local-file inspection to satisfy its profile, got ${local_command_status}: ${local_command_error}")
endif()
string(JSON local_profile_complete GET "${local_command_output}" profile_checks_complete)
string(JSON local_profile_compliant GET "${local_command_output}" profile_compliant)
if(NOT local_profile_complete STREQUAL "ON" OR NOT local_profile_compliant STREQUAL "ON")
    message(FATAL_ERROR "Local-file inspection did not report the expected profile result: ${local_command_output}")
endif()

set(copy_manifest "${TEST_DIRECTORY}/extension-copy-profile.json")
set(copy_source "${TEST_DIRECTORY}/plain-text.md")
set(copy_output "${TEST_DIRECTORY}/plain-text.txt")
file(REMOVE "${copy_manifest}" "${copy_source}" "${copy_output}")
file(WRITE "${copy_manifest}"
    "{\n  \"profile\": {\n    \"profile_id\": \"verified-text-extension\",\n    \"allowed_extensions\": [\".txt\"],\n    \"allowed_signatures\": [\"plain_text\"],\n    \"maximum_file_size_bytes\": 1024\n  }\n}\n")
file(WRITE "${copy_source}" "Exact bytes remain unchanged.\n")
file(SHA256 "${copy_source}" copy_source_hash_before)
execute_process(
    COMMAND "${NUDGLET_CLI}" upload check --manifest "${copy_manifest}" --file "${copy_source}"
        --extension-copy "${copy_output}" --json
    RESULT_VARIABLE copy_status
    OUTPUT_VARIABLE copy_output_json
    ERROR_VARIABLE copy_error
)
if(NOT copy_status EQUAL 1)
    message(FATAL_ERROR "Upload Doctor should report the source's extension mismatch while creating its compliant copy, got ${copy_status}: ${copy_error}\n${copy_output_json}")
endif()
string(JSON copy_created GET "${copy_output_json}" extension_copy_created)
string(JSON copy_verified GET "${copy_output_json}" extension_copy readback_matches_verified)
if(NOT copy_created STREQUAL "ON" OR NOT copy_verified STREQUAL "ON" OR NOT EXISTS "${copy_output}")
    message(FATAL_ERROR "Upload Doctor did not report and publish the verified extension copy: ${copy_output_json}")
endif()
file(SHA256 "${copy_source}" copy_source_hash_after)
if(NOT copy_source_hash_before STREQUAL copy_source_hash_after)
    message(FATAL_ERROR "Upload Doctor changed the explicitly selected source file.")
endif()
file(SHA256 "${copy_output}" copy_output_hash_before)
execute_process(
    COMMAND "${NUDGLET_CLI}" upload check --manifest "${copy_manifest}" --file "${copy_source}"
        --extension-copy "${copy_output}" --json
    RESULT_VARIABLE overwrite_status
    OUTPUT_VARIABLE overwrite_output
    ERROR_VARIABLE overwrite_error
)
if(NOT overwrite_status EQUAL 2)
    message(FATAL_ERROR "Upload Doctor replaced an existing extension-copy destination: ${overwrite_status}\n${overwrite_error}\n${overwrite_output}")
endif()
file(SHA256 "${copy_output}" copy_output_hash_after)
if(NOT copy_output_hash_before STREQUAL copy_output_hash_after)
    message(FATAL_ERROR "Upload Doctor changed an existing extension-copy destination.")
endif()
