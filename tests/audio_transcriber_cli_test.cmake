if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
execute_process(
    COMMAND "${NUDGLET_CLI}" audio transcribe --help
    RESULT_VARIABLE help_result OUTPUT_VARIABLE help_output ERROR_VARIABLE help_error)
if(NOT help_result EQUAL 0)
    message(FATAL_ERROR "Audio Transcriber help failed (${help_result}): ${help_error} ${help_output}")
endif()
foreach(required_option "--model" "--media-type" "--language" "--format" "--output" "--maximum-duration-seconds" "--diarize")
    string(FIND "${help_output}${help_error}" "${required_option}" option_found)
    if(option_found EQUAL -1)
        message(FATAL_ERROR "Audio Transcriber help omitted ${required_option}: ${help_output} ${help_error}")
    endif()
endforeach()

set(audio_file "${TEST_DIRECTORY}/audio-input.wav")
file(WRITE "${audio_file}" "fixture bytes never decoded because model selection must fail")
set(model_path "${TEST_DIRECTORY}/missing-private-model-directory/secret-model.bin")
execute_process(
    COMMAND "${NUDGLET_CLI}" audio transcribe "${audio_file}" --model "${model_path}"
            --media-type audio/wav --format text
    RESULT_VARIABLE command_result OUTPUT_VARIABLE command_output ERROR_VARIABLE command_error)
if(NOT command_result EQUAL 2)
    message(FATAL_ERROR "Missing model should fail safely (got ${command_result}): ${command_error} ${command_output}")
endif()
string(FIND "${command_output}${command_error}" "Audio transcription failed" generic_error_found)
if(generic_error_found EQUAL -1)
    message(FATAL_ERROR "Audio Transcriber did not return a useful bounded error: ${command_error} ${command_output}")
endif()
string(FIND "${command_output}${command_error}" "secret-model.bin" leaked_model_name)
if(NOT leaked_model_name EQUAL -1)
    message(FATAL_ERROR "Audio Transcriber error disclosed the selected model path: ${command_error} ${command_output}")
endif()

set(audio_symlink "${TEST_DIRECTORY}/audio-input-symlink.wav")
file(REMOVE "${audio_symlink}")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E create_symlink "${audio_file}" "${audio_symlink}"
    RESULT_VARIABLE symlink_result OUTPUT_QUIET ERROR_QUIET)
if(symlink_result EQUAL 0 AND EXISTS "${audio_symlink}")
    execute_process(
        COMMAND "${NUDGLET_CLI}" audio transcribe "${audio_symlink}" --model "${model_path}"
                --media-type audio/wav --format text
        RESULT_VARIABLE symlink_command_result OUTPUT_VARIABLE symlink_output ERROR_VARIABLE symlink_error)
    if(NOT symlink_command_result EQUAL 2)
        message(FATAL_ERROR "Audio Transcriber must reject a selected symlink input (got ${symlink_command_result}): ${symlink_error} ${symlink_output}")
    endif()
    string(FIND "${symlink_output}${symlink_error}" "audio-input-symlink.wav" leaked_input_path)
    if(NOT leaked_input_path EQUAL -1)
        message(FATAL_ERROR "Audio Transcriber error disclosed the selected symlink path: ${symlink_error} ${symlink_output}")
    endif()
endif()
