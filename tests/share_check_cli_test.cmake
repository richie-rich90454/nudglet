set(manifest "${NUDGLET_SOURCE_DIR}/examples/share-check-manifest.json")

execute_process(
    COMMAND "${NUDGLET_CLI}" share check --manifest "${manifest}" --json
    RESULT_VARIABLE scan_status
    OUTPUT_VARIABLE scan_output
    ERROR_VARIABLE scan_error
)
if(NOT scan_status EQUAL 1)
    message(FATAL_ERROR "Expected an unreviewed Share Check report to return status 1, got ${scan_status}: ${scan_error}")
endif()

foreach(sensitive "sample.person@example.test" "123 Example Road" "+1 415 555 0132" "37.7749" "Confidential project note")
    string(FIND "${scan_output}" "${sensitive}" leaked_position)
    if(NOT leaked_position EQUAL -1)
        message(FATAL_ERROR "Share Check returned a sensitive sample value in its report: ${sensitive}")
    endif()
endforeach()

string(JSON finding_count GET "${scan_output}" finding_count)
if(finding_count LESS 4)
    message(FATAL_ERROR "Share Check did not report the expected privacy categories: ${scan_output}")
endif()
string(JSON mutated GET "${scan_output}" source_data_mutated)
if(NOT mutated STREQUAL "false")
    message(FATAL_ERROR "Share Check did not report read-only source handling: ${scan_output}")
endif()

set(disposition_args)
math(EXPR last_finding "${finding_count} - 1")
foreach(index RANGE 0 ${last_finding})
    string(JSON finding_id GET "${scan_output}" findings ${index} finding_id)
    list(APPEND disposition_args --disposition "${finding_id}:exclude_before_sharing")
endforeach()

execute_process(
    COMMAND "${NUDGLET_CLI}" share check --manifest "${manifest}" ${disposition_args} --json
    RESULT_VARIABLE reviewed_status
    OUTPUT_VARIABLE reviewed_output
    ERROR_VARIABLE reviewed_error
)
if(NOT reviewed_status EQUAL 0)
    message(FATAL_ERROR "Expected explicit dispositions to complete the review, got ${reviewed_status}: ${reviewed_error}")
endif()
string(JSON all_reviewed GET "${reviewed_output}" all_findings_reviewed)
if(NOT all_reviewed STREQUAL "true")
    message(FATAL_ERROR "Share Check did not retain all explicit review dispositions: ${reviewed_output}")
endif()
