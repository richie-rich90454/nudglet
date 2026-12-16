file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(token_path "${TEST_DIRECTORY}/token.txt")
set(token "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJpc3N1ZXIiLCJzdWIiOiJwcml2YXRlLXVzZXIiLCJleHAiOjE4OTM0NTYwMDB9.c2ln")
file(WRITE "${token_path}" "${token}")
file(SHA256 "${token_path}" source_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" data jwt-inspect --file "${token_path}" --json
    RESULT_VARIABLE inspect_status
    OUTPUT_VARIABLE inspect_output
    ERROR_VARIABLE inspect_error
)
if(NOT inspect_status EQUAL 0)
    message(FATAL_ERROR "JWT inspection failed for a structurally valid token: ${inspect_error}; ${inspect_output}")
endif()
string(JSON valid GET "${inspect_output}" compact_structure_valid)
string(JSON verification GET "${inspect_output}" signature_verification_attempted)
string(JSON issuer TYPE "${inspect_output}" issuer)
string(FIND "${inspect_output}" "\"payload_json\":" payload_field_position)
string(FIND "${inspect_output}" "private-user" secret_position)
if(NOT valid OR verification OR NOT issuer STREQUAL "NULL" OR payload_field_position GREATER_EQUAL 0 OR
   secret_position GREATER_EQUAL 0)
    message(FATAL_ERROR "JWT default output exposed values or overstated signature verification: ${inspect_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data jwt-inspect --file "${token_path}" --reveal-values --json
    RESULT_VARIABLE reveal_status
    OUTPUT_VARIABLE reveal_output
    ERROR_VARIABLE reveal_error
)
if(NOT reveal_status EQUAL 0)
    message(FATAL_ERROR "JWT explicit value preview failed: ${reveal_error}; ${reveal_output}")
endif()
string(JSON claim_count LENGTH "${reveal_output}" claims)
set(subject_preview "")
if(claim_count GREATER 0)
    math(EXPR last_claim "${claim_count} - 1")
    foreach(index RANGE 0 ${last_claim})
        string(JSON claim_name GET "${reveal_output}" claims ${index} name)
        if(claim_name STREQUAL "sub")
            string(JSON subject_preview GET "${reveal_output}" claims ${index} value_preview)
        endif()
    endforeach()
endif()
string(JSON payload GET "${reveal_output}" payload_json)
if(NOT subject_preview STREQUAL "\"private-user\"" OR NOT payload MATCHES "private-user")
    message(FATAL_ERROR "JWT reveal option omitted the requested decoded claims: ${reveal_output}")
endif()
file(SHA256 "${token_path}" source_hash_after)
if(NOT source_hash_after STREQUAL source_hash_before)
    message(FATAL_ERROR "JWT inspection modified its source token")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
