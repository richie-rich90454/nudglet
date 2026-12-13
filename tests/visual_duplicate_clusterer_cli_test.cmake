if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED IMAGE_FIXTURE OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI, IMAGE_FIXTURE, and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
set(source_directory "${TEST_DIRECTORY}/images")
set(nested_directory "${source_directory}/nested")
file(MAKE_DIRECTORY "${nested_directory}")
set(first_image "${source_directory}/first.png")
set(second_image "${nested_directory}/second.png")
execute_process(
    COMMAND "${IMAGE_FIXTURE}" "${first_image}"
    RESULT_VARIABLE fixture_result
    OUTPUT_VARIABLE fixture_output
    ERROR_VARIABLE fixture_error
)
if(NOT fixture_result EQUAL 0)
    message(FATAL_ERROR "Could not create a bounded image fixture (${fixture_result}).\n${fixture_output}\n${fixture_error}")
endif()
file(COPY_FILE "${first_image}" "${second_image}")
file(WRITE "${source_directory}/ignored.txt" "not an image")

execute_process(
    COMMAND "${NUDGLET_CLI}" image cluster-duplicates "${source_directory}" --recursive --json
    RESULT_VARIABLE recursive_result
    OUTPUT_VARIABLE recursive_output
    ERROR_VARIABLE recursive_error
)
if(NOT recursive_result EQUAL 0)
    message(FATAL_ERROR "Recursive visual duplicate analysis failed (${recursive_result}).\n${recursive_output}\n${recursive_error}")
endif()
string(JSON image_count LENGTH "${recursive_output}" images)
string(JSON first_name GET "${recursive_output}" images 0 input_name)
string(JSON second_name GET "${recursive_output}" images 1 input_name)
if(NOT image_count EQUAL 2 OR NOT first_name STREQUAL "first.png" OR NOT second_name STREQUAL "second.png")
    message(FATAL_ERROR "Recursive enumeration did not sort, identify, and bound the two supported images.\n${recursive_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image cluster-duplicates "${source_directory}"
    RESULT_VARIABLE non_recursive_result
    OUTPUT_VARIABLE non_recursive_output
    ERROR_VARIABLE non_recursive_error
)
if(non_recursive_result EQUAL 0)
    message(FATAL_ERROR "A selected directory was accepted without --recursive.\n${non_recursive_output}")
endif()
