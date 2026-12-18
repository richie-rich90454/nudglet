if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(reference_file "${TEST_DIRECTORY}/reference.ppm")
set(comparison_file "${TEST_DIRECTORY}/comparison.ppm")
set(reference_text_file "${TEST_DIRECTORY}/reference.txt")
set(comparison_text_file "${TEST_DIRECTORY}/comparison.txt")
set(output_file "${TEST_DIRECTORY}/affine-preview.ppm")
file(REMOVE "${reference_file}" "${comparison_file}" "${reference_text_file}"
    "${comparison_text_file}" "${output_file}")

# Space-separated header fields and a first pixel above the whitespace range keep the raster
# byte-exact: CMake file(WRITE) runs in text mode on Windows and rewrites every LF to CRLF,
# which would shift the binary PPM payload that follows the header.
string(ASCII 33 41 49 57 65 73 81 89 97 105 113 121 reference_pixels)
string(ASCII 37 45 53 61 69 77 85 93 101 109 117 125 comparison_pixels)
file(WRITE "${reference_file}" "P6 2 2 255 ${reference_pixels}")
file(WRITE "${comparison_file}" "P6 2 2 255 ${comparison_pixels}")
file(WRITE "${reference_text_file}" "alpha\nbeta\n")
file(WRITE "${comparison_text_file}" "alpha\ngamma\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" image difference "${reference_file}" "${comparison_file}"
        --output "${output_file}" --alignment affine --affine 1 0 0 0 1 0
        --reference-text "${reference_text_file}" --comparison-text "${comparison_text_file}" --json
    RESULT_VARIABLE comparison_result
    OUTPUT_VARIABLE comparison_output
    ERROR_VARIABLE comparison_error
)
if(NOT "${comparison_result}" STREQUAL "1")
    message(FATAL_ERROR
        "Affine comparison should produce a review-required report (exit 1).\n${comparison_output}\n${comparison_error}")
endif()
if(NOT EXISTS "${output_file}")
    message(FATAL_ERROR "Affine comparison did not create the requested PPM preview.")
endif()
string(FIND "${comparison_output}" "\"alignment_mode\": \"supplied_affine\"" alignment_offset)
string(FIND "${comparison_output}" "\"alignment_review_required\": true" review_offset)
string(FIND "${comparison_output}" "\"exact_text_match\": false" text_diff_offset)
string(FIND "${comparison_output}" "\"matched_line_count\": 1" matched_line_offset)
string(FIND "${comparison_output}" "alpha" leaked_text_offset)
if(alignment_offset EQUAL -1 OR review_offset EQUAL -1 OR text_diff_offset EQUAL -1 OR
   matched_line_offset EQUAL -1 OR NOT leaked_text_offset EQUAL -1)
    message(FATAL_ERROR
        "Affine/text comparison omitted review metrics or disclosed text values.\n${comparison_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image difference "${reference_file}" "${comparison_file}"
        --output "${TEST_DIRECTORY}/bad-affine-preview.ppm" --alignment identity --affine 1 0 0 0 1 0 --json
    RESULT_VARIABLE invalid_result
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
)
if(NOT "${invalid_result}" STREQUAL "2" OR
   NOT "${invalid_output}" MATCHES "invalid_input" OR
   NOT "${invalid_output}" MATCHES "--affine is available only")
    message(FATAL_ERROR
        "The CLI must reject affine values without affine alignment.\n${invalid_output}\n${invalid_error}")
endif()
