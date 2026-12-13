file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(pem_file "${TEST_DIRECTORY}/key.pem")
file(WRITE "${pem_file}" "-----BEGIN EC PRIVATE KEY-----\nMCMCAQEEElBSSVZBVEUtS0VZLUNBTkFSWaAKBggqhkjOPQMBBw==\n-----END EC PRIVATE KEY-----\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" data pem-inspect --file "${pem_file}" --json
    RESULT_VARIABLE status
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if(NOT status EQUAL 0)
    message(FATAL_ERROR "PEM inspector rejected a well-formed private-key block: ${error}; ${output}")
endif()
string(JSON private_keys GET "${output}" private_key_count)
string(JSON trust_checked GET "${output}" trust_evaluation_performed)
string(JSON private_algorithm GET "${output}" blocks 0 private_key algorithm)
string(JSON private_bits GET "${output}" blocks 0 private_key key_bits)
string(JSON private_curve GET "${output}" blocks 0 private_key curve_identifier)
string(JSON decoded_bytes GET "${output}" blocks 0 decoded_payload_bytes)
if(NOT private_keys EQUAL 1 OR trust_checked OR
   NOT private_algorithm STREQUAL "EC" OR NOT private_bits EQUAL 256 OR
   NOT private_curve STREQUAL "1.2.840.10045.3.1.7" OR NOT decoded_bytes EQUAL 0)
    message(FATAL_ERROR "PEM inspector omitted supported private-key metadata or trust limitation: ${output}")
endif()
string(FIND "${output}" "PRIVATE-KEY-CANARY" secret_position)
if(NOT secret_position EQUAL -1)
    message(FATAL_ERROR "PEM inspector exposed private-key payload bytes: ${output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data pem-inspect --file "${pem_file}"
    RESULT_VARIABLE text_status
    OUTPUT_VARIABLE text_output
    ERROR_VARIABLE text_error
)
if(NOT text_status EQUAL 0)
    message(FATAL_ERROR "PEM inspector could not render supported private-key metadata: ${text_error}; ${text_output}")
endif()
foreach(expected "Private-key algorithm: EC" "Private-key size: 256 bits"
                "Curve identifier (OID): 1.2.840.10045.3.1.7")
    string(FIND "${text_output}" "${expected}" expected_position)
    if(expected_position EQUAL -1)
        message(FATAL_ERROR "PEM inspector omitted ${expected} from text output: ${text_output}")
    endif()
endforeach()
string(FIND "${text_output}" "PRIVATE-KEY-CANARY" text_secret_position)
if(NOT text_secret_position EQUAL -1)
    message(FATAL_ERROR "PEM inspector exposed private-key bytes in text output: ${text_output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
