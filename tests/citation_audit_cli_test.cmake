file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(valid_document "${TEST_DIRECTORY}/valid.txt")
set(invalid_document "${TEST_DIRECTORY}/invalid.txt")

file(WRITE "${valid_document}"
    "The result (Smith, 2020) was confirmed.\n\nReferences\nSmith, J. (2020). A useful title. Journal of Tests. DOI: 10.1000/example.\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" text citation-audit --file "${valid_document}" --json
    RESULT_VARIABLE valid_result
    OUTPUT_VARIABLE valid_output
    ERROR_VARIABLE valid_error
)
if(NOT valid_result EQUAL 0)
    message(FATAL_ERROR "Valid citation audit returned ${valid_result}.\n${valid_output}\n${valid_error}")
endif()
if(NOT valid_output MATCHES "\"citation_count\": 1")
    message(FATAL_ERROR "Citation audit did not count the author-year citation.\n${valid_output}")
endif()
if(NOT valid_output MATCHES "\"doi_count\": 1")
    message(FATAL_ERROR "Citation audit did not count the DOI.\n${valid_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" text citation-audit --file "${valid_document}" --resolve-dois --json
    RESULT_VARIABLE doi_consent_result
    OUTPUT_VARIABLE doi_consent_output
    ERROR_VARIABLE doi_consent_error
)
if(NOT doi_consent_result EQUAL 2)
    message(FATAL_ERROR "DOI resolution without confirmation returned ${doi_consent_result}.\n${doi_consent_output}\n${doi_consent_error}")
endif()
if(NOT doi_consent_output MATCHES "--confirm-network" AND NOT doi_consent_error MATCHES "--confirm-network")
    message(FATAL_ERROR "The command did not explain the DOI network consent requirement.\n${doi_consent_error}")
endif()

file(WRITE "${invalid_document}"
    "A missing numeric reference [4].\n\nBibliography\n[1] Example, A. (2021). A title. Journal.\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" text citation-audit --file "${invalid_document}" --json
    RESULT_VARIABLE invalid_result
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
)
if(NOT invalid_result EQUAL 1)
    message(FATAL_ERROR "Finding-bearing citation audit returned ${invalid_result}, expected 1.\n${invalid_output}\n${invalid_error}")
endif()
if(NOT invalid_output MATCHES "\"missing_reference\"")
    message(FATAL_ERROR "Citation audit did not report the missing reference.\n${invalid_output}")
endif()

file(WRITE "${invalid_document}" "A private link: http://127.0.0.1/private\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" text citation-audit --file "${invalid_document}" --check-urls --json
    RESULT_VARIABLE consent_result
    OUTPUT_VARIABLE consent_output
    ERROR_VARIABLE consent_error
)
if(NOT consent_result EQUAL 2)
    message(FATAL_ERROR "A network check without confirmation returned ${consent_result}.\n${consent_output}\n${consent_error}")
endif()
if(NOT consent_output MATCHES "--confirm-network" AND NOT consent_error MATCHES "--confirm-network")
    message(FATAL_ERROR "The command did not explain its network consent requirement.\n${consent_error}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" text citation-audit --file "${invalid_document}" --check-urls --confirm-network --json
    RESULT_VARIABLE private_result
    OUTPUT_VARIABLE private_output
    ERROR_VARIABLE private_error
)
if(NOT private_result EQUAL 1)
    message(FATAL_ERROR "A private destination was not blocked as a finding.\n${private_output}\n${private_error}")
endif()
if(NOT private_output MATCHES "\"blocked_address\"")
    message(FATAL_ERROR "The audit did not report the blocked private destination.\n${private_output}")
endif()
if(NOT private_error MATCHES "document text is not sent")
    message(FATAL_ERROR "The network request did not disclose the transmitted data.\n${private_error}")
endif()
