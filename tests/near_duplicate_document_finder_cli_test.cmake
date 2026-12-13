# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
file(WRITE "${TEST_DIRECTORY}/first.txt"
    "A substantial local document has enough shared words to provide a stable near duplicate fingerprint.\n")
file(WRITE "${TEST_DIRECTORY}/second.md"
    "A substantial local document has enough shared words to provide a stable near duplicate fingerprint.\n")
file(WRITE "${TEST_DIRECTORY}/unknown.bin" "Opaque content is not parsed by guessing its format.\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" files near-duplicates --help
    RESULT_VARIABLE help_result
    OUTPUT_VARIABLE help_output
    ERROR_VARIABLE help_error
)
string(FIND "${help_output}${help_error}" "--pdfium-worker" pdfium_option_position)
string(FIND "${help_output}${help_error}" "--ocr-worker" ocr_worker_option_position)
string(FIND "${help_output}${help_error}" "--tessdata" tessdata_option_position)
string(FIND "${help_output}${help_error}" "--ocr-languages" ocr_languages_option_position)
if(NOT help_result EQUAL 0 OR pdfium_option_position LESS 0 OR ocr_worker_option_position LESS 0 OR
   tessdata_option_position LESS 0 OR ocr_languages_option_position LESS 0)
    message(FATAL_ERROR "The CLI should expose explicit local PDFium and OCR worker settings (${help_result}): ${help_error}\n${help_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files near-duplicates "${TEST_DIRECTORY}/first.txt"
        --ocr-worker "${TEST_DIRECTORY}/unconfigured-worker" --json
    RESULT_VARIABLE incomplete_ocr_result
    OUTPUT_VARIABLE incomplete_ocr_output
    ERROR_VARIABLE incomplete_ocr_error
)
if(NOT incomplete_ocr_result EQUAL 2)
    message(FATAL_ERROR "Incomplete OCR settings should fail before starting a worker (${incomplete_ocr_result}): ${incomplete_ocr_error}\n${incomplete_ocr_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files near-duplicates
        "${TEST_DIRECTORY}/first.txt" "${TEST_DIRECTORY}/second.md" --json
    RESULT_VARIABLE similar_result
    OUTPUT_VARIABLE similar_output
    ERROR_VARIABLE similar_error
)
if(NOT similar_result EQUAL 1)
    message(FATAL_ERROR "A matching pair should produce a complete report with finding status 1 (${similar_result}): ${similar_error}\n${similar_output}")
endif()
string(JSON document_count ERROR_VARIABLE json_error LENGTH "${similar_output}" documents)
if(json_error OR NOT document_count EQUAL 2)
    message(FATAL_ERROR "The near-duplicate CLI should emit a parseable two-document JSON report: ${json_error}\n${similar_output}")
endif()
string(JSON extracted_count GET "${similar_output}" documents_with_text)
string(JSON pair_count LENGTH "${similar_output}" similar_pairs)
string(JSON pair_score GET "${similar_output}" similar_pairs 0 similarity)
if(NOT extracted_count EQUAL 2 OR NOT pair_count EQUAL 1 OR NOT pair_score EQUAL 1.0)
    message(FATAL_ERROR "The CLI JSON report should include both extracted files and their exact normalized text match.\n${similar_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files near-duplicates "${TEST_DIRECTORY}/unknown.bin" --json
    RESULT_VARIABLE unsupported_result
    OUTPUT_VARIABLE unsupported_output
    ERROR_VARIABLE unsupported_error
)
if(NOT unsupported_result EQUAL 1)
    message(FATAL_ERROR "An unsupported selected file should be reported in a complete result (${unsupported_result}): ${unsupported_error}\n${unsupported_output}")
endif()
string(JSON unsupported_status GET "${unsupported_output}" documents 0 status)
string(JSON unsupported_format GET "${unsupported_output}" documents 0 format)
if(NOT unsupported_status STREQUAL "unsupported_format" OR NOT unsupported_format STREQUAL "unsupported")
    message(FATAL_ERROR "The CLI should identify an unsupported extension without parsing its content.\n${unsupported_output}")
endif()
