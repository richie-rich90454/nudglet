if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(missing_log "${TEST_DIRECTORY}/SecretBuildFilenameCanary.log")
set(second_log "${TEST_DIRECTORY}/second.log")
file(WRITE "${missing_log}"
    "src/widget.cpp:10:7: fatal error: PrivateHeaderCanary.hpp: No such file or directory\n"
    "src/widget.cpp:11:2: error: PrivateTypeCanary does not name a type\n"
    "ninja: build stopped: subcommand failed.\n")
file(WRITE "${second_log}" "src/other.cpp:2:1: warning: PrivateWarningCanary is deprecated\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" project build-log
        --log "${missing_log}"
        --log "${second_log}"
        --json
    RESULT_VARIABLE analysis_result
    OUTPUT_VARIABLE analysis_output
    ERROR_VARIABLE analysis_error)
if(NOT analysis_result EQUAL 1 OR
   NOT analysis_output MATCHES "\"sources_inspected\": 2" OR
   NOT analysis_output MATCHES "\"missing_dependency\"" OR
   NOT analysis_output MATCHES "\"likely_cascade\"" OR
   NOT analysis_output MATCHES "\"strong_signal\"" OR
   NOT analysis_output MATCHES "\"source_index\": 0")
    message(FATAL_ERROR "Build log analysis omitted expected diagnostics (${analysis_result}): ${analysis_error}\n${analysis_output}")
endif()
foreach(private_value IN ITEMS
        "PrivateHeaderCanary.hpp"
        "PrivateTypeCanary"
        "PrivateWarningCanary"
        "SecretBuildFilenameCanary")
    if(analysis_output MATCHES "${private_value}")
        message(FATAL_ERROR "Build log JSON exposed private log content or a host filename: ${private_value}")
    endif()
endforeach()

set(warning_log "${TEST_DIRECTORY}/warning.log")
file(WRITE "${warning_log}" "src/main.cpp:3: warning: PrivateWarningOnlyCanary\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" project build-log --log "${warning_log}" --json
    RESULT_VARIABLE warning_result
    OUTPUT_VARIABLE warning_output
    ERROR_VARIABLE warning_error)
if(NOT warning_result EQUAL 0 OR
   NOT warning_output MATCHES "\"warning\"" OR
   warning_output MATCHES "PrivateWarningOnlyCanary")
    message(FATAL_ERROR "A warning-only report should be successful and redact log text (${warning_result}): ${warning_error}\n${warning_output}")
endif()

set(oversized_log "${TEST_DIRECTORY}/oversized.log")
file(WRITE "${oversized_log}" "PrivateOversizedCanary error: this entire oversized line is skipped\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" project build-log
        --log "${oversized_log}"
        --max-line-bytes 16
        --json
    RESULT_VARIABLE oversized_result
    OUTPUT_VARIABLE oversized_output
    ERROR_VARIABLE oversized_error)
if(NOT oversized_result EQUAL 1 OR
   NOT oversized_output MATCHES "\"oversized_lines_skipped\": 1" OR
   oversized_output MATCHES "PrivateOversizedCanary")
    message(FATAL_ERROR "Oversized lines should be counted, skipped, and redacted (${oversized_result}): ${oversized_error}\n${oversized_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project build-log
        --log "${missing_log}"
        --log "${second_log}"
        --max-sources 1
        --json
    RESULT_VARIABLE source_limit_result
    OUTPUT_VARIABLE source_limit_output
    ERROR_VARIABLE source_limit_error)
if(NOT source_limit_result EQUAL 2 OR
   NOT source_limit_output MATCHES "source limit")
    message(FATAL_ERROR "The configured source limit was not enforced (${source_limit_result}): ${source_limit_error}\n${source_limit_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project build-log
        --log "${missing_log}"
        --max-input-bytes 8
        --json
    RESULT_VARIABLE input_limit_result
    OUTPUT_VARIABLE input_limit_output
    ERROR_VARIABLE input_limit_error)
if(NOT input_limit_result EQUAL 2 OR
   NOT input_limit_output MATCHES "byte limit" OR
   input_limit_output MATCHES "PrivateHeaderCanary")
    message(FATAL_ERROR "The combined input byte limit was not enforced safely (${input_limit_result}): ${input_limit_error}\n${input_limit_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project build-log --log "${missing_log}"
    RESULT_VARIABLE human_result
    OUTPUT_VARIABLE human_output
    ERROR_VARIABLE human_error)
if(NOT human_result EQUAL 1 OR
   NOT human_output MATCHES "root-cause candidate" OR
   human_output MATCHES "PrivateHeaderCanary" OR
   human_output MATCHES "SecretBuildFilenameCanary")
    message(FATAL_ERROR "Human-readable build log output was incomplete or exposed private data (${human_result}): ${human_error}\n${human_output}")
endif()
