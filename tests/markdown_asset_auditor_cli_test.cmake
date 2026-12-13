# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

set(project_directory "${TEST_DIRECTORY}/markdown-auditor-project")
file(MAKE_DIRECTORY "${project_directory}/images" "${project_directory}/icons" "${project_directory}/docs")
file(WRITE "${project_directory}/index.md"
    [=[<img srcset="images/hero.png 1x, images/missing.webp 2x">
<link rel="icon" href="icons/site.png">
<script src="scripts/missing.js"></script>
<a href="docs/guide.md#intro">guide</a>
[wrong case](Docs/guide.md#intro)
]=])
file(WRITE "${project_directory}/images/hero.png" "image")
file(WRITE "${project_directory}/icons/site.png" "image")
file(WRITE "${project_directory}/docs/guide.md" "# Intro\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" docs audit-links "${project_directory}" --json
    RESULT_VARIABLE audit_result OUTPUT_VARIABLE audit_output ERROR_VARIABLE audit_error)
if(NOT audit_result EQUAL 1)
    message(FATAL_ERROR "A project with reported link and asset issues should return 1 (got ${audit_result}): ${audit_error} ${audit_output}")
endif()
foreach(expected_kind IN ITEMS "missing_image" "broken_relative_link" "path_case_mismatch")
    string(FIND "${audit_output}" "${expected_kind}" kind_found)
    if(kind_found EQUAL -1)
        message(FATAL_ERROR "Markdown audit JSON omitted ${expected_kind}: ${audit_output}")
    endif()
endforeach()
string(FIND "${audit_output}" "\"references_truncated\": false" complete_references_found)
if(complete_references_found EQUAL -1)
    message(FATAL_ERROR "Markdown audit JSON did not report complete reference coverage: ${audit_output}")
endif()

set(clean_directory "${TEST_DIRECTORY}/markdown-auditor-clean-project")
file(MAKE_DIRECTORY "${clean_directory}")
file(WRITE "${clean_directory}/index.md" "[guide](page.md#guide)\n")
file(WRITE "${clean_directory}/page.md" "# Guide\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" docs audit-links "${clean_directory}" --json
    RESULT_VARIABLE clean_result OUTPUT_VARIABLE clean_output ERROR_VARIABLE clean_error)
if(NOT clean_result EQUAL 0)
    message(FATAL_ERROR "A clean local Markdown project should return 0: ${clean_error} ${clean_output}")
endif()
string(FIND "${clean_output}" "\"findings\": []" no_findings_found)
if(no_findings_found EQUAL -1)
    message(FATAL_ERROR "A clean Markdown project should have an empty findings array: ${clean_output}")
endif()
