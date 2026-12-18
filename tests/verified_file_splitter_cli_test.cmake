# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/chunks")

set(source_file "${TEST_DIRECTORY}/source.bin")
set(joined_file "${TEST_DIRECTORY}/joined.bin")
set(existing_file "${TEST_DIRECTORY}/existing.bin")
set(tampered_file "${TEST_DIRECTORY}/must-not-exist.bin")
set(source_text "Verified chunk transfer workflow with stable bytes.")
file(WRITE "${source_file}" "${source_text}")

execute_process(
    COMMAND "${NUDGLET_CLI}" files split "${source_file}"
        --output-dir "${TEST_DIRECTORY}/chunks" --chunk-size 9 --json
    RESULT_VARIABLE split_result
    OUTPUT_VARIABLE split_output
    ERROR_VARIABLE split_error
)
if(NOT split_result EQUAL 0)
    message(FATAL_ERROR "A bounded split should create verified chunks and a manifest (${split_result}).\n${split_output}\n${split_error}")
endif()
string(JSON chunk_count ERROR_VARIABLE split_json_error GET "${split_output}" chunk_count)
string(JSON manifest_path ERROR_VARIABLE manifest_json_error GET "${split_output}" manifest_path)
string(JSON original_hash ERROR_VARIABLE hash_json_error GET "${split_output}" original_sha256)
if(split_json_error OR manifest_json_error OR hash_json_error)
    message(FATAL_ERROR "The split report should contain a parseable manifest summary.\n${split_output}")
endif()
string(LENGTH "${original_hash}" original_hash_length)
if(chunk_count LESS 2 OR NOT original_hash_length EQUAL 64 OR
   NOT original_hash MATCHES "^[0-9a-f]+$" OR NOT EXISTS "${manifest_path}")
    message(FATAL_ERROR "The split report should contain a manifest, multiple chunks, and a full SHA-256.\n${split_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files join --manifest "${manifest_path}"
        --output "${joined_file}" --json
    RESULT_VARIABLE join_result
    OUTPUT_VARIABLE join_output
    ERROR_VARIABLE join_error
)
if(NOT join_result EQUAL 0 OR NOT EXISTS "${joined_file}" OR
   NOT join_output MATCHES "\"verified\": true")
    message(FATAL_ERROR "A valid manifest should reconstruct to a new verified output (${join_result}).\n${join_output}\n${join_error}")
endif()
file(READ "${joined_file}" joined_text)
if(NOT "${joined_text}" STREQUAL "${source_text}")
    message(FATAL_ERROR "The verified join should reconstruct the exact original bytes.")
endif()

file(WRITE "${existing_file}" "keep-existing-destination")
execute_process(
    COMMAND "${NUDGLET_CLI}" files join --manifest "${manifest_path}"
        --output "${existing_file}" --json
    RESULT_VARIABLE existing_result
    OUTPUT_VARIABLE existing_output
    ERROR_VARIABLE existing_error
)
file(READ "${existing_file}" existing_text)
if(NOT existing_result EQUAL 2 OR NOT "${existing_text}" STREQUAL "keep-existing-destination")
    message(FATAL_ERROR "Join must reject and preserve an existing destination (${existing_result}).\n${existing_output}\n${existing_error}")
endif()

string(JSON first_chunk_id ERROR_VARIABLE chunk_json_error GET "${split_output}" chunks 0 id)
if(chunk_json_error)
    message(FATAL_ERROR "The split output should identify its first chunk.\n${split_output}")
endif()
string(LENGTH "${first_chunk_id}" first_chunk_id_length)
if(NOT first_chunk_id_length EQUAL 64 OR NOT first_chunk_id MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "The split output should identify its first chunk with a SHA-256 ID.\n${split_output}")
endif()
file(WRITE "${TEST_DIRECTORY}/chunks/chunk-${first_chunk_id}.part" "tampered chunk")
execute_process(
    COMMAND "${NUDGLET_CLI}" files join --manifest "${manifest_path}"
        --output "${tampered_file}" --json
    RESULT_VARIABLE tampered_result
    OUTPUT_VARIABLE tampered_output
    ERROR_VARIABLE tampered_error
)
if(NOT tampered_result EQUAL 2 OR EXISTS "${tampered_file}")
    message(FATAL_ERROR "Join must reject a tampered chunk before creating the output (${tampered_result}).\n${tampered_output}\n${tampered_error}")
endif()
if(NOT EXISTS "${source_file}" OR NOT EXISTS "${manifest_path}")
    message(FATAL_ERROR "Split/join workflows must preserve the source and manifest.")
endif()
