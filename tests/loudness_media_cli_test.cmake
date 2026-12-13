if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(media_file "${TEST_DIRECTORY}/bounded-invalid-media.bin")
file(WRITE "${media_file}" "bytes selected for a local media decode")

execute_process(
    COMMAND "${NUDGLET_CLI}" media loudness "${media_file}" --source media --json
    RESULT_VARIABLE decode_result OUTPUT_VARIABLE decode_output ERROR_VARIABLE decode_error)
if(NOT decode_result EQUAL 2)
    message(FATAL_ERROR "Malformed selected media should return a controlled input error (${decode_result}): ${decode_error} ${decode_output}")
endif()
string(FIND "${decode_output}${decode_error}" "error" error_found)
if(error_found EQUAL -1)
    message(FATAL_ERROR "Malformed media did not return a structured operation error: ${decode_error} ${decode_output}")
endif()
string(FIND "${decode_output}${decode_error}" "bounded-invalid-media.bin" path_leak_found)
if(NOT path_leak_found EQUAL -1)
    message(FATAL_ERROR "Media decode errors must not disclose the selected input path: ${decode_error} ${decode_output}")
endif()

set(symlink_file "${TEST_DIRECTORY}/selected-media-symlink.bin")
file(REMOVE "${symlink_file}")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E create_symlink "${media_file}" "${symlink_file}"
    RESULT_VARIABLE symlink_result OUTPUT_QUIET ERROR_QUIET)
if(symlink_result EQUAL 0 AND EXISTS "${symlink_file}")
    execute_process(
        COMMAND "${NUDGLET_CLI}" media loudness "${symlink_file}" --source media --json
        RESULT_VARIABLE symlink_decode_result OUTPUT_VARIABLE symlink_decode_output ERROR_VARIABLE symlink_decode_error)
    if(NOT symlink_decode_result EQUAL 2)
        message(FATAL_ERROR "The media source must reject symlink paths (${symlink_decode_result}): ${symlink_decode_error} ${symlink_decode_output}")
    endif()
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" media loudness "${media_file}" --source wave --json
    RESULT_VARIABLE wave_result OUTPUT_VARIABLE wave_output ERROR_VARIABLE wave_error)
if(NOT wave_result EQUAL 2)
    message(FATAL_ERROR "WAVE/raw source validation should reject the malformed file (${wave_result}): ${wave_error} ${wave_output}")
endif()
