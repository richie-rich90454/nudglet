file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(mixed_path "${TEST_DIRECTORY}/mixed.txt")
set(mixed_source "alpha\r\nbeta\ngamma\r")
# CMake text mode rewrites bare LF on Windows, so copy exact mixed-ending bytes.
file(COPY "${CMAKE_CURRENT_LIST_DIR}/fixtures/mixed_line_endings.txt" DESTINATION "${TEST_DIRECTORY}")
file(RENAME "${TEST_DIRECTORY}/mixed_line_endings.txt" "${mixed_path}")
file(SHA256 "${mixed_path}" mixed_hash_before)
execute_process(
    COMMAND "${NUDGLET_CLI}" data encoding-doctor --file "${mixed_path}" --line-endings lf --json
    RESULT_VARIABLE mixed_status
    OUTPUT_VARIABLE mixed_output
    ERROR_VARIABLE mixed_error
)
if(NOT mixed_status EQUAL 1)
    message(FATAL_ERROR "Encoding Doctor should flag mixed line endings: ${mixed_error}; ${mixed_output}")
endif()
string(JSON mixed_source_preview GET "${mixed_output}" source_preview)
string(JSON mixed_preview GET "${mixed_output}" utf8_preview)
string(JSON mixed_count GET "${mixed_output}" crlf_count)
string(JSON lf_count GET "${mixed_output}" lf_count)
string(JSON cr_count GET "${mixed_output}" cr_count)
if(NOT mixed_source_preview STREQUAL mixed_source OR NOT mixed_preview STREQUAL "alpha\nbeta\ngamma\n" OR
   NOT mixed_count EQUAL 1 OR NOT lf_count EQUAL 1 OR NOT cr_count EQUAL 1)
    message(FATAL_ERROR "Encoding Doctor omitted mixed newline counts or explicit conversion preview: ${mixed_output}")
endif()
file(SHA256 "${mixed_path}" mixed_hash_after)
if(NOT mixed_hash_after STREQUAL mixed_hash_before)
    message(FATAL_ERROR "Encoding Doctor modified its input file")
endif()

string(ASCII 255 invalid_byte)
set(invalid_path "${TEST_DIRECTORY}/invalid-utf8.txt")
file(WRITE "${invalid_path}" "Caf${invalid_byte}")
execute_process(
    COMMAND "${NUDGLET_CLI}" data encoding-doctor --file "${invalid_path}" --source-encoding utf-8 --json
    RESULT_VARIABLE invalid_status
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
)
if(NOT invalid_status EQUAL 1)
    message(FATAL_ERROR "Encoding Doctor should report malformed UTF-8 without failing JSON serialization: ${invalid_error}; ${invalid_output}")
endif()
string(JSON invalid_preview_type TYPE "${invalid_output}" source_preview)
string(JSON invalid_source_base64 GET "${invalid_output}" source_preview_base64)
string(JSON invalid_offset GET "${invalid_output}" invalid_byte_offset)
if(NOT invalid_preview_type STREQUAL "NULL" OR NOT invalid_source_base64 STREQUAL "Q2Fm/w==" OR
   NOT invalid_offset EQUAL 3)
    message(FATAL_ERROR "Encoding Doctor did not preserve invalid source bytes losslessly in JSON: ${invalid_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data encoding-doctor --file "${invalid_path}" --source-encoding windows-1252 --json
    RESULT_VARIABLE legacy_status
    OUTPUT_FILE "${TEST_DIRECTORY}/legacy.json"
    ERROR_VARIABLE legacy_error
)
file(READ "${TEST_DIRECTORY}/legacy.json" legacy_output)
if(NOT legacy_status EQUAL 0)
    message(FATAL_ERROR "Explicit Windows-1252 conversion preview failed: ${legacy_error}; ${legacy_output}")
endif()
string(JSON legacy_preview GET "${legacy_output}" utf8_preview)
# Windows-1252 byte 0xFF is U+00FF (ÿ), encoded as C3 BF in UTF-8.
string(ASCII 195 191 utf8_y_diaeresis)
set(expected_legacy_preview "Caf${utf8_y_diaeresis}")
if(NOT legacy_preview STREQUAL expected_legacy_preview)
    message(FATAL_ERROR "Encoding Doctor did not convert Windows-1252 bytes to UTF-8: ${legacy_output}")
endif()

string(ASCII 192 cyrillic_a)
set(cyrillic_path "${TEST_DIRECTORY}/windows-1251.txt")
file(WRITE "${cyrillic_path}" "${cyrillic_a}")
execute_process(
    COMMAND "${NUDGLET_CLI}" data encoding-doctor --file "${cyrillic_path}" --source-encoding windows-1251 --json
    RESULT_VARIABLE cyrillic_status
    OUTPUT_FILE "${TEST_DIRECTORY}/cyrillic.json"
    ERROR_VARIABLE cyrillic_error
)
file(READ "${TEST_DIRECTORY}/cyrillic.json" cyrillic_output)
if(NOT cyrillic_status EQUAL 0)
    message(FATAL_ERROR "Explicit Windows-1251 conversion preview failed: ${cyrillic_error}; ${cyrillic_output}")
endif()
string(JSON cyrillic_preview GET "${cyrillic_output}" utf8_preview)
string(ASCII 208 144 utf8_cyrillic_a)
if(NOT cyrillic_preview STREQUAL utf8_cyrillic_a)
    message(FATAL_ERROR "Encoding Doctor did not convert Windows-1251 bytes to UTF-8: ${cyrillic_output}")
endif()

set(utf32_path "${TEST_DIRECTORY}/utf32le.txt")
file(COPY_FILE "${NUDGLET_SOURCE_DIRECTORY}/tests/fixtures/encoding-doctor-utf32le.txt" "${utf32_path}")
execute_process(
    COMMAND "${NUDGLET_CLI}" data encoding-doctor --file "${utf32_path}" --json
    RESULT_VARIABLE utf32_status
    OUTPUT_VARIABLE utf32_output
    ERROR_VARIABLE utf32_error
)
if(NOT utf32_status EQUAL 0)
    message(FATAL_ERROR "Encoding Doctor did not convert BOM-marked UTF-32LE: ${utf32_error}; ${utf32_output}")
endif()
string(JSON utf32_encoding GET "${utf32_output}" detected_encoding)
string(JSON utf32_preview GET "${utf32_output}" utf8_preview)
if(NOT utf32_encoding STREQUAL "utf-32le" OR NOT utf32_preview STREQUAL "A\r\n")
    message(FATAL_ERROR "Encoding Doctor returned an unexpected UTF-32LE preview: ${utf32_output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
