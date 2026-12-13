if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED NUDGLET_SOURCE_DIR OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "The CLI executable, source directory, and test directory are required.")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(request_file "${NUDGLET_SOURCE_DIR}/examples/code-builder-request.json")
set(sheet_file "${TEST_DIRECTORY}/codes.svg")
set(linear_request_file "${TEST_DIRECTORY}/code128-text-request.json")
set(linear_output_file "${TEST_DIRECTORY}/code128-text.svg")
file(REMOVE "${sheet_file}" "${linear_request_file}" "${linear_output_file}")
execute_process(
    COMMAND "${NUDGLET_CLI}" code build --request "${request_file}" --sheet "${sheet_file}" --json
    RESULT_VARIABLE build_result
    OUTPUT_VARIABLE build_output
    ERROR_VARIABLE build_error
)
if(NOT "${build_result}" STREQUAL "0")
    message(FATAL_ERROR "code build returned ${build_result}, expected 0.\n${build_output}\n${build_error}")
endif()
if(NOT EXISTS "${sheet_file}")
    message(FATAL_ERROR "code build did not create the requested SVG sheet.")
endif()
string(FIND "${build_output}" "\"decode_verified\": true" verified_offset)
string(FIND "${build_output}" "Nudglet offline code builder example" payload_offset)
if(verified_offset EQUAL -1 OR NOT payload_offset EQUAL -1)
    message(FATAL_ERROR "code build output did not confirm verification or disclosed payload text.\n${build_output}")
endif()

file(WRITE "${linear_request_file}" [=[{"items":[{"type":"text","text":"Plain text linear 123","symbology":"code128"}]}]=])
execute_process(
    COMMAND "${NUDGLET_CLI}" code build --request "${linear_request_file}" --output "${linear_output_file}" --json
    RESULT_VARIABLE linear_result
    OUTPUT_VARIABLE linear_output
    ERROR_VARIABLE linear_error
)
if(NOT "${linear_result}" STREQUAL "0")
    message(FATAL_ERROR "code build rejected printable plain text as Code 128.\n${linear_output}\n${linear_error}")
endif()
if(NOT EXISTS "${linear_output_file}")
    message(FATAL_ERROR "code build did not create the requested plain-text Code 128 SVG.")
endif()
string(FIND "${linear_output}" "\"payload_kind\": \"plain_text\"" linear_kind_offset)
string(FIND "${linear_output}" "\"symbology\": \"code_128\"" linear_symbology_offset)
string(FIND "${linear_output}" "\"decode_verified\": true" linear_verified_offset)
string(FIND "${linear_output}" "Plain text linear 123" linear_payload_offset)
if(linear_kind_offset EQUAL -1 OR linear_symbology_offset EQUAL -1 OR
   linear_verified_offset EQUAL -1 OR NOT linear_payload_offset EQUAL -1)
    message(FATAL_ERROR "Code 128 report omitted its type, symbology, verification, or disclosed payload text.\n${linear_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" code build --request "${request_file}" --sheet "${sheet_file}" --json
    RESULT_VARIABLE overwrite_result
    OUTPUT_VARIABLE overwrite_output
    ERROR_VARIABLE overwrite_error
)
if("${overwrite_result}" STREQUAL "0")
    message(FATAL_ERROR "code build replaced an existing output file.\n${overwrite_output}\n${overwrite_error}")
endif()
