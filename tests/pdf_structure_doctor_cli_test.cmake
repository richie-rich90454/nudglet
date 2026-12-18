if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(source_pdf "${TEST_DIRECTORY}/well-formed.pdf")
set(invalid_pdf "${TEST_DIRECTORY}/invalid.pdf")

set(pdf "%PDF-1.4\n")
set(content "q\nQ\n")
string(LENGTH "${content}" content_length)
set(objects
    "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n"
    "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n"
    "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Resources << >> /Contents 4 0 R >>\nendobj\n"
    "4 0 obj\n<< /Length ${content_length} >>\nstream\n${content}endstream\nendobj\n")
set(offsets "0")
set(object_number 0)
foreach(object_text IN LISTS objects)
    math(EXPR object_number "${object_number} + 1")
    string(LENGTH "${pdf}" object_offset)
    list(APPEND offsets "${object_offset}")
    string(APPEND pdf "${object_text}")
endforeach()
string(LENGTH "${pdf}" xref_offset)
string(APPEND pdf "xref\n0 5\n0000000000 65535 f \n")
foreach(object_number RANGE 1 4)
    list(GET offsets ${object_number} object_offset)
    string(LENGTH "${object_offset}" offset_length)
    math(EXPR zero_count "10 - ${offset_length}")
    string(REPEAT "0" ${zero_count} zero_prefix)
    string(APPEND pdf "${zero_prefix}${object_offset} 00000 n \n")
endforeach()
string(APPEND pdf "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n${xref_offset}\n%%EOF\n")
# file(WRITE) rewrites LF as CRLF on Windows, which would invalidate every xref offset above.
file(CONFIGURE OUTPUT "${source_pdf}" CONTENT "${pdf}" NEWLINE_STYLE UNIX)
file(WRITE "${invalid_pdf}" "not a PDF\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" pdf inspect-structure "${source_pdf}"
    RESULT_VARIABLE valid_result
    OUTPUT_VARIABLE valid_output
    ERROR_VARIABLE valid_error
    TIMEOUT 60
)
if(NOT valid_result EQUAL 0)
    message(FATAL_ERROR "A well-formed local PDF did not complete structure inspection (${valid_result}).\n${valid_output}\n${valid_error}")
endif()
string(FIND "${valid_output}" "\"parsing_completed\": true" parsing_position)
string(FIND "${valid_output}" "\"trailer_checked\": true" trailer_position)
string(FIND "${valid_output}" "\"full_iso_conformance_claimed\": false" conformance_position)
if(parsing_position LESS 0 OR trailer_position LESS 0 OR conformance_position LESS 0)
    message(FATAL_ERROR "The structure report omitted required parser scope and coverage fields.\n${valid_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" pdf inspect-structure "${invalid_pdf}"
    RESULT_VARIABLE invalid_result
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
    TIMEOUT 60
)
if(invalid_result EQUAL 0)
    message(FATAL_ERROR "A non-PDF input was accepted by structure inspection.\n${invalid_output}")
endif()
