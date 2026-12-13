if(NOT DEFINED NUDGLET_CLI)
    message(FATAL_ERROR "NUDGLET_CLI is required")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" pdf optimize-target-size --help
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "PDF target-size optimizer CLI help failed (${result}):\n${error}\n${output}")
endif()
foreach(expected IN ITEMS
        "--input" "--output" "--target-bytes" "--protect-page" "--protect-image"
        "--minimum-image-pixels" "--maximum-quality-loss" "--jpeg-quality-step"
        "--image-quality"
        "--maximum-decoded-pixels" "--maximum-candidate-bytes" "--maximum-candidate-writes")
    string(FIND "${output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "PDF target-size optimizer help omitted ${expected}:\n${output}")
    endif()
endforeach()
