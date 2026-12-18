if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(source_file "${TEST_DIRECTORY}/links.md")
file(WRITE "${source_file}"
    "Read https://example.org/article?utm_source=mail&id=42 and https://example.org/article?id=42.\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" project extract-links
        --file "${source_file}"
        --format json
    RESULT_VARIABLE json_result
    OUTPUT_VARIABLE json_output
    ERROR_VARIABLE json_error)
if(NOT json_result EQUAL 0 OR
   NOT json_output MATCHES "\"duplicates_removed\":1" OR
   NOT json_output MATCHES "\"occurrences\":2")
    message(FATAL_ERROR "Batch link JSON extraction failed (${json_result}): ${json_error}\n${json_output}")
endif()
string(FIND "${json_output}" "https://example.org/article?id=42" normalized_link_index)
if(normalized_link_index EQUAL -1)
    message(FATAL_ERROR "Batch link JSON extraction omitted the normalized link: ${json_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project extract-links
        --file "${source_file}"
        --format json
        --max-output-bytes 1024
        --redact-source-paths
    RESULT_VARIABLE redacted_result
    OUTPUT_VARIABLE redacted_output
    ERROR_VARIABLE redacted_error)
if(NOT redacted_result EQUAL 0 OR NOT redacted_output MATCHES "selected-file")
    message(FATAL_ERROR "Bounded privacy-safe link export failed (${redacted_result}): ${redacted_error}\n${redacted_output}")
endif()
string(FIND "${redacted_output}" "links.md" selected_name_index)
if(NOT selected_name_index EQUAL -1)
    message(FATAL_ERROR "The redacted link export exposed its selected source filename: ${redacted_output}")
endif()

set(markdown_output_file "${TEST_DIRECTORY}/links.md.out")
execute_process(
    COMMAND "${NUDGLET_CLI}" project extract-links
        --file "${source_file}"
        --format markdown
        --output "${markdown_output_file}"
    RESULT_VARIABLE file_result
    OUTPUT_VARIABLE file_output
    ERROR_VARIABLE file_error)
if(NOT file_result EQUAL 0 OR NOT EXISTS "${markdown_output_file}")
    message(FATAL_ERROR "Batch link export did not create a new output file (${file_result}): ${file_error}\n${file_output}")
endif()
file(READ "${markdown_output_file}" markdown_contents)
string(FIND "${markdown_contents}" "https://example.org/article?id=42" markdown_link_index)
if(markdown_link_index EQUAL -1)
    message(FATAL_ERROR "The Markdown export omitted the normalized link: ${markdown_contents}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project extract-links
        --text "See https://example.net/path."
        --format plain
    RESULT_VARIABLE text_result
    OUTPUT_VARIABLE text_output
    ERROR_VARIABLE text_error)
if(NOT text_result EQUAL 0)
    message(FATAL_ERROR "Direct UTF-8 text extraction failed (${text_result}): ${text_error}\n${text_output}")
endif()
string(FIND "${text_output}" "https://example.net/path" text_link_index)
if(text_link_index EQUAL -1)
    message(FATAL_ERROR "Direct UTF-8 text extraction omitted the link: ${text_output}")
endif()
