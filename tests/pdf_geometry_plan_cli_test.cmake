if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED NUDGLET_SOURCE_DIR OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "The CLI, source, and test directories must be provided.")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
execute_process(
    COMMAND "${NUDGLET_CLI}" pdf geometry-plan --manifest "${NUDGLET_SOURCE_DIR}/examples/pdf-geometry-facts.json"
    RESULT_VARIABLE plan_exit
    OUTPUT_VARIABLE plan_output
    ERROR_VARIABLE plan_error
)
if(NOT plan_exit EQUAL 0)
    message(FATAL_ERROR "Valid geometry manifest failed (${plan_exit}): ${plan_error}\n${plan_output}")
endif()
string(FIND "${plan_output}" "\"pdf_output_written\": false" output_not_written_index)
string(FIND "${plan_output}" "\"content_transform\"" transform_index)
if(output_not_written_index EQUAL -1 OR transform_index EQUAL -1)
    message(FATAL_ERROR "Geometry plan output omitted its plan fields or incorrectly implied a written PDF.")
endif()

set(invalid_manifest "${TEST_DIRECTORY}/invalid-geometry.json")
file(WRITE "${invalid_manifest}" "{\"pages\": []}\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" pdf geometry-plan --manifest "${invalid_manifest}"
    RESULT_VARIABLE invalid_exit
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
)
if(invalid_exit EQUAL 0)
    message(FATAL_ERROR "An empty geometry manifest was accepted: ${invalid_output}")
endif()

function(pdf_xref_offset value output_name)
    string(LENGTH "${value}" digits)
    math(EXPR zero_count "10 - ${digits}")
    string(REPEAT "0" ${zero_count} zero_prefix)
    set(${output_name} "${zero_prefix}${value}" PARENT_SCOPE)
endfunction()

set(source_pdf "${TEST_DIRECTORY}/source.pdf")
set(normalized_pdf "${TEST_DIRECTORY}/normalized.pdf")
set(pdf "%PDF-1.4\n")
string(LENGTH "${pdf}" object_1_offset)
set(object_1_offset_raw "${object_1_offset}")
string(APPEND pdf "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n")
string(LENGTH "${pdf}" object_2_offset)
set(object_2_offset_raw "${object_2_offset}")
string(APPEND pdf "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n")
string(LENGTH "${pdf}" object_3_offset)
set(object_3_offset_raw "${object_3_offset}")
string(APPEND pdf "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Contents 4 0 R /Resources << >> >>\nendobj\n")
string(LENGTH "${pdf}" object_4_offset)
set(object_4_offset_raw "${object_4_offset}")
set(content_stream "q\nQ\n")
string(LENGTH "${content_stream}" content_length)
string(APPEND pdf "4 0 obj\n<< /Length ${content_length} >>\nstream\n${content_stream}endstream\nendobj\n")
string(LENGTH "${pdf}" xref_offset)
pdf_xref_offset("${object_1_offset_raw}" object_1_xref)
pdf_xref_offset("${object_2_offset_raw}" object_2_xref)
pdf_xref_offset("${object_3_offset_raw}" object_3_xref)
pdf_xref_offset("${object_4_offset_raw}" object_4_xref)
string(APPEND pdf "xref\n0 5\n0000000000 65535 f \n${object_1_xref} 00000 n \n${object_2_xref} 00000 n \n${object_3_xref} 00000 n \n${object_4_xref} 00000 n \ntrailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n${xref_offset}\n%%EOF\n")
# file(WRITE) rewrites LF as CRLF on Windows, which would invalidate every xref offset above.
file(CONFIGURE OUTPUT "${source_pdf}" CONTENT "${pdf}" NEWLINE_STYLE UNIX)

execute_process(
    COMMAND "${NUDGLET_CLI}" pdf geometry-normalize "${source_pdf}" --output "${normalized_pdf}"
    RESULT_VARIABLE normalize_exit
    OUTPUT_VARIABLE normalize_output
    ERROR_VARIABLE normalize_error
)
if(NOT normalize_exit EQUAL 0 OR NOT EXISTS "${normalized_pdf}")
    message(FATAL_ERROR "Local geometry normalization failed (${normalize_exit}).\n${normalize_output}\n${normalize_error}")
endif()
foreach(required_field "\"exact_readback_verified\": true" "\"output_geometry_verified\": true"
                      "\"normalized_output_verified\": true" "\"page_count\": 1")
    string(FIND "${normalize_output}" "${required_field}" field_index)
    if(field_index EQUAL -1)
        message(FATAL_ERROR "The local geometry result omitted ${required_field}.\n${normalize_output}")
    endif()
endforeach()

set(explicit_pdf "${TEST_DIRECTORY}/explicit-canvas.pdf")
execute_process(
    COMMAND "${NUDGLET_CLI}" pdf geometry-normalize "${source_pdf}" --output "${explicit_pdf}"
        --canvas-policy explicit_canvas --canvas-width 612 --canvas-height 792
        --origin-x 12 --origin-y 24 --allow-upscaling
    RESULT_VARIABLE explicit_exit
    OUTPUT_VARIABLE explicit_output
    ERROR_VARIABLE explicit_error
)
if(NOT explicit_exit EQUAL 0 OR NOT EXISTS "${explicit_pdf}")
    message(FATAL_ERROR "Explicit-canvas normalization failed (${explicit_exit}).\n${explicit_output}\n${explicit_error}")
endif()
foreach(required_field "\"canvas_policy\": \"explicit_canvas\"" "\"target_canvas_width_points\": 612.0"
                      "\"target_canvas_height_points\": 792.0")
    string(FIND "${explicit_output}" "${required_field}" field_index)
    if(field_index EQUAL -1)
        message(FATAL_ERROR "Explicit-canvas result omitted ${required_field}.\n${explicit_output}")
    endif()
endforeach()

set(existing_pdf "${TEST_DIRECTORY}/existing.pdf")
file(WRITE "${existing_pdf}" "keep this destination")
execute_process(
    COMMAND "${NUDGLET_CLI}" pdf geometry-normalize "${source_pdf}" --output "${existing_pdf}"
    RESULT_VARIABLE overwrite_exit
    OUTPUT_VARIABLE overwrite_output
    ERROR_VARIABLE overwrite_error
)
if(overwrite_exit EQUAL 0)
    message(FATAL_ERROR "Local geometry normalization replaced an existing destination.\n${overwrite_output}")
endif()
file(READ "${existing_pdf}" existing_contents)
if(NOT existing_contents STREQUAL "keep this destination")
    message(FATAL_ERROR "A refused geometry output modified the existing destination.")
endif()
