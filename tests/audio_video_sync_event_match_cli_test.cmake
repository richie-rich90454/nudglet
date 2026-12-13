# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
execute_process(COMMAND "${NUDGLET_CLI}" media sync-auto --help
    RESULT_VARIABLE help_result OUTPUT_VARIABLE help_output ERROR_VARIABLE help_error)
if(NOT help_result EQUAL 0)
    message(FATAL_ERROR "Automatic media synchronization help failed: ${help_error}")
endif()
if(NOT help_output MATCHES "--audio" OR NOT help_output MATCHES "--video" OR
   NOT help_output MATCHES "--sample-interval-ms" OR NOT help_output MATCHES "--json")
    message(FATAL_ERROR "Automatic media synchronization options are missing from help")
endif()

set(private_audio "${TEST_DIRECTORY}/PRIVATE_AUDIO_FILENAME_MARKER.wav")
set(private_video "${TEST_DIRECTORY}/PRIVATE_VIDEO_FILENAME_MARKER.mkv")
execute_process(COMMAND "${NUDGLET_CLI}" media sync-auto --audio "${private_audio}"
    --video "${private_video}" --json
    RESULT_VARIABLE missing_result OUTPUT_VARIABLE missing_output ERROR_VARIABLE missing_error)
if(missing_result EQUAL 0)
    message(FATAL_ERROR "A nonexistent explicit audio source was accepted")
endif()
set(combined_output "${missing_output}${missing_error}")
if(combined_output MATCHES "PRIVATE_AUDIO_FILENAME_MARKER" OR
   combined_output MATCHES "PRIVATE_VIDEO_FILENAME_MARKER")
    message(FATAL_ERROR "Automatic synchronization output disclosed an input file name")
endif()
if(NOT missing_output MATCHES "not_found" OR
   NOT missing_output MATCHES "source_paths_included")
    message(FATAL_ERROR "The privacy-safe JSON input failure report was not emitted")
endif()
