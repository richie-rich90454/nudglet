if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED NUDGLET_PDFIUM_WORKER OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI, NUDGLET_PDFIUM_WORKER, and TEST_DIRECTORY are required")
endif()

string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef run_id)
set(run_directory "${TEST_DIRECTORY}-${run_id}")
file(MAKE_DIRECTORY "${run_directory}")

set(content "BT /F1 12 Tf 72 720 Td (VISIBLE SECRET) Tj ET")
string(LENGTH "${content}" content_length)
set(pdf "%PDF-1.4\n")
set(objects
    "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n"
    "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n"
    "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n"
    "4 0 obj\n<< /Length ${content_length} >>\nstream\n${content}\nendstream\nendobj\n"
    "5 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n"
    "6 0 obj\n<< /Producer (Nudglet local CLI workflow fixture) >>\nendobj\n")
set(offsets "0")
set(object_number 0)
foreach(object_text IN LISTS objects)
    math(EXPR object_number "${object_number} + 1")
    string(LENGTH "${pdf}" object_offset)
    list(APPEND offsets "${object_offset}")
    string(APPEND pdf "${object_text}")
endforeach()
string(LENGTH "${pdf}" xref_offset)
string(APPEND pdf "xref\n0 7\n0000000000 65535 f \n")
foreach(object_number RANGE 1 6)
    list(GET offsets ${object_number} object_offset)
    set(padded_offset "0000000000${object_offset}")
    string(LENGTH "${padded_offset}" padded_length)
    math(EXPR padded_start "${padded_length} - 10")
    string(SUBSTRING "${padded_offset}" ${padded_start} 10 padded_offset)
    string(APPEND pdf "${padded_offset} 00000 n \n")
endforeach()
string(APPEND pdf "trailer\n<< /Size 7 /Root 1 0 R /Info 6 0 R >>\nstartxref\n${xref_offset}\n%%EOF\n")

set(input_pdf "${run_directory}/source.pdf")
set(target_manifest "${run_directory}/targets.json")
set(absent_target_manifest "${run_directory}/absent-target.json")
file(WRITE "${input_pdf}" "${pdf}")
file(WRITE "${target_manifest}"
    "{\n  \"targets\": [{\"id\": \"fixture-secret\", \"value\": \"VISIBLE SECRET\"}]\n}\n")
file(WRITE "${absent_target_manifest}"
    "{\n  \"targets\": [{\"id\": \"absent-secret\", \"value\": \"PRIVATE VALUE NOT PRESENT\"}]\n}\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" pdf inspect-redactions
        --input "${input_pdf}"
        --manifest "${target_manifest}"
        --pdfium-worker "${NUDGLET_PDFIUM_WORKER}"
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
    TIMEOUT 120
)
if(NOT result EQUAL 1)
    message(FATAL_ERROR "Expected a privacy-safe residual-match result (exit 1), got '${result}'.\n${output}\n${error}")
endif()
string(FIND "${output}" "sensitive_content_found" status_position)
string(FIND "${output}" "fixture-secret" target_position)
string(FIND "${output}${error}" "VISIBLE SECRET" value_position)
if(status_position LESS 0 OR target_position LESS 0)
    message(FATAL_ERROR "Local PDF inspection did not report the target match.\n${output}\n${error}")
endif()
if(NOT value_position LESS 0)
    message(FATAL_ERROR "Local PDF inspection leaked the selected sensitive value.\n${output}\n${error}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" pdf inspect-redactions
        --input "${input_pdf}"
        --manifest "${absent_target_manifest}"
        --pdfium-worker "${NUDGLET_PDFIUM_WORKER}"
    RESULT_VARIABLE incomplete_result
    OUTPUT_VARIABLE incomplete_output
    ERROR_VARIABLE incomplete_error
    TIMEOUT 120
)
if(NOT incomplete_result EQUAL 1)
    message(FATAL_ERROR "An absent target with unsupported coverage must remain inconclusive (exit 1); got '${incomplete_result}'.\n${incomplete_output}\n${incomplete_error}")
endif()
string(FIND "${incomplete_output}" "incomplete_evidence" incomplete_status_position)
string(FIND "${incomplete_output}" "\"coverage_complete\": false" incomplete_coverage_position)
string(FIND "${incomplete_output}${incomplete_error}" "PRIVATE VALUE NOT PRESENT" absent_value_position)
if(incomplete_status_position LESS 0 OR incomplete_coverage_position LESS 0)
    message(FATAL_ERROR "An absent target was not scoped to incomplete PDF evidence.\n${incomplete_output}\n${incomplete_error}")
endif()
if(NOT absent_value_position LESS 0)
    message(FATAL_ERROR "Local PDF inspection leaked the unmatched sensitive value.\n${incomplete_output}\n${incomplete_error}")
endif()
