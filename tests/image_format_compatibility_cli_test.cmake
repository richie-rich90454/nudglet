file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(input "${TEST_DIRECTORY}/sample.svg")
file(WRITE "${input}" "<?xml version=\"1.0\"?><svg width=\"24\" height=\"12\" xmlns=\"http://www.w3.org/2000/svg\"></svg>\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" image compatibility "${input}" --json
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error_output
)
if(NOT result EQUAL 1)
    message(FATAL_ERROR "Expected the bounded SVG metadata report to exit with a compatibility warning; got ${result}: ${error_output}\n${output}")
endif()
foreach(expected IN ITEMS
        "\"schema_version\": 1"
        "\"container\": \"svg\""
        "\"width\": 24"
        "\"height\": 12"
        "\"payload_decoded\": false"
        "\"metadata_scan_complete\": true"
        "\"engine_name\": \"FFmpeg\"")
    string(FIND "${output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Compatibility report did not contain ${expected}:\n${output}")
    endif()
endforeach()

set(unknown_input "${TEST_DIRECTORY}/unknown.txt")
file(WRITE "${unknown_input}" "not an image\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" image compatibility "${unknown_input}" --json
    RESULT_VARIABLE unknown_result
    OUTPUT_VARIABLE unknown_output
    ERROR_VARIABLE unknown_error
)
if(NOT unknown_result EQUAL 1)
    message(FATAL_ERROR "Expected unknown image bytes to produce a bounded report with a warning; got ${unknown_result}: ${unknown_error}\n${unknown_output}")
endif()
string(FIND "${unknown_output}" "\"container\": \"unknown\"" unknown_found)
if(unknown_found EQUAL -1)
    message(FATAL_ERROR "Unknown image report did not identify the format as unknown:\n${unknown_output}")
endif()

# A bounded AVIF brand-only sample exercises the CLI's primary-item property scope and its
# explicit incomplete result without needing a codec or a generated pixel payload. The sample
# contains NUL bytes that a CMake string cannot carry (string(ASCII) accepts only 1..255), so it
# is copied from an exact-byte fixture instead.
set(avif_input "${TEST_DIRECTORY}/brand-only.avif")
file(COPY "${CMAKE_CURRENT_LIST_DIR}/fixtures/brand-only.avif" DESTINATION "${TEST_DIRECTORY}")
execute_process(
    COMMAND "${NUDGLET_CLI}" image compatibility "${avif_input}" --json
    RESULT_VARIABLE avif_result
    OUTPUT_VARIABLE avif_output
    ERROR_VARIABLE avif_error
)
if(NOT avif_result EQUAL 1)
    message(FATAL_ERROR "Expected a bounded incomplete AVIF property report; got ${avif_result}: ${avif_error}\n${avif_output}")
endif()
foreach(expected IN ITEMS
        "\"container\": \"avif\""
        "\"metadata_scope\": \"primary_item_properties\""
        "\"primary_item_properties\""
        "\"uniform_channel_depth_available\": false"
        "\"icc_profile_present\": null"
        "\"property_scan_complete\": false"
        "\"payload_decoded\": false"
        "\"item_properties_incomplete\"")
    string(FIND "${avif_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "AVIF compatibility report did not contain ${expected}:\n${avif_output}")
    endif()
endforeach()
string(FIND "${avif_output}" "nclx color information is not used to infer alpha" alpha_inference_found)
if(alpha_inference_found EQUAL -1)
    message(FATAL_ERROR "AVIF report did not state that color information is not alpha evidence:\n${avif_output}")
endif()
