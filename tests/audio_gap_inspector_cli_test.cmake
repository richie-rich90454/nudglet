# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED AUDIO_GAP_FIXTURE OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI, AUDIO_GAP_FIXTURE, and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(source_path "${TEST_DIRECTORY}/selected-private-audio-source.wav")
set(trimmed_path "${TEST_DIRECTORY}/trimmed-audio.wav")
execute_process(
    COMMAND "${AUDIO_GAP_FIXTURE}" --wave "${source_path}"
    RESULT_VARIABLE fixture_result
    OUTPUT_VARIABLE fixture_output
    ERROR_VARIABLE fixture_error
)
if(NOT fixture_result EQUAL 0 OR NOT EXISTS "${source_path}")
    message(FATAL_ERROR "The deterministic PCM WAVE fixture could not be created (${fixture_result}): ${fixture_error}\n${fixture_output}")
endif()
file(SHA256 "${source_path}" source_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" media audio-gaps --help
    RESULT_VARIABLE help_result
    OUTPUT_VARIABLE help_output
    ERROR_VARIABLE help_error
)
string(FIND "${help_output}${help_error}" "--trim-output" trim_help_position)
string(FIND "${help_output}${help_error}" "FFmpeg" ffmpeg_help_position)
if(NOT help_result EQUAL 0 OR trim_help_position LESS 0 OR ffmpeg_help_position LESS 0)
    message(FATAL_ERROR "Audio gap help should describe trim output and linked media support (${help_result}): ${help_error}\n${help_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media audio-gaps "${source_path}" --json
    RESULT_VARIABLE inspect_result
    OUTPUT_VARIABLE inspect_output
    ERROR_VARIABLE inspect_error
)
if(NOT inspect_result EQUAL 1)
    message(FATAL_ERROR "The selected WAV should produce a complete report with silence findings (exit 1), got ${inspect_result}: ${inspect_error}\n${inspect_output}")
endif()
string(JSON inspect_container ERROR_VARIABLE inspect_json_error GET "${inspect_output}" container)
string(JSON decoded_from_media ERROR_VARIABLE inspect_json_error GET "${inspect_output}" decoded_from_media)
string(JSON trim_supported ERROR_VARIABLE inspect_json_error GET "${inspect_output}" trim_output_supported)
string(JSON sample_rate ERROR_VARIABLE inspect_json_error GET "${inspect_output}" sample_rate_hz)
string(JSON frame_count ERROR_VARIABLE inspect_json_error GET "${inspect_output}" frame_count)
string(JSON finding_count ERROR_VARIABLE inspect_json_error LENGTH "${inspect_output}" findings)
string(JSON trim_start ERROR_VARIABLE inspect_json_error GET "${inspect_output}" trim_preview retained_start_frame)
string(JSON trim_end ERROR_VARIABLE inspect_json_error GET "${inspect_output}" trim_preview retained_end_frame)
string(FIND "${inspect_output}" "selected-private-audio-source.wav" source_name_in_report)
string(FIND "${inspect_output}" "source_sha256" digest_in_report)
string(FIND "${inspect_output}" "input_bytes" raw_size_in_report)
if(inspect_json_error OR NOT inspect_container STREQUAL "RIFF/WAVE" OR
   NOT decoded_from_media STREQUAL "OFF" OR NOT trim_supported STREQUAL "ON" OR
   NOT sample_rate EQUAL 8000 OR NOT frame_count EQUAL 12800 OR
   finding_count LESS 2 OR NOT trim_start EQUAL 3200 OR NOT trim_end EQUAL 9600 OR
   NOT source_name_in_report EQUAL -1 OR NOT digest_in_report EQUAL -1 OR NOT raw_size_in_report EQUAL -1)
    message(FATAL_ERROR "The WAV JSON should contain bounded source facts, silence findings, and no local path or digest (${inspect_json_error}):\n${inspect_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media audio-gaps "${source_path}" --max-input-bytes 64 --json
    RESULT_VARIABLE bounded_result
    OUTPUT_VARIABLE bounded_output
    ERROR_VARIABLE bounded_error
)
if(NOT bounded_result EQUAL 2)
    message(FATAL_ERROR "The CLI should reject audio exceeding its explicit input-byte bound (${bounded_result}): ${bounded_error}\n${bounded_output}")
endif()
string(JSON bounded_error_code ERROR_VARIABLE bounded_json_error GET "${bounded_output}" error code)
string(FIND "${bounded_output}" "selected-private-audio-source.wav" bounded_source_name_position)
if(bounded_json_error OR NOT bounded_error_code STREQUAL "invalid_input" OR
   NOT bounded_source_name_position EQUAL -1)
    message(FATAL_ERROR "The input-size rejection should be structured and omit the selected path (${bounded_json_error}):\n${bounded_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media audio-gaps "${source_path}" --trim-output "${trimmed_path}" --json
    RESULT_VARIABLE trim_result
    OUTPUT_VARIABLE trim_output
    ERROR_VARIABLE trim_error
)
if(NOT trim_result EQUAL 1 OR NOT EXISTS "${trimmed_path}")
    message(FATAL_ERROR "The supported PCM WAV trim should create a new output while reporting findings (${trim_result}): ${trim_error}\n${trim_output}")
endif()
file(SIZE "${source_path}" original_size)
file(SIZE "${trimmed_path}" trimmed_size)
string(JSON published_trim_path ERROR_VARIABLE trim_json_error GET "${trim_output}" trim_output_path)
file(TO_CMAKE_PATH "${trimmed_path}" expected_trim_path)
if(trim_json_error OR NOT published_trim_path STREQUAL expected_trim_path OR
   trimmed_size LESS 44 OR NOT trimmed_size LESS original_size)
    message(FATAL_ERROR "The trim command should identify and publish a smaller valid WAVE output (${trim_json_error}):\n${trim_output}")
endif()

set(existing_path "${TEST_DIRECTORY}/existing-output.wav")
set(existing_contents "preserve-existing-audio-output")
file(WRITE "${existing_path}" "${existing_contents}")
execute_process(
    COMMAND "${NUDGLET_CLI}" media audio-gaps "${source_path}" --trim-output "${existing_path}" --json
    RESULT_VARIABLE existing_result
    OUTPUT_VARIABLE existing_output
    ERROR_VARIABLE existing_error
)
file(READ "${existing_path}" preserved_contents)
string(JSON existing_error_code ERROR_VARIABLE existing_json_error GET "${existing_output}" error code)
string(FIND "${existing_output}" "already exists" existing_error_position)
if(NOT existing_result EQUAL 2 OR existing_json_error OR
   NOT existing_error_code STREQUAL "invalid_input" OR
   NOT preserved_contents STREQUAL existing_contents OR existing_error_position LESS 0)
    message(FATAL_ERROR "Trim output must fail without replacing an existing file (${existing_result}, ${existing_json_error}): ${existing_error}\n${existing_output}")
endif()

execute_process(
    COMMAND "${AUDIO_GAP_FIXTURE}" --verify-trim "${source_path}" "${trimmed_path}"
    RESULT_VARIABLE verify_trim_result
    OUTPUT_VARIABLE verify_trim_output
    ERROR_VARIABLE verify_trim_error
)
if(NOT verify_trim_result EQUAL 0)
    message(FATAL_ERROR "The trim output should retain exactly the detected program samples and valid RIFF sizes (${verify_trim_result}): ${verify_trim_error}\n${verify_trim_output}")
endif()

file(SHA256 "${source_path}" source_hash_after)
if(NOT source_hash_before STREQUAL source_hash_after)
    message(FATAL_ERROR "Audio analysis and trim export changed the selected source bytes")
endif()

set(flac_path "${TEST_DIRECTORY}/optional-decoded-audio.flac")
execute_process(
    COMMAND "${AUDIO_GAP_FIXTURE}" --flac "${flac_path}"
    RESULT_VARIABLE flac_fixture_result
    OUTPUT_VARIABLE flac_fixture_output
    ERROR_VARIABLE flac_fixture_error
)
if(flac_fixture_result EQUAL 77)
    message(STATUS "Optional decoded-media assertions skipped: linked FFmpeg has no compatible FLAC encoder")
elseif(NOT flac_fixture_result EQUAL 0 OR NOT EXISTS "${flac_path}")
    message(FATAL_ERROR "The linked FFmpeg FLAC fixture failed unexpectedly (${flac_fixture_result}): ${flac_fixture_error}\n${flac_fixture_output}")
else()
    file(SHA256 "${flac_path}" flac_hash_before)
    execute_process(
        COMMAND "${NUDGLET_CLI}" media audio-gaps "${flac_path}" --json
        RESULT_VARIABLE flac_inspect_result
        OUTPUT_VARIABLE flac_inspect_output
        ERROR_VARIABLE flac_inspect_error
    )
    if(NOT flac_inspect_result EQUAL 0 AND NOT flac_inspect_result EQUAL 1)
        message(FATAL_ERROR "The bounded FFmpeg FLAC decode should return a report (${flac_inspect_result}): ${flac_inspect_error}\n${flac_inspect_output}")
    endif()
    string(JSON flac_codec ERROR_VARIABLE flac_json_error GET "${flac_inspect_output}" source_codec)
    string(JSON flac_decoded ERROR_VARIABLE flac_json_error GET "${flac_inspect_output}" decoded_from_media)
    string(JSON flac_trim_supported ERROR_VARIABLE flac_json_error GET "${flac_inspect_output}" trim_output_supported)
    string(JSON flac_frame_count ERROR_VARIABLE flac_json_error GET "${flac_inspect_output}" frame_count)
    string(JSON flac_duration ERROR_VARIABLE flac_json_error GET "${flac_inspect_output}" duration_ms)
    string(FIND "${flac_inspect_output}" "optional-decoded-audio.flac" flac_source_name_position)
    if(flac_json_error OR NOT flac_codec STREQUAL "flac" OR
       NOT flac_decoded STREQUAL "ON" OR NOT flac_trim_supported STREQUAL "OFF" OR
       flac_frame_count GREATER 8000000 OR flac_duration GREATER 600000 OR
       NOT flac_source_name_position EQUAL -1)
        message(FATAL_ERROR "The FFmpeg report should identify bounded decoded FLAC facts without exposing its path (${flac_json_error}):\n${flac_inspect_output}")
    endif()

    set(flac_trim_path "${TEST_DIRECTORY}/must-not-be-written.wav")
    execute_process(
        COMMAND "${NUDGLET_CLI}" media audio-gaps "${flac_path}" --trim-output "${flac_trim_path}" --json
        RESULT_VARIABLE flac_trim_result
        OUTPUT_VARIABLE flac_trim_output
        ERROR_VARIABLE flac_trim_error
    )
    string(JSON flac_trim_error_code ERROR_VARIABLE flac_trim_json_error GET "${flac_trim_output}" error code)
    if(NOT flac_trim_result EQUAL 2 OR flac_trim_json_error OR
       NOT flac_trim_error_code STREQUAL "unsupported" OR EXISTS "${flac_trim_path}")
        message(FATAL_ERROR "Decoded media must fail closed before creating a RIFF/WAVE trim (${flac_trim_result}, ${flac_trim_json_error}): ${flac_trim_error}\n${flac_trim_output}")
    endif()

    execute_process(
        COMMAND "${NUDGLET_CLI}" media audio-gaps "${flac_path}" --max-input-bytes 64 --json
        RESULT_VARIABLE flac_bounded_result
        OUTPUT_VARIABLE flac_bounded_output
        ERROR_VARIABLE flac_bounded_error
    )
    string(JSON flac_bounded_error_code ERROR_VARIABLE flac_bounded_json_error GET "${flac_bounded_output}" error code)
    if(NOT flac_bounded_result EQUAL 2 OR flac_bounded_json_error OR
       NOT flac_bounded_error_code STREQUAL "invalid_input")
        message(FATAL_ERROR "The CLI should enforce its source-byte bound before FFmpeg decoding (${flac_bounded_result}, ${flac_bounded_json_error}): ${flac_bounded_error}\n${flac_bounded_output}")
    endif()
    file(SHA256 "${flac_path}" flac_hash_after)
    if(NOT flac_hash_before STREQUAL flac_hash_after)
        message(FATAL_ERROR "FFmpeg audio analysis or rejected trim changed the encoded source bytes")
    endif()
endif()
