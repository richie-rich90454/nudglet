# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED ARCHIVE_FIXTURE OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI, ARCHIVE_FIXTURE, and TEST_DIRECTORY are required")
endif()
file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
execute_process(COMMAND "${ARCHIVE_FIXTURE}" "${TEST_DIRECTORY}"
    RESULT_VARIABLE fixture_result)
if(NOT fixture_result EQUAL 0)
    message(FATAL_ERROR "Could not create the bounded archive fixture")
endif()
execute_process(COMMAND "${NUDGLET_CLI}" archive preflight
    --file "${TEST_DIRECTORY}/inspection.tar" --json
    RESULT_VARIABLE preflight_result OUTPUT_VARIABLE preflight_output ERROR_VARIABLE preflight_error)
if(NOT preflight_result EQUAL 0)
    message(FATAL_ERROR "Archive safety preflight failed: ${preflight_error}")
endif()
if(NOT preflight_output MATCHES "\"safe_to_extract\"[ \t]*:[ \t]*true")
    message(FATAL_ERROR "Preflight did not report the expected safe fixture disposition")
endif()
if(NOT preflight_output MATCHES "\"entries_scanned\"[ \t]*:[ \t]*1")
    message(FATAL_ERROR "Preflight did not report the fixture entry count")
endif()
