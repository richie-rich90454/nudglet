# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED SCAN_DESKEW_FIXTURE OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI, SCAN_DESKEW_FIXTURE, and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(source "${TEST_DIRECTORY}/scan.bmp")
set(pdf "${TEST_DIRECTORY}/scan.pdf")
set(ppm_directory "${TEST_DIRECTORY}/ppm")
file(MAKE_DIRECTORY "${ppm_directory}")

execute_process(
    COMMAND "${SCAN_DESKEW_FIXTURE}" "${source}"
    RESULT_VARIABLE fixture_result
    OUTPUT_VARIABLE fixture_output
    ERROR_VARIABLE fixture_error
)
if(NOT fixture_result EQUAL 0 OR NOT EXISTS "${source}")
    message(FATAL_ERROR "The scan input fixture could not be created (${fixture_result}): ${fixture_error}\n${fixture_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" scan deskew "${source}" --output-pdf "${pdf}" --pdf-dpi 300 --no-deskew --json
    RESULT_VARIABLE pdf_result
    OUTPUT_VARIABLE pdf_report
    ERROR_VARIABLE pdf_error
)
if((NOT pdf_result EQUAL 0 AND NOT pdf_result EQUAL 1) OR NOT EXISTS "${pdf}")
    message(FATAL_ERROR "PDF export should create a bounded raster PDF (${pdf_result}): ${pdf_error}\n${pdf_report}")
endif()
string(JSON page_count GET "${pdf_report}" input_page_count)
string(JSON pdf_path GET "${pdf_report}" pdf_output_path)
string(JSON raster_only GET "${pdf_report}" pdf_is_raster_only)
string(JSON ppm_path_type TYPE "${pdf_report}" pages 0 output_path)
file(TO_CMAKE_PATH "${pdf}" expected_pdf_path)
if(NOT page_count EQUAL 1 OR NOT pdf_path STREQUAL expected_pdf_path OR NOT raster_only OR
   NOT ppm_path_type STREQUAL "NULL")
    message(FATAL_ERROR "PDF-only export should report one raster-only PDF page and no PPM path.\n${pdf_report}")
endif()
file(READ "${pdf}" pdf_header LIMIT 8)
string(FIND "${pdf_header}" "%PDF-1.7" pdf_header_found)
if(NOT pdf_header_found EQUAL 0)
    message(FATAL_ERROR "The selected output does not have the expected PDF header: ${pdf_header}")
endif()
file(SIZE "${pdf}" original_pdf_size)

execute_process(
    COMMAND "${NUDGLET_CLI}" scan deskew "${source}" --output-pdf "${pdf}" --no-deskew
    RESULT_VARIABLE overwrite_result
    OUTPUT_VARIABLE overwrite_output
    ERROR_VARIABLE overwrite_error
)
if(overwrite_result EQUAL 0 OR overwrite_result EQUAL 1)
    message(FATAL_ERROR "Scan deskewer PDF export must refuse to replace an existing PDF.\n${overwrite_output}\n${overwrite_error}")
endif()
file(SIZE "${pdf}" after_rejected_overwrite_size)
if(NOT after_rejected_overwrite_size EQUAL original_pdf_size)
    message(FATAL_ERROR "A refused PDF overwrite must leave the existing output unchanged.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" scan deskew "${source}" --output-dir "${ppm_directory}" --no-deskew
    RESULT_VARIABLE ppm_result
    OUTPUT_VARIABLE ppm_output
    ERROR_VARIABLE ppm_error
)
if((NOT ppm_result EQUAL 0 AND NOT ppm_result EQUAL 1) OR NOT EXISTS "${ppm_directory}/page-0001.ppm")
    message(FATAL_ERROR "The existing PPM export behavior should remain available (${ppm_result}): ${ppm_error}\n${ppm_output}")
endif()
file(READ "${ppm_directory}/page-0001.ppm" ppm_header LIMIT 2)
string(FIND "${ppm_header}" "P6" ppm_header_found)
if(NOT ppm_header_found EQUAL 0)
    message(FATAL_ERROR "The existing per-page PPM output must retain its P6 format.")
endif()
file(SIZE "${ppm_directory}/page-0001.ppm" original_ppm_size)
execute_process(
    COMMAND "${NUDGLET_CLI}" scan deskew "${source}" --output-dir "${ppm_directory}" --no-deskew
    RESULT_VARIABLE ppm_overwrite_result
    OUTPUT_VARIABLE ppm_overwrite_output
    ERROR_VARIABLE ppm_overwrite_error
)
if(ppm_overwrite_result EQUAL 0 OR ppm_overwrite_result EQUAL 1)
    message(FATAL_ERROR "The existing PPM output must remain protected from overwrite.\n${ppm_overwrite_output}\n${ppm_overwrite_error}")
endif()
file(SIZE "${ppm_directory}/page-0001.ppm" after_ppm_overwrite_size)
if(NOT after_ppm_overwrite_size EQUAL original_ppm_size)
    message(FATAL_ERROR "A refused PPM overwrite must leave the existing output unchanged.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" scan deskew "${source}" --no-deskew
    RESULT_VARIABLE no_output_result
    OUTPUT_VARIABLE no_output
    ERROR_VARIABLE no_output_error
)
if(no_output_result EQUAL 0 OR no_output_result EQUAL 1)
    message(FATAL_ERROR "Scan deskewer should require at least one output target.\n${no_output}\n${no_output_error}")
endif()
