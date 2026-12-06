file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/broken/images")
file(WRITE "${TEST_DIRECTORY}/broken/guide.md"
    "![missing](images/missing.png)\n[anchor](target.md#unknown)\n[repeat](target.md) [repeat](target.md)\n")
file(WRITE "${TEST_DIRECTORY}/broken/target.md" "# Existing\n")
file(WRITE "${TEST_DIRECTORY}/broken/images/unused.png" "image")

execute_process(
    COMMAND "${NUDGLET_CLI}" docs audit-links "${TEST_DIRECTORY}/broken" --json
    RESULT_VARIABLE audit_status
    OUTPUT_VARIABLE audit_output
    ERROR_VARIABLE audit_error
)
if(NOT audit_status EQUAL 1)
    message(FATAL_ERROR "Expected project findings to return status 1, got ${audit_status}: ${audit_error}")
endif()
string(JSON scanned_files GET "${audit_output}" markdown_files_scanned)
string(JSON finding_count LENGTH "${audit_output}" findings)
string(JSON first_kind GET "${audit_output}" findings 0 kind)
if(NOT scanned_files EQUAL 2 OR finding_count LESS 4 OR NOT first_kind STREQUAL "missing_image")
    message(FATAL_ERROR "Markdown audit JSON did not include the expected report: ${audit_output}")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}/clean/images")
file(WRITE "${TEST_DIRECTORY}/clean/index.md" "![logo](images/logo.svg)\n[page](page.md#chapter)\n")
file(WRITE "${TEST_DIRECTORY}/clean/page.md" "# Chapter\n")
file(WRITE "${TEST_DIRECTORY}/clean/images/logo.svg" "<svg></svg>")
execute_process(
    COMMAND "${NUDGLET_CLI}" docs audit-links "${TEST_DIRECTORY}/clean" --json
    RESULT_VARIABLE clean_status
    OUTPUT_VARIABLE clean_output
    ERROR_VARIABLE clean_error
)
if(NOT clean_status EQUAL 0)
    message(FATAL_ERROR "Expected a clean project to return status 0, got ${clean_status}: ${clean_error}")
endif()
string(JSON clean_findings LENGTH "${clean_output}" findings)
if(NOT clean_findings EQUAL 0)
    message(FATAL_ERROR "Clean project unexpectedly produced findings: ${clean_output}")
endif()
