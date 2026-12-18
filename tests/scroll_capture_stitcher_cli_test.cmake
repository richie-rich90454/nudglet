# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
# The capture CLI accepts PNG/JPEG/BMP/TIFF/WebP still images. Exact-byte BMP fixtures are used
# because the scroll-capture fixture executable emits PPM, which the still-image decoder rejects.
get_filename_component(script_directory "${CMAKE_SCRIPT_MODE_FILE}" DIRECTORY)
set(capture_fixture_directory "${script_directory}/fixtures/scroll-capture")
set(first "${capture_fixture_directory}/first.bmp")
set(second "${capture_fixture_directory}/second.bmp")
set(unrelated "${capture_fixture_directory}/unrelated.bmp")
foreach(required_capture IN ITEMS "${first}" "${second}" "${unrelated}")
    if(NOT EXISTS "${required_capture}")
        message(FATAL_ERROR "The scrolling-capture fixture ${required_capture} is missing.")
    endif()
endforeach()

set(stitched "${TEST_DIRECTORY}/stitched.ppm")
execute_process(
    COMMAND "${NUDGLET_CLI}" capture stitch "${first}" "${second}" --output "${stitched}" --json
    RESULT_VARIABLE stitch_result
    OUTPUT_VARIABLE stitch_report
    ERROR_VARIABLE stitch_error
)
if(NOT stitch_result EQUAL 0 OR NOT EXISTS "${stitched}")
    message(FATAL_ERROR "A matching ordered capture pair should produce a stitched image (${stitch_result}): ${stitch_error}\n${stitch_report}")
endif()
string(JSON review_required GET "${stitch_report}" requires_review)
string(JSON reported_width GET "${stitch_report}" image_width)
string(JSON reported_height GET "${stitch_report}" image_height)
string(JSON vertical_advance GET "${stitch_report}" alignments 0 vertical_advance)
string(JSON output_type TYPE "${stitch_report}" output_path)
if(NOT review_required STREQUAL "OFF" OR NOT reported_width EQUAL 48 OR NOT reported_height EQUAL 150 OR
   NOT vertical_advance EQUAL 54 OR NOT output_type STREQUAL "STRING")
    message(FATAL_ERROR "The successful report should include the expected translation, image geometry, and output path.\n${stitch_report}")
endif()
file(READ "${stitched}" stitched_header LIMIT 64)
if(NOT stitched_header MATCHES "^P6[ \t\r\n]+48[ \t\r\n]+150[ \t\r\n]+255")
    message(FATAL_ERROR "The stitched file should be a P6 raster with the reported dimensions: ${stitched_header}")
endif()
file(SIZE "${stitched}" original_size)

execute_process(
    COMMAND "${NUDGLET_CLI}" capture stitch "${first}" "${second}" --output "${stitched}" --json
    RESULT_VARIABLE overwrite_result
    OUTPUT_VARIABLE overwrite_output
    ERROR_VARIABLE overwrite_error
)
if(overwrite_result EQUAL 0)
    message(FATAL_ERROR "Scrolling Capture Stitcher must refuse to replace an existing image.\n${overwrite_output}\n${overwrite_error}")
endif()
file(SIZE "${stitched}" after_rejected_overwrite_size)
if(NOT after_rejected_overwrite_size EQUAL original_size)
    message(FATAL_ERROR "A refused stitched-image overwrite must leave the existing output unchanged.")
endif()

set(collapsed "${TEST_DIRECTORY}/collapsed.ppm")
execute_process(
    COMMAND "${NUDGLET_CLI}" capture stitch "${first}" "${first}" --output "${collapsed}" --json
    RESULT_VARIABLE duplicate_result
    OUTPUT_VARIABLE duplicate_report
    ERROR_VARIABLE duplicate_error
)
if(NOT duplicate_result EQUAL 0 OR NOT EXISTS "${collapsed}")
    message(FATAL_ERROR "An exact duplicate capture should be safely collapsed (${duplicate_result}): ${duplicate_error}\n${duplicate_report}")
endif()
string(JSON input_frame_count GET "${duplicate_report}" input_frame_count)
string(JSON rendered_frame_count GET "${duplicate_report}" rendered_frame_count)
string(JSON collapsed_height GET "${duplicate_report}" image_height)
if(NOT input_frame_count EQUAL 2 OR NOT rendered_frame_count EQUAL 1 OR NOT collapsed_height EQUAL 96)
    message(FATAL_ERROR "An exact duplicate should be reported and rendered once without changing the original frame height.\n${duplicate_report}")
endif()

set(reviewed "${TEST_DIRECTORY}/reviewed.ppm")
execute_process(
    COMMAND "${NUDGLET_CLI}" capture stitch "${first}" "${unrelated}" --output "${reviewed}" --json
    RESULT_VARIABLE review_result
    OUTPUT_VARIABLE review_report
    ERROR_VARIABLE review_error
)
if(NOT review_result EQUAL 1 OR EXISTS "${reviewed}")
    message(FATAL_ERROR "An ambiguous capture pair should require review and withhold the output (${review_result}): ${review_error}\n${review_report}")
endif()
string(JSON review_required GET "${review_report}" requires_review)
string(JSON output_type TYPE "${review_report}" output_path)
if(NOT review_required STREQUAL "ON" OR NOT output_type STREQUAL "NULL")
    message(FATAL_ERROR "An ambiguous report should require review and have a null output path.\n${review_report}")
endif()
