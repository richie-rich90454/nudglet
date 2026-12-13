# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED ARCHIVE_FIXTURE OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI, ARCHIVE_FIXTURE, and TEST_DIRECTORY are required")
endif()
file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}" "${TEST_DIRECTORY}/output")
execute_process(COMMAND "${ARCHIVE_FIXTURE}" "${TEST_DIRECTORY}"
    RESULT_VARIABLE fixture_result)
if(NOT fixture_result EQUAL 0)
    message(FATAL_ERROR "Could not create the bounded archive fixture")
endif()
execute_process(COMMAND "${NUDGLET_CLI}" archive inspect --file "${TEST_DIRECTORY}/inspection.tar" --json
    RESULT_VARIABLE inspect_result OUTPUT_VARIABLE inspect_output ERROR_VARIABLE inspect_error)
if(NOT inspect_result EQUAL 0)
    message(FATAL_ERROR "Archive inspection failed: ${inspect_error}")
endif()
if(NOT inspect_output MATCHES "folder/note.txt" OR NOT inspect_output MATCHES "safe_relative_path")
    message(FATAL_ERROR "Archive inspection did not report the expected safe member")
endif()
execute_process(COMMAND "${NUDGLET_CLI}" archive extract --file "${TEST_DIRECTORY}/inspection.tar"
    --destination "${TEST_DIRECTORY}/output" --entry 0 --json
    RESULT_VARIABLE extract_result OUTPUT_VARIABLE extract_output ERROR_VARIABLE extract_error)
if(NOT extract_result EQUAL 0)
    message(FATAL_ERROR "Archive extraction failed: ${extract_error}")
endif()
if(NOT EXISTS "${TEST_DIRECTORY}/output/folder/note.txt")
    message(FATAL_ERROR "Selected safe archive member was not written")
endif()
file(READ "${TEST_DIRECTORY}/output/folder/note.txt" extracted_content)
if(NOT extracted_content STREQUAL "safe content")
    message(FATAL_ERROR "Extracted member bytes did not match the expected content")
endif()
execute_process(COMMAND "${NUDGLET_CLI}" archive extract --file "${TEST_DIRECTORY}/inspection.tar"
    --destination "${TEST_DIRECTORY}/output" --entry 0 --json
    RESULT_VARIABLE repeated_result OUTPUT_VARIABLE repeated_output ERROR_VARIABLE repeated_error)
if(repeated_result EQUAL 0)
    message(FATAL_ERROR "Archive extraction unexpectedly replaced an existing output")
endif()
