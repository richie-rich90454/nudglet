file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

execute_process(
    COMMAND "${NUDGLET_CLI}" image alpha-edge --help
    RESULT_VARIABLE help_result
    OUTPUT_VARIABLE help_output
    ERROR_VARIABLE help_error
)
if(NOT help_result EQUAL 0)
    message(FATAL_ERROR "Alpha Edge CLI help failed: ${help_error}\n${help_output}")
endif()
foreach(expected IN ITEMS "--matte" "--assume-premultiplied" "--smooth-alpha" "--color-bleed" "--preview-prefix")
    string(FIND "${help_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Alpha Edge CLI help omitted ${expected}:\n${help_output}")
    endif()
endforeach()

execute_process(
    COMMAND "${NUDGLET_CLI}" image alpha-edge "${TEST_DIRECTORY}/missing.png"
        --matte-strength 0.5 --json
    RESULT_VARIABLE matte_result
    OUTPUT_VARIABLE matte_output
    ERROR_VARIABLE matte_error
)
if(NOT matte_result EQUAL 2)
    message(FATAL_ERROR "Alpha Edge CLI accepted a matte strength without a matte: ${matte_result}\n${matte_error}\n${matte_output}")
endif()
string(FIND "${matte_output}" "--matte-strength requires --matte" matte_message)
if(matte_message EQUAL -1)
    message(FATAL_ERROR "Alpha Edge CLI did not explain the missing matte: ${matte_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image alpha-edge "${TEST_DIRECTORY}/missing.png"
        --output "${TEST_DIRECTORY}/repaired.png" --json
    RESULT_VARIABLE repair_result
    OUTPUT_VARIABLE repair_output
    ERROR_VARIABLE repair_error
)
if(NOT repair_result EQUAL 2)
    message(FATAL_ERROR "Alpha Edge CLI accepted output without an explicit repair option: ${repair_result}\n${repair_error}\n${repair_output}")
endif()
string(FIND "${repair_output}" "requires at least one explicit repair option" repair_message)
if(repair_message EQUAL -1)
    message(FATAL_ERROR "Alpha Edge CLI did not explain its opt-in repair requirement: ${repair_output}")
endif()

set(input "${TEST_DIRECTORY}/halo.png")
set(repaired "${TEST_DIRECTORY}/repaired.png")
set(preview_prefix "${TEST_DIRECTORY}/preview")
file(REMOVE "${input}" "${repaired}" "${preview_prefix}-light.png"
    "${preview_prefix}-dark.png" "${preview_prefix}-checkerboard.png")
execute_process(
    COMMAND "${ALPHA_EDGE_FIXTURE}" "${input}"
    RESULT_VARIABLE fixture_result
    OUTPUT_VARIABLE fixture_output
    ERROR_VARIABLE fixture_error
)
if(NOT fixture_result EQUAL 0 OR NOT EXISTS "${input}")
    message(FATAL_ERROR "Could not create the transparent edge fixture: ${fixture_result}\n${fixture_error}\n${fixture_output}")
endif()
file(SHA256 "${input}" source_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" image alpha-edge "${input}"
        --matte white --output "${repaired}" --preview-prefix "${preview_prefix}" --json
    RESULT_VARIABLE repair_success_result
    OUTPUT_VARIABLE repair_success_output
    ERROR_VARIABLE repair_success_error
)
if(NOT repair_success_result EQUAL 1)
    message(FATAL_ERROR "Alpha Edge CLI did not report the detected matte finding: ${repair_success_result}\n${repair_success_error}\n${repair_success_output}")
endif()
foreach(expected IN ITEMS
        "\"repair_applied\": true"
        "\"metadata_profiles_preserved\": false"
        "possible_white_matte"
        "\"written_files\"")
    string(FIND "${repair_success_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Alpha Edge CLI report omitted ${expected}:\n${repair_success_output}")
    endif()
endforeach()
foreach(path IN ITEMS "${repaired}" "${preview_prefix}-light.png"
        "${preview_prefix}-dark.png" "${preview_prefix}-checkerboard.png")
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "Alpha Edge CLI did not create the requested verified artifact: ${path}")
    endif()
endforeach()
file(SHA256 "${input}" source_hash_after)
if(NOT source_hash_before STREQUAL source_hash_after)
    message(FATAL_ERROR "Alpha Edge CLI changed its source image.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image alpha-edge "${input}"
        --matte white --output "${repaired}" --json
    RESULT_VARIABLE overwrite_result
    OUTPUT_VARIABLE overwrite_output
    ERROR_VARIABLE overwrite_error
)
if(NOT overwrite_result EQUAL 2)
    message(FATAL_ERROR "Alpha Edge CLI overwrote an existing output: ${overwrite_result}\n${overwrite_error}\n${overwrite_output}")
endif()
file(SHA256 "${input}" source_hash_after_overwrite_attempt)
if(NOT source_hash_before STREQUAL source_hash_after_overwrite_attempt)
    message(FATAL_ERROR "Alpha Edge CLI changed its source during a rejected overwrite attempt.")
endif()

