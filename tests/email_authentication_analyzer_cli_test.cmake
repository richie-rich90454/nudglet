if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(header_file "${TEST_DIRECTORY}/private-headers.eml")
file(WRITE "${header_file}"
    "From: Display Name <private-user@news.example>\n"
    "Authentication-Results: mx.example; spf=pass smtp.mailfrom=private-user@news.example; dkim=pass header.d=news.example; dmarc=pass header.from=news.example\n"
    "Subject: private-user@private.example must be omitted\n\nBody content is ignored.\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" project email-auth --file "${header_file}" --json
    RESULT_VARIABLE command_result OUTPUT_VARIABLE command_output ERROR_VARIABLE command_error)
if(NOT command_result EQUAL 0)
    message(FATAL_ERROR "Email Authentication Analyzer CLI failed (${command_result}): ${command_error} ${command_output}")
endif()

foreach(expected "\"mechanism\": \"spf\"" "\"mechanism\": \"dkim\"" "\"mechanism\": \"dmarc\""
                 "news.example" "no DNS lookup")
    string(FIND "${command_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Email Authentication Analyzer output omitted ${expected}: ${command_output}")
    endif()
endforeach()

foreach(private_value "private-user" "private.example" "smtp.mailfrom=private-user")
    string(FIND "${command_output}" "${private_value}" found)
    if(NOT found EQUAL -1)
        message(FATAL_ERROR "Email Authentication Analyzer exposed ${private_value}: ${command_output}")
    endif()
endforeach()
