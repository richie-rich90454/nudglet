file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
execute_process(
    COMMAND "${IMAGE_COLOR_PROFILE_FIXTURE}" "${TEST_DIRECTORY}"
    RESULT_VARIABLE fixture_result
    OUTPUT_VARIABLE fixture_output
    ERROR_VARIABLE fixture_error
)
if(NOT fixture_result EQUAL 0)
    message(FATAL_ERROR "Could not create embedded ICC CLI fixtures: ${fixture_error}\n${fixture_output}")
endif()

set(profile "${TEST_DIRECTORY}/malformed.icc")
file(WRITE "${profile}" "not an ICC profile\n")

# The fixture's "malformed.png" is a non-PNG byte string, which is an *unknown*
# container (unsupported, exit 1) rather than a malformed PNG (invalid input, exit 2).
# Write an exact-byte PNG signature with no chunks so the container is recognized
# but structurally truncated.
string(ASCII 137 80 78 71 13 10 26 10 png_signature)
file(WRITE "${TEST_DIRECTORY}/malformed.png" "${png_signature}")

execute_process(
    COMMAND "${NUDGLET_CLI}" image color-profile inspect "${profile}" --json
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error_output
)
if(NOT result EQUAL 2)
    message(FATAL_ERROR "Expected a malformed standalone ICC profile to return an input error; got ${result}: ${error_output}\n${output}")
endif()
foreach(expected IN ITEMS
        "\"error\""
        "\"code\": \"invalid_input\"")
    string(FIND "${output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Color profile CLI error report did not contain ${expected}:\n${output}")
    endif()
endforeach()

execute_process(
    COMMAND "${NUDGLET_CLI}" image color-profile inspect "${profile}" --expected-space not-a-color-space --json
    RESULT_VARIABLE option_result
    OUTPUT_VARIABLE option_output
    ERROR_VARIABLE option_error
)
if(NOT option_result EQUAL 2)
    message(FATAL_ERROR "Expected an unknown --expected-space value to be rejected; got ${option_result}: ${option_error}\n${option_output}")
endif()
string(FIND "${option_output}" "Unknown --expected-space value" option_found)
if(option_found EQUAL -1)
    message(FATAL_ERROR "Color profile CLI did not explain the invalid expected-space value:\n${option_output}")
endif()

set(embedded_image "${TEST_DIRECTORY}/embedded.png")
set(extracted_profile "${TEST_DIRECTORY}/extracted.icc")
execute_process(
    COMMAND "${NUDGLET_CLI}" image color-profile extract-embedded
        "${embedded_image}" "${extracted_profile}" --json
    RESULT_VARIABLE extract_result
    OUTPUT_VARIABLE extract_output
    ERROR_VARIABLE extract_error
)
if(NOT extract_result EQUAL 0)
    message(FATAL_ERROR "Expected embedded ICC extraction to succeed; got ${extract_result}: ${extract_error}\n${extract_output}")
endif()
foreach(expected IN ITEMS
        "\"operation\": \"extract-embedded\""
        "\"profile_present\": true"
        "\"container\": \"png\""
        "\"output_verified\": true")
    string(FIND "${extract_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Embedded ICC extraction result did not contain ${expected}:\n${extract_output}")
    endif()
endforeach()
file(SHA256 "${TEST_DIRECTORY}/embedded.expected.icc" expected_hash)
file(SHA256 "${extracted_profile}" extracted_hash)
if(NOT expected_hash STREQUAL extracted_hash)
    message(FATAL_ERROR "Extracted ICC profile bytes did not match the embedded profile.")
endif()

set(no_profile_output "${TEST_DIRECTORY}/no-profile.icc")
execute_process(
    COMMAND "${NUDGLET_CLI}" image color-profile extract-embedded
        "${TEST_DIRECTORY}/no-profile.png" "${no_profile_output}" --json
    RESULT_VARIABLE no_profile_result
    OUTPUT_VARIABLE no_profile_report
    ERROR_VARIABLE no_profile_error
)
if(NOT no_profile_result EQUAL 0)
    message(FATAL_ERROR "Expected an image without an ICC profile to be reported successfully; got ${no_profile_result}: ${no_profile_error}\n${no_profile_report}")
endif()
string(FIND "${no_profile_report}" "\"profile_present\": false" no_profile_found)
if(no_profile_found EQUAL -1 OR EXISTS "${no_profile_output}")
    message(FATAL_ERROR "No-profile extraction must report absence and must not create an output file:\n${no_profile_report}")
endif()

set(existing_output "${TEST_DIRECTORY}/existing.icm")
file(WRITE "${existing_output}" "keep-existing-profile\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" image color-profile extract-embedded
        "${embedded_image}" "${existing_output}" --json
    RESULT_VARIABLE existing_result
    OUTPUT_VARIABLE existing_report
    ERROR_VARIABLE existing_error
)
if(NOT existing_result EQUAL 2)
    message(FATAL_ERROR "Expected an existing ICC destination to be protected; got ${existing_result}: ${existing_error}\n${existing_report}")
endif()
file(READ "${existing_output}" existing_contents)
if(NOT existing_contents STREQUAL "keep-existing-profile\n")
    message(FATAL_ERROR "Embedded profile extraction changed an existing destination.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image color-profile extract-embedded
        "${embedded_image}" "${TEST_DIRECTORY}/wrong-extension.bin" --json
    RESULT_VARIABLE extension_result
    OUTPUT_VARIABLE extension_report
    ERROR_VARIABLE extension_error
)
if(NOT extension_result EQUAL 2)
    message(FATAL_ERROR "Expected an unsupported ICC output extension to be rejected; got ${extension_result}: ${extension_error}\n${extension_report}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image color-profile extract-embedded
        "${TEST_DIRECTORY}/malformed.png" "${TEST_DIRECTORY}/malformed-output.icc" --json
    RESULT_VARIABLE malformed_result
    OUTPUT_VARIABLE malformed_report
    ERROR_VARIABLE malformed_error
)
if(NOT malformed_result EQUAL 2 OR EXISTS "${TEST_DIRECTORY}/malformed-output.icc")
    message(FATAL_ERROR "Malformed containers must fail without creating an output file; got ${malformed_result}: ${malformed_error}\n${malformed_report}")
endif()
