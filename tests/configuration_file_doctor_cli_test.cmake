if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(env_file "${TEST_DIRECTORY}/production.env")
set(json_file "${TEST_DIRECTORY}/settings.json")
set(toml_file "${TEST_DIRECTORY}/custom.conf")
file(WRITE "${env_file}" "APP_ENV=development\nAPI_KEY=super-secret-value\n")
file(WRITE "${json_file}" [=[{"port":70000,"port":70001,"api_token":"${MISSING_TOKEN}","db_path":"missing.sqlite"}]=])
file(WRITE "${toml_file}" "port = 8080\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" project config-doctor
        --file ".env.production=${env_file}"
        --file "settings.json=${json_file}"
        --project-path .env.production
        --project-path settings.json
        --project-inventory-complete
        --json
    RESULT_VARIABLE findings_result
    OUTPUT_VARIABLE findings_output
    ERROR_VARIABLE findings_error)
if(NOT findings_result EQUAL 1)
    message(FATAL_ERROR "Configuration findings should return status 1 (${findings_result}): ${findings_error}\n${findings_output}")
endif()
if(NOT findings_output MATCHES "duplicate_key" OR
   NOT findings_output MATCHES "missing_reference" OR
   NOT findings_output MATCHES "inconsistent_environment_setting" OR
   findings_output MATCHES "super-secret-value|MISSING_TOKEN|70000|missing.sqlite")
    message(FATAL_ERROR "Expected safe configuration findings without configured values: ${findings_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project config-doctor
        --file "service.custom=${toml_file}"
        --format service.custom=toml
        --json
    RESULT_VARIABLE clean_result
    OUTPUT_VARIABLE clean_output
    ERROR_VARIABLE clean_error)
string(FIND "${clean_output}" "\"findings\": []" clean_findings_position)
if(NOT clean_result EQUAL 0 OR clean_findings_position EQUAL -1)
    message(FATAL_ERROR "An explicitly formatted clean configuration failed (${clean_result}): ${clean_error}\n${clean_output}")
endif()
