# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(input "${TEST_DIRECTORY}/contacts.vcf")
set(private_marker "private-contact-marker-4b12c9")
file(WRITE "${input}"
    "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Primary\r\nEMAIL:${private_marker}@EXAMPLE.COM\r\nTEL:+1 212 555 0100\r\nEND:VCARD\r\n"
    "BEGIN:VCARD\r\nVERSION:4.0\r\nFN:Alternate Name\r\nEMAIL:${private_marker}@example.com\r\nNOTE:Keep this reviewable note\r\nEND:VCARD\r\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" contacts repair "${input}" --json
    RESULT_VARIABLE private_status
    OUTPUT_VARIABLE private_output
    ERROR_VARIABLE private_error
)
if(NOT private_status EQUAL 1)
    message(FATAL_ERROR "VCF analysis did not report the expected duplicate group: ${private_status}\n${private_error}\n${private_output}")
endif()
string(JSON contact_count GET "${private_output}" contact_count)
string(JSON duplicate_group_count GET "${private_output}" duplicate_group_count)
string(FIND "${private_output}" "${private_marker}" leaked_marker)
if(NOT contact_count EQUAL 2 OR NOT duplicate_group_count EQUAL 1 OR
   NOT private_output MATCHES "\"preview_available\": true" OR NOT leaked_marker EQUAL -1)
    message(FATAL_ERROR "Default VCF JSON output did not preserve the privacy and duplicate-report contract: ${private_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" contacts repair "${input}" --json --include-preview
    RESULT_VARIABLE preview_status
    OUTPUT_VARIABLE preview_output
    ERROR_VARIABLE preview_error
)
if(NOT preview_status EQUAL 1)
    message(FATAL_ERROR "VCF preview mode did not report the duplicate group: ${preview_status}\n${preview_error}\n${preview_output}")
endif()
string(JSON normalized_preview GET "${preview_output}" normalized_preview)
string(JSON merged_preview GET "${preview_output}" merge_suggestions 0 merged_preview)
string(FIND "${normalized_preview}" "${private_marker}@example.com" normalized_marker)
string(FIND "${merged_preview}" "NOTE:Keep this reviewable note" merged_note)
string(FIND "${merged_preview}" "FN:" conflicting_name)
if(normalized_marker EQUAL -1 OR merged_note EQUAL -1 OR NOT conflicting_name EQUAL -1)
    message(FATAL_ERROR "Explicit VCF preview output omitted normalized contact data or retained a conflicting field: ${preview_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" contacts repair "${input}" --json --include-preview --max-contacts 1
    RESULT_VARIABLE capped_status
    OUTPUT_VARIABLE capped_output
    ERROR_VARIABLE capped_error
)
if(NOT capped_status EQUAL 1)
    message(FATAL_ERROR "VCF contact cap did not return an incomplete review report: ${capped_status}\n${capped_error}\n${capped_output}")
endif()
string(JSON omitted_contacts GET "${capped_output}" contacts_omitted)
string(FIND "${capped_output}" "normalized_preview" capped_preview_field)
if(NOT omitted_contacts EQUAL 1 OR NOT capped_output MATCHES "\"preview_available\": false" OR
   NOT capped_preview_field EQUAL -1)
    message(FATAL_ERROR "VCF contact cap did not suppress incomplete normalized output: ${capped_output}")
endif()

file(REMOVE "${input}")
