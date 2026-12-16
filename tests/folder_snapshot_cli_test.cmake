# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/before/subdir" "${TEST_DIRECTORY}/after/subdir")

set(before_root "${TEST_DIRECTORY}/before")
set(after_root "${TEST_DIRECTORY}/after")
set(before_file "${before_root}/subdir/record.txt")
set(after_file "${after_root}/subdir/record.txt")
set(manifest_file "${TEST_DIRECTORY}/before.snapshot.json")
set(existing_manifest "${TEST_DIRECTORY}/existing.snapshot.json")
set(in_tree_manifest "${before_root}/inside.snapshot.json")
set(before_text "first snapshot bytes\n")
set(after_text "updated snapshot bytes\n")
file(WRITE "${before_file}" "${before_text}")
file(WRITE "${after_file}" "${after_text}")
file(WRITE "${after_root}/added.txt" "new entry\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" files snapshot "${before_root}"
        --sha256 --manifest-output "${manifest_file}" --json
    RESULT_VARIABLE snapshot_result
    OUTPUT_VARIABLE snapshot_output
    ERROR_VARIABLE snapshot_error
)
if(NOT snapshot_result EQUAL 0 OR NOT EXISTS "${manifest_file}")
    message(FATAL_ERROR "A bounded checksummed snapshot should create an explicit outside-tree manifest (${snapshot_result}).\n${snapshot_output}\n${snapshot_error}")
endif()
string(JSON manifest_format ERROR_VARIABLE format_error GET "${snapshot_output}" format)
string(JSON snapshot_entries ERROR_VARIABLE entries_error LENGTH "${snapshot_output}" payload entries)
if(format_error OR entries_error OR NOT manifest_format STREQUAL "nudglet.folder-snapshot")
    message(FATAL_ERROR "Snapshot JSON should be the canonical versioned folder manifest.\n${snapshot_output}")
endif()
if(snapshot_entries LESS 2)
    message(FATAL_ERROR "The snapshot should include the nested directory and file entries.\n${snapshot_output}")
endif()
string(JSON first_sha ERROR_VARIABLE sha_error GET "${snapshot_output}" payload entries 1 sha256)
if(sha_error)
    string(JSON first_sha ERROR_VARIABLE sha_error GET "${snapshot_output}" payload entries 0 sha256)
endif()
if(sha_error OR NOT first_sha MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "--sha256 should place a checksum in the manifest.\n${snapshot_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files snapshot-compare "${manifest_file}" "${after_root}"
        --before-manifest --sha256 --json
    RESULT_VARIABLE compare_result
    OUTPUT_VARIABLE compare_output
    ERROR_VARIABLE compare_error
)
if(NOT compare_result EQUAL 1)
    message(FATAL_ERROR "Comparing a saved manifest to a live folder should report changes (${compare_result}).\n${compare_output}\n${compare_error}")
endif()
string(JSON added_count ERROR_VARIABLE added_error GET "${compare_output}" added_count)
string(JSON changed_count ERROR_VARIABLE changed_error GET "${compare_output}" changed_count)
if(added_error OR changed_error OR added_count LESS 1 OR changed_count LESS 1)
    message(FATAL_ERROR "Manifest comparison should report the added file and changed content.\n${compare_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files snapshot-compare "${manifest_file}" "${manifest_file}"
        --before-manifest --after-manifest --json
    RESULT_VARIABLE same_result
    OUTPUT_VARIABLE same_output
    ERROR_VARIABLE same_error
)
string(FIND "${same_output}" "\"changes\": []" same_changes_position)
if(NOT same_result EQUAL 0 OR NOT same_changes_position GREATER_EQUAL 0)
    message(FATAL_ERROR "A saved manifest compared with itself should have no differences (${same_result}).\n${same_output}\n${same_error}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files snapshot "${before_root}"
        --manifest-output "${in_tree_manifest}" --json
    RESULT_VARIABLE in_tree_result
    OUTPUT_VARIABLE in_tree_output
    ERROR_VARIABLE in_tree_error
)
if(NOT in_tree_result EQUAL 2 OR EXISTS "${in_tree_manifest}")
    message(FATAL_ERROR "Manifest creation must reject paths inside the scanned source tree (${in_tree_result}).\n${in_tree_output}\n${in_tree_error}")
endif()

file(WRITE "${existing_manifest}" "preserve-existing-output")
execute_process(
    COMMAND "${NUDGLET_CLI}" files snapshot "${before_root}"
        --manifest-output "${existing_manifest}" --json
    RESULT_VARIABLE existing_result
    OUTPUT_VARIABLE existing_output
    ERROR_VARIABLE existing_error
)
file(READ "${existing_manifest}" existing_text)
if(NOT existing_result EQUAL 2 OR NOT existing_text STREQUAL "preserve-existing-output")
    message(FATAL_ERROR "Manifest creation must refuse replacement and preserve existing bytes (${existing_result}).\n${existing_output}\n${existing_error}")
endif()

file(READ "${before_file}" before_after)
file(READ "${after_file}" after_after)
if(NOT EXISTS "${before_file}" OR NOT EXISTS "${after_file}" OR
   NOT "${before_after}" STREQUAL "${before_text}" OR NOT "${after_after}" STREQUAL "${after_text}")
    message(FATAL_ERROR "Snapshot and comparison workflows must preserve their source-file bytes.")
endif()
