# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(source_file "${TEST_DIRECTORY}/source.srt")
set(corrected_file "${TEST_DIRECTORY}/corrected.srt")
set(existing_file "${TEST_DIRECTORY}/existing.srt")
set(vtt_source "${TEST_DIRECTORY}/source.vtt")
set(vtt_corrected "${TEST_DIRECTORY}/corrected.vtt")
set(oversized_output "${TEST_DIRECTORY}/oversized.srt")

set(source_text "1\n00:00:01,000 --> 00:00:02,000\nFirst cue\n\n2\n00:00:03,000 --> 00:00:04,000\nSecond cue\n")
file(WRITE "${source_file}" "${source_text}")
# file(WRITE) runs in text mode: "\n" becomes CRLF on Windows. Read back the exact bytes written
# so the "source unchanged" checks compare like with like on every platform.
file(READ "${source_file}" source_written)

execute_process(
    COMMAND "${NUDGLET_CLI}" media subtitle-sync "${source_file}"
        --transform offset --offset-ms 1000 --json --include-preview
    RESULT_VARIABLE preview_result
    OUTPUT_VARIABLE preview_output
    ERROR_VARIABLE preview_error
)
if(NOT preview_result EQUAL 0 OR
   NOT preview_output MATCHES "\"preview_available\": true" OR
   NOT preview_output MATCHES "\"output_path\": null" OR
   NOT preview_output MATCHES "00:00:02,000 --> 00:00:03,000")
    message(FATAL_ERROR "Subtitle synchronization should return a bounded preview without writing a file (${preview_result}).\n${preview_output}\n${preview_error}")
endif()
if(EXISTS "${corrected_file}")
    message(FATAL_ERROR "A preview-only invocation wrote an output file without --output.")
endif()
file(READ "${source_file}" source_after_preview)
if(NOT "${source_after_preview}" STREQUAL "${source_written}")
    message(FATAL_ERROR "Preview-only subtitle synchronization changed the source file.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media subtitle-sync "${source_file}"
        --transform offset --offset-ms 1000 --output "${corrected_file}" --json
    RESULT_VARIABLE write_result
    OUTPUT_VARIABLE write_output
    ERROR_VARIABLE write_error
)
if(NOT write_result EQUAL 0 OR NOT EXISTS "${corrected_file}")
    message(FATAL_ERROR "Subtitle synchronization should export a new corrected file (${write_result}).\n${write_output}\n${write_error}")
endif()
file(READ "${corrected_file}" corrected_text)
if(NOT corrected_text MATCHES "00:00:02,000 --> 00:00:03,000" OR
   NOT corrected_text MATCHES "First cue" OR
   NOT corrected_text MATCHES "00:00:04,000 --> 00:00:05,000" OR
   NOT corrected_text MATCHES "Second cue")
    message(FATAL_ERROR "The exported SRT should contain corrected times and preserve cue payloads.\n${corrected_text}")
endif()

file(WRITE "${existing_file}" "keep-existing-output")
execute_process(
    COMMAND "${NUDGLET_CLI}" media subtitle-sync "${source_file}"
        --transform offset --offset-ms 1000 --output "${existing_file}" --json
    RESULT_VARIABLE existing_result
    OUTPUT_VARIABLE existing_output
    ERROR_VARIABLE existing_error
)
if(NOT existing_result EQUAL 2)
    message(FATAL_ERROR "Subtitle export should refuse an existing path (${existing_result}).\n${existing_output}\n${existing_error}")
endif()
file(READ "${existing_file}" existing_after)
if(NOT "${existing_after}" STREQUAL "keep-existing-output")
    message(FATAL_ERROR "Refusing an existing output path must preserve its contents.")
endif()

set(vtt_text "WEBVTT\n\nchapter-a\n00:00:02.000 --> 00:00:04.000 align:start\nVTT cue\n")
file(WRITE "${vtt_source}" "${vtt_text}")
execute_process(
    COMMAND "${NUDGLET_CLI}" media subtitle-sync "${vtt_source}"
        --format vtt --transform fps --source-fps 25/1 --target-fps 50/1
        --output "${vtt_corrected}" --json
    RESULT_VARIABLE vtt_result
    OUTPUT_VARIABLE vtt_output
    ERROR_VARIABLE vtt_error
)
if(NOT vtt_result EQUAL 0 OR NOT EXISTS "${vtt_corrected}")
    message(FATAL_ERROR "WebVTT frame-rate conversion should export a new preview (${vtt_result}).\n${vtt_output}\n${vtt_error}")
endif()
file(READ "${vtt_corrected}" vtt_corrected_text)
if(NOT vtt_corrected_text MATCHES "WEBVTT" OR
   NOT vtt_corrected_text MATCHES "chapter-a" OR
   NOT vtt_corrected_text MATCHES "00:00:01.000 --> 00:00:02.000 align:start" OR
   NOT vtt_corrected_text MATCHES "VTT cue")
    message(FATAL_ERROR "The exported WebVTT should preserve header, identifier, settings, and text while correcting times.\n${vtt_corrected_text}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media subtitle-sync "${source_file}"
        --audio-duration-ms 12000 --video-duration-ms 11900
        --sample 1000:1250:1100 --sample 5000:5500:5200 --json
    RESULT_VARIABLE suggestions_result
    OUTPUT_VARIABLE suggestions_output
    ERROR_VARIABLE suggestions_error
)
if(NOT suggestions_result EQUAL 0 OR
   NOT suggestions_output MATCHES "\"suggested_offset_ms\": 375" OR
   NOT suggestions_output MATCHES "\"suggested_offset_ms\": 150")
    message(FATAL_ERROR "Caller-supplied audio/video samples should produce timing suggestions only (${suggestions_result}).\n${suggestions_output}\n${suggestions_error}")
endif()
file(READ "${source_file}" source_after_suggestions)
if(NOT "${source_after_suggestions}" STREQUAL "${source_written}")
    message(FATAL_ERROR "Timing suggestions should not modify the subtitle source.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media subtitle-sync "${source_file}"
        --transform offset --offset-ms 1000 --max-output-bytes 8
        --output "${oversized_output}" --json
    RESULT_VARIABLE bounded_result
    OUTPUT_VARIABLE bounded_output
    ERROR_VARIABLE bounded_error
)
if(NOT bounded_result EQUAL 2 OR EXISTS "${oversized_output}")
    message(FATAL_ERROR "An unavailable bounded preview must not create an output file (${bounded_result}).\n${bounded_output}\n${bounded_error}")
endif()
