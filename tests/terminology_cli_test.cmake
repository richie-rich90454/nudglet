if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "The CLI executable and test directory are required.")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

function(run_glossary_case case_name glossary_text expected_status expected_message)
    set(glossary_path "${TEST_DIRECTORY}/${case_name}.json")
    file(WRITE "${glossary_path}" "${glossary_text}")
    execute_process(
        COMMAND "${NUDGLET_CLI}" text terminology-audit "A sentence." --glossary "${glossary_path}" --json
        RESULT_VARIABLE result
        OUTPUT_VARIABLE standard_output
        ERROR_VARIABLE standard_error
    )
    if(NOT "${result}" STREQUAL "${expected_status}")
        message(FATAL_ERROR
            "${case_name}: expected exit ${expected_status}, received ${result}.\n"
            "stdout: ${standard_output}\nstderr: ${standard_error}")
    endif()
    string(FIND "${standard_output}" "${expected_message}" message_offset)
    if(message_offset EQUAL -1)
        message(FATAL_ERROR
            "${case_name}: expected output to contain '${expected_message}'.\n"
            "stdout: ${standard_output}\nstderr: ${standard_error}")
    endif()
endfunction()

run_glossary_case(valid "{\"terms\":[]}" 0 "finding_count")
run_glossary_case(unknown_root "{\"term\":[]}" 2 "unsupported field")
run_glossary_case(unknown_term "{\"terms\":[{\"preferred\":\"email\",\"variantz\":[]}]}" 2
                  "unsupported field")
run_glossary_case(unknown_abbreviation
                  "{\"abbreviations\":[{\"abbreviation\":\"API\",\"defintion\":\"Application Programming Interface\"}]}"
                  2 "unsupported field")
run_glossary_case(duplicate_root "{\"terms\":[],\"terms\":[]}" 2 "duplicate object key")
run_glossary_case(duplicate_term
                  "{\"terms\":[{\"preferred\":\"email\",\"preferred\":\"e-mail\"}]}" 2
                  "duplicate object key")
