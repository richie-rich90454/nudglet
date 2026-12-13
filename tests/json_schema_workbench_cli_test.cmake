file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(sample_one "${TEST_DIRECTORY}/sample-one.json")
set(sample_two "${TEST_DIRECTORY}/sample-two.json")
set(schema_path "${TEST_DIRECTORY}/schema.json")
set(valid_instance "${TEST_DIRECTORY}/valid.json")
set(invalid_instance "${TEST_DIRECTORY}/invalid.json")
file(WRITE "${sample_one}" "{\"name\":\"Ada\",\"score\":2}\n")
file(WRITE "${sample_two}" "{\"name\":\"Lin\",\"score\":4}\n")
file(WRITE "${valid_instance}" "{\"name\":\"Ada\",\"score\":3}\n")
file(WRITE "${invalid_instance}" "{\"name\":17,\"score\":9}\n")
file(SHA256 "${sample_one}" sample_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" data schema-infer --sample-file "${sample_one}"
        --sample-file "${sample_two}" --json
    RESULT_VARIABLE infer_status
    OUTPUT_VARIABLE infer_output
    ERROR_VARIABLE infer_error
)
if(NOT infer_status EQUAL 0)
    message(FATAL_ERROR "JSON Schema inference failed for valid samples: ${infer_error}; ${infer_output}")
endif()
string(JSON inferred_schema GET "${infer_output}" schema)
string(JSON sample_count GET "${infer_output}" sample_count)
string(FIND "${inferred_schema}" "\"required\"" required_position)
string(FIND "${inferred_schema}" "\"minimum\": 2" minimum_position)
string(FIND "${inferred_schema}" "\"maximum\": 4" maximum_position)
if(NOT sample_count EQUAL 2 OR required_position LESS 0 OR minimum_position LESS 0 OR maximum_position LESS 0)
    message(FATAL_ERROR "Inference omitted sample count, required keys, or numeric bounds: ${infer_output}")
endif()
file(WRITE "${schema_path}" "${inferred_schema}")
file(SHA256 "${sample_one}" sample_hash_after)
if(NOT sample_hash_after STREQUAL sample_hash_before)
    message(FATAL_ERROR "JSON Schema inference modified a sample source")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data schema-validate --file "${valid_instance}"
        --schema-file "${schema_path}" --json
    RESULT_VARIABLE valid_status
    OUTPUT_VARIABLE valid_output
    ERROR_VARIABLE valid_error
)
if(NOT valid_status EQUAL 0)
    message(FATAL_ERROR "JSON Schema validator rejected a matching instance: ${valid_error}; ${valid_output}")
endif()
string(JSON valid GET "${valid_output}" valid)
if(NOT valid)
    message(FATAL_ERROR "Validator omitted successful validation details: ${valid_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data schema-validate --file "${invalid_instance}"
        --schema-file "${schema_path}" --json
    RESULT_VARIABLE invalid_status
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
)
if(NOT invalid_status EQUAL 1)
    message(FATAL_ERROR "JSON Schema validator should flag a mismatching instance: ${invalid_error}; ${invalid_output}")
endif()
string(JSON invalid_valid GET "${invalid_output}" valid)
string(JSON issue_count LENGTH "${invalid_output}" issues)
if(invalid_valid OR issue_count LESS 1)
    message(FATAL_ERROR "Validator omitted the type or numeric-bound issue: ${invalid_output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
