file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(previous_file "${TEST_DIRECTORY}/previous.json")
set(current_file "${TEST_DIRECTORY}/current.json")
file(WRITE "${previous_file}" [=[{"openapi":"3.0.0","info":{"title":"private title","version":"1"},"paths":{"/users":{"post":{"requestBody":{"content":{"application/json":{"schema":{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}}}},"responses":{"200":{"description":"ok"}}}}}}]=])
file(WRITE "${current_file}" [=[{"openapi":"3.0.0","info":{"title":"private title","version":"2"},"paths":{"/users":{"post":{"requestBody":{"content":{"application/json":{"schema":{"type":"object","properties":{"name":{"type":"string"},"role":{"type":"string"}},"required":["name","role"]}}}},"responses":{"200":{"description":"ok"}}}},"/health":{"get":{"responses":{"200":{"description":"ok"}}}}}}]=])

execute_process(
    COMMAND "${NUDGLET_CLI}" data openapi-diff --previous-file "${previous_file}"
        --current-file "${current_file}" --json
    RESULT_VARIABLE status
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if(NOT status EQUAL 1)
    message(FATAL_ERROR "OpenAPI contract diff did not return the breaking-change status: ${error}; ${output}")
endif()
string(JSON breaking GET "${output}" breaking_change_count)
string(JSON change_count LENGTH "${output}" changes)
if(breaking LESS 1 OR change_count LESS 2)
    message(FATAL_ERROR "OpenAPI contract diff omitted schema or endpoint changes: ${output}")
endif()
string(FIND "${output}" "private title" secret_position)
if(NOT secret_position EQUAL -1)
    message(FATAL_ERROR "OpenAPI diff echoed a description/title from the input: ${output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
