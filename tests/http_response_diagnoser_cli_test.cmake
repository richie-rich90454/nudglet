if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(request_file "${TEST_DIRECTORY}/request.http")
set(response_file "${TEST_DIRECTORY}/response.http")
set(report_file "${TEST_DIRECTORY}/report.json")
set(host_report_file "${TEST_DIRECTORY}/report-with-host.json")
# CMake text mode rewrites bare LF on Windows, so copy exact CRLF HTTP messages.
file(COPY "${CMAKE_CURRENT_LIST_DIR}/fixtures/http_request_crlf.http" DESTINATION "${TEST_DIRECTORY}")
file(COPY "${CMAKE_CURRENT_LIST_DIR}/fixtures/http_response_crlf.http" DESTINATION "${TEST_DIRECTORY}")
file(RENAME "${TEST_DIRECTORY}/http_request_crlf.http" "${request_file}")
file(RENAME "${TEST_DIRECTORY}/http_response_crlf.http" "${response_file}")

execute_process(
    COMMAND "${NUDGLET_CLI}" project diagnose-http
        --request-file "${request_file}" --response-file "${response_file}" --output "${report_file}"
    RESULT_VARIABLE report_result OUTPUT_VARIABLE report_output ERROR_VARIABLE report_error)
if(report_result GREATER 1)
    message(FATAL_ERROR "HTTP report export failed (${report_result}): ${report_error} ${report_output}")
endif()
if(NOT EXISTS "${report_file}")
    message(FATAL_ERROR "HTTP report export did not create the selected new file")
endif()
file(READ "${report_file}" report_text)
foreach(private_value "private.example.test" "customer-123" "token=secret" "header-secret" "body-secret" "app.example.test")
    string(FIND "${report_text}" "${private_value}" private_value_found)
    if(NOT private_value_found EQUAL -1)
        message(FATAL_ERROR "Default HTTP JSON report leaked a private message value (${private_value})")
    endif()
endforeach()
string(FIND "${report_text}" "\"host\": null" hidden_hostname_found)
if(hidden_hostname_found EQUAL -1)
    message(FATAL_ERROR "Default HTTP JSON report did not mark redirect hostnames as hidden")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project diagnose-http
        --response-file "${response_file}" --output "${host_report_file}" --include-redirect-hostnames
    RESULT_VARIABLE host_report_result OUTPUT_VARIABLE host_report_output ERROR_VARIABLE host_report_error)
if(host_report_result GREATER 1)
    message(FATAL_ERROR "Explicit HTTP hostname report export failed (${host_report_result}): ${host_report_error} ${host_report_output}")
endif()
file(READ "${host_report_file}" host_report_text)
string(FIND "${host_report_text}" "private.example.test" included_hostname_found)
if(included_hostname_found EQUAL -1)
    message(FATAL_ERROR "Explicit HTTP hostname report export omitted the selected safe hostname")
endif()
foreach(private_value "customer-123" "token=secret" "header-secret" "body-secret")
    string(FIND "${host_report_text}" "${private_value}" private_value_found)
    if(NOT private_value_found EQUAL -1)
        message(FATAL_ERROR "Explicit HTTP hostname report export leaked message data (${private_value})")
    endif()
endforeach()

file(READ "${response_file}" original_response)
execute_process(
    COMMAND "${NUDGLET_CLI}" project diagnose-http
        --response-file "${response_file}" --output "${response_file}"
    RESULT_VARIABLE overwrite_result OUTPUT_VARIABLE overwrite_output ERROR_VARIABLE overwrite_error)
if(NOT overwrite_result EQUAL 2)
    message(FATAL_ERROR "HTTP report export must refuse to replace a selected input file (${overwrite_result}): ${overwrite_error} ${overwrite_output}")
endif()
file(READ "${response_file}" response_after_attempt)
if(NOT response_after_attempt STREQUAL original_response)
    message(FATAL_ERROR "HTTP report export changed the selected response source")
endif()

string(REPEAT "x" 2097153 oversized_body)
set(oversized_file "${TEST_DIRECTORY}/oversized.http")
file(WRITE "${oversized_file}" "HTTP/1.1 200 OK\r\n\r\n${oversized_body}")
execute_process(
    COMMAND "${NUDGLET_CLI}" project diagnose-http --response-file "${oversized_file}" --json
    RESULT_VARIABLE oversized_result OUTPUT_VARIABLE oversized_output ERROR_VARIABLE oversized_error)
if(NOT oversized_result EQUAL 2)
    message(FATAL_ERROR "HTTP message files above 2 MiB must be declined (${oversized_result}): ${oversized_error} ${oversized_output}")
endif()
string(FIND "${oversized_output}${oversized_error}" "oversized.http" oversized_path_leak)
if(NOT oversized_path_leak EQUAL -1)
    message(FATAL_ERROR "HTTP message file errors must not disclose selected host paths")
endif()

set(symlink_file "${TEST_DIRECTORY}/response-symlink.http")
file(REMOVE "${symlink_file}")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E create_symlink "${response_file}" "${symlink_file}"
    RESULT_VARIABLE symlink_create_result OUTPUT_QUIET ERROR_QUIET)
if(symlink_create_result EQUAL 0 AND EXISTS "${symlink_file}")
    execute_process(
        COMMAND "${NUDGLET_CLI}" project diagnose-http --response-file "${symlink_file}" --json
        RESULT_VARIABLE symlink_result OUTPUT_VARIABLE symlink_output ERROR_VARIABLE symlink_error)
    if(NOT symlink_result EQUAL 2)
        message(FATAL_ERROR "HTTP message input must reject symlink files (${symlink_result}): ${symlink_error} ${symlink_output}")
    endif()
endif()
