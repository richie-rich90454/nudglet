file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(first_file "${TEST_DIRECTORY}/first.log")
set(second_file "${TEST_DIRECTORY}/second.log")
file(WRITE "${first_file}" "2025-03-01T00:00:00.250Z SENSITIVE-LOG-MESSAGE\nuntimed event\n")
file(WRITE "${second_file}" "2025-03-01T00:00:01.250Z SENSITIVE-LOG-MESSAGE\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" data log-timeline
        --source "node-a=${first_file}"
        --source "node-b=${second_file}"
        --clock-offset "node-b=-1000"
        --json
    RESULT_VARIABLE status
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if(NOT status EQUAL 0)
    message(FATAL_ERROR "Log Timeline failed to correlate selected sources: ${error}; ${output}")
endif()
string(JSON source_count GET "${output}" source_count)
string(JSON event_count LENGTH "${output}" events)
string(JSON duplicate_count GET "${output}" events 0 duplicate_count)
string(JSON occurrence_count LENGTH "${output}" events 0 occurrences)
string(JSON missing_timestamp_count GET "${output}" missing_timestamp_occurrence_count)
string(FIND "${output}" "SENSITIVE-LOG-MESSAGE" message_position)
if(NOT source_count EQUAL 2 OR NOT event_count EQUAL 2 OR NOT duplicate_count EQUAL 1 OR
   NOT occurrence_count EQUAL 2 OR NOT missing_timestamp_count EQUAL 1 OR
   NOT message_position EQUAL -1)
    message(FATAL_ERROR "Log Timeline missed clock correction, deduplication, source, or privacy behavior: ${output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data log-timeline
        --source "node-a=${first_file}"
        --source "node-b=${second_file}"
        --clock-offset "node-b=-1000"
        --include-message-content
        --json
    RESULT_VARIABLE reveal_status
    OUTPUT_VARIABLE reveal_output
    ERROR_VARIABLE reveal_error
)
if(NOT reveal_status EQUAL 0)
    message(FATAL_ERROR "Log Timeline rejected explicit message inclusion: ${reveal_error}; ${reveal_output}")
endif()
string(FIND "${reveal_output}" "SENSITIVE-LOG-MESSAGE" reveal_position)
if(reveal_position EQUAL -1)
    message(FATAL_ERROR "Log Timeline did not include message text after explicit opt-in: ${reveal_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data log-timeline
        --source "node-a=${first_file}"
        --source "node-b=${second_file}"
        --clock-offset "node-b=-1000"
    RESULT_VARIABLE human_status
    OUTPUT_VARIABLE human_output
    ERROR_VARIABLE human_error
)
if(NOT human_status EQUAL 0)
    message(FATAL_ERROR "Log Timeline failed to produce its human-readable timeline: ${human_error}; ${human_output}")
endif()
string(FIND "${human_output}" "2025-03-01T00:00:00.250Z" normalized_timestamp_position)
string(FIND "${human_output}" "SENSITIVE-LOG-MESSAGE" hidden_message_position)
if(normalized_timestamp_position EQUAL -1 OR NOT hidden_message_position EQUAL -1)
    message(FATAL_ERROR "Log Timeline human output missed UTC formatting or exposed a hidden message: ${human_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data log-timeline
        --source "node-a=${first_file}"
        --max-input-bytes 1
        --json
    RESULT_VARIABLE limit_status
    OUTPUT_VARIABLE limit_output
    ERROR_VARIABLE limit_error
)
if(NOT limit_status EQUAL 2)
    message(FATAL_ERROR "Log Timeline did not reject input above the configured byte limit: ${limit_error}; ${limit_output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
