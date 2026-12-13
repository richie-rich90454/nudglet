file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(first_file "${TEST_DIRECTORY}/first.trace")
set(duplicate_file "${TEST_DIRECTORY}/duplicate.trace")
set(similar_file "${TEST_DIRECTORY}/similar.trace")
file(WRITE "${first_file}" [=[Exception in thread "main" java.lang.IllegalStateException: request failed
    at app.Engine.execute(Engine.java:10)
    at app.Router.route(Router.java:20)
]=])
file(WRITE "${duplicate_file}" [=[Exception in thread "main" java.lang.IllegalStateException: request failed
    at app.Engine.execute(Engine.java:10)
    at app.Router.route(Router.java:20)
]=])
file(WRITE "${similar_file}" [=[Exception in thread "main" java.lang.IllegalStateException: request failed
    at app.Engine.execute(Engine.java:11)
    at app.Router.route(Router.java:20)
]=])

execute_process(
    COMMAND "${NUDGLET_CLI}" data stack-trace-organize
        --report "primary=${first_file}"
        --report "duplicate=${duplicate_file}"
        --report "similar=${similar_file}"
        --json
    RESULT_VARIABLE status
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if(NOT status EQUAL 0)
    message(FATAL_ERROR "Stack Trace Organizer failed to process valid reports: ${error}; ${output}")
endif()
string(JSON report_count GET "${output}" report_count)
string(JSON group_count GET "${output}" failure_group_count)
string(JSON duplicate_count GET "${output}" identical_failure_groups 0 exact_duplicate_count)
string(JSON grouped_report_count LENGTH "${output}" identical_failure_groups 0 report_indices)
string(JSON similarity_count GET "${output}" similarity_link_count)
string(JSON common_location_count GET "${output}" common_source_location_count)
if(NOT report_count EQUAL 3 OR NOT group_count EQUAL 2 OR NOT duplicate_count EQUAL 1 OR
   NOT grouped_report_count EQUAL 2 OR NOT similarity_count EQUAL 1 OR common_location_count LESS 1)
    message(FATAL_ERROR "Stack Trace Organizer omitted duplicate, similarity, or source-location results: ${output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
