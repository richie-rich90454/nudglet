# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(source_file "${TEST_DIRECTORY}/source.srt")
set(corrected_file "${TEST_DIRECTORY}/corrected.srt")
set(existing_file "${TEST_DIRECTORY}/existing.srt")
set(private_text "Sensitive subtitle line")
set(source_text "7\n00:00:01,5 --> 00:00:02,000\n${private_text}\n")
file(WRITE "${source_file}" "${source_text}")
# file(WRITE) runs in text mode, so on Windows every LF is stored as CRLF.
# Capture the bytes actually written and compare against those, not the string.
file(READ "${source_file}" source_text)

execute_process(
    COMMAND "${NUDGLET_CLI}" media subtitle-repair "${source_file}" --json
    RESULT_VARIABLE report_result
    OUTPUT_VARIABLE report_output
    ERROR_VARIABLE report_error
)
if(NOT report_result EQUAL 1 OR
   NOT report_output MATCHES "\"detected_encoding\": \"[Uu][Tt][Ff]-8\"" OR
   NOT report_output MATCHES "\"output_path\": null" OR
   report_output MATCHES "${private_text}")
    message(FATAL_ERROR "Default JSON diagnostics should omit subtitle text and remain preview-only (${report_result}).\n${report_output}\n${report_error}")
endif()
if(EXISTS "${corrected_file}")
    message(FATAL_ERROR "Preview-only subtitle repair created an output file.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media subtitle-repair "${source_file}"
        --include-preview --json
    RESULT_VARIABLE preview_result
    OUTPUT_VARIABLE preview_output
    ERROR_VARIABLE preview_error
)
if(NOT preview_result EQUAL 1 OR
   NOT preview_output MATCHES "\"output_preview\"" OR
   NOT preview_output MATCHES "${private_text}")
    message(FATAL_ERROR "Explicit preview inclusion should return a normalized UTF-8 subtitle preview (${preview_result}).\n${preview_output}\n${preview_error}")
endif()
string(JSON preview_text ERROR_VARIABLE preview_json_error GET "${preview_output}" output_preview)
if(preview_json_error)
    message(FATAL_ERROR "Explicit preview output should contain valid JSON subtitle text.\n${preview_output}")
endif()
set(expected_preview "1\n00:00:01,500 --> 00:00:02,000")
string(FIND "${preview_text}" "${expected_preview}" preview_position)
if(preview_position EQUAL -1)
    message(FATAL_ERROR "Explicit preview inclusion should return normalized UTF-8 subtitle text.\n${preview_text}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media subtitle-repair "${source_file}"
        --output "${corrected_file}" --json
    RESULT_VARIABLE write_result
    OUTPUT_VARIABLE write_output
    ERROR_VARIABLE write_error
)
if(NOT write_result EQUAL 1 OR NOT EXISTS "${corrected_file}")
    message(FATAL_ERROR "Subtitle repair should write only to an explicitly chosen new path (${write_result}).\n${write_output}\n${write_error}")
endif()
file(READ "${corrected_file}" corrected_text)
set(expected_corrected "1\n00:00:01,500 --> 00:00:02,000\nSensitive subtitle line")
string(FIND "${corrected_text}" "${expected_corrected}" corrected_position)
if(corrected_position EQUAL -1)
    message(FATAL_ERROR "The corrected SRT should normalize numbering, timestamp formatting, and UTF-8 output.\n${corrected_text}")
endif()
file(READ "${source_file}" source_after)
if(NOT "${source_after}" STREQUAL "${source_text}")
    message(FATAL_ERROR "Subtitle repair changed the source file.")
endif()

file(WRITE "${existing_file}" "preserve-this-output")
execute_process(
    COMMAND "${NUDGLET_CLI}" media subtitle-repair "${source_file}"
        --output "${existing_file}" --json
    RESULT_VARIABLE existing_result
    OUTPUT_VARIABLE existing_output
    ERROR_VARIABLE existing_error
)
file(READ "${existing_file}" existing_after)
if(NOT existing_result EQUAL 2 OR NOT "${existing_after}" STREQUAL "preserve-this-output")
    message(FATAL_ERROR "Subtitle repair must refuse and preserve an existing output (${existing_result}).\n${existing_output}\n${existing_error}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media subtitle-repair "${source_file}"
        --max-input-bytes 4 --json
    RESULT_VARIABLE bound_result
    OUTPUT_VARIABLE bound_output
    ERROR_VARIABLE bound_error
)
if(NOT bound_result EQUAL 2 OR NOT bound_output MATCHES "\"error\"")
    message(FATAL_ERROR "Subtitle repair should reject input above the caller's byte bound (${bound_result}).\n${bound_output}\n${bound_error}")
endif()
