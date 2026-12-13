if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED ALPHA_EDGE_FIXTURE OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI, ALPHA_EDGE_FIXTURE, and TEST_DIRECTORY are required.")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(source_one "${TEST_DIRECTORY}/source-one.png")
set(source_two "${TEST_DIRECTORY}/source-two.png")
set(success_directory "${TEST_DIRECTORY}/success")
set(collision_directory "${TEST_DIRECTORY}/collision")
set(failure_directory "${TEST_DIRECTORY}/render-failure")
set(pdf_directory "${TEST_DIRECTORY}/pdf")
set(image_layer_directory "${TEST_DIRECTORY}/image-layer")
set(malformed_input "${TEST_DIRECTORY}/malformed.png")

execute_process(
    COMMAND "${NUDGLET_CLI}" image watermark --help
    RESULT_VARIABLE help_result
    OUTPUT_VARIABLE help_output
    ERROR_VARIABLE help_error
)
if(NOT help_result EQUAL 0)
    message(FATAL_ERROR "Watermark Studio CLI help failed: ${help_error}\n${help_output}")
endif()
foreach(expected IN ITEMS
        "--input" "--output-directory" "--text" "--mark-image" "--placement"
        "--format" "--size" "--opacity" "--rotation" "--edge-inset"
        "--custom-position" "--text-color" "--tile-gap")
    string(FIND "${help_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Watermark Studio CLI help omitted ${expected}:\n${help_output}")
    endif()
endforeach()

foreach(path IN ITEMS
        "${source_one}" "${source_two}" "${malformed_input}"
        "${success_directory}" "${collision_directory}" "${failure_directory}"
        "${pdf_directory}" "${image_layer_directory}")
    file(REMOVE_RECURSE "${path}")
endforeach()
file(MAKE_DIRECTORY "${success_directory}" "${collision_directory}"
    "${failure_directory}" "${pdf_directory}" "${image_layer_directory}")

foreach(source IN ITEMS "${source_one}" "${source_two}")
    execute_process(
        COMMAND "${ALPHA_EDGE_FIXTURE}" "${source}"
        RESULT_VARIABLE fixture_result
        OUTPUT_VARIABLE fixture_output
        ERROR_VARIABLE fixture_error
    )
    if(NOT fixture_result EQUAL 0 OR NOT EXISTS "${source}")
        message(FATAL_ERROR "Could not create watermark input ${source}: ${fixture_result}\n${fixture_error}\n${fixture_output}")
    endif()
endforeach()
file(SHA256 "${source_one}" source_one_hash_before)
file(SHA256 "${source_two}" source_two_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" image watermark
        --input "${source_one}" --input "${source_two}"
        --output-directory "${success_directory}" --text "Studio"
        --placement tiled --format png
    RESULT_VARIABLE png_result
    OUTPUT_VARIABLE png_output
    ERROR_VARIABLE png_error
)
if(NOT png_result EQUAL 0)
    message(FATAL_ERROR "Two-image PNG watermark batch failed: ${png_result}\n${png_error}\n${png_output}")
endif()
foreach(expected IN ITEMS
        "\"requested_count\": 2" "\"succeeded_count\": 2"
        "\"atomic_batch_committed\": true" "\"cancelled\": false"
        "\"source_files_modified\": false" "\"png_ancillary_metadata_preserved\": false"
        "\"c2pa_credentials_preserved_or_validated\": false"
        "\"animated_input_policy\": \"first decoded frame only\"")
    string(FIND "${png_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Watermark PNG batch report omitted ${expected}:\n${png_output}")
    endif()
endforeach()
foreach(path IN ITEMS
        "${success_directory}/watermark-1.png" "${success_directory}/watermark-1.preview.png"
        "${success_directory}/watermark-2.png" "${success_directory}/watermark-2.preview.png")
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "Watermark Studio did not create a verified batch artifact: ${path}")
    endif()
endforeach()
file(SHA256 "${source_one}" source_one_hash_after)
file(SHA256 "${source_two}" source_two_hash_after)
if(NOT source_one_hash_before STREQUAL source_one_hash_after OR
   NOT source_two_hash_before STREQUAL source_two_hash_after)
    message(FATAL_ERROR "Watermark Studio changed a source image during PNG export.")
endif()

set(collision_sentinel "${collision_directory}/watermark-2.preview.png")
file(WRITE "${collision_sentinel}" "keep-existing-output")
execute_process(
    COMMAND "${NUDGLET_CLI}" image watermark
        --input "${source_one}" --input "${source_two}"
        --output-directory "${collision_directory}" --text "Studio"
    RESULT_VARIABLE collision_result
    OUTPUT_VARIABLE collision_output
    ERROR_VARIABLE collision_error
)
if(NOT collision_result EQUAL 1)
    message(FATAL_ERROR "Watermark Studio did not reject an existing batch destination: ${collision_result}\n${collision_error}\n${collision_output}")
endif()
foreach(expected IN ITEMS "\"atomic_batch_committed\": false" "\"persistence_failed_count\": 1")
    string(FIND "${collision_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Rejected watermark batch report omitted ${expected}:\n${collision_output}")
    endif()
endforeach()
foreach(path IN ITEMS "${collision_directory}/watermark-1.png"
        "${collision_directory}/watermark-1.preview.png" "${collision_directory}/watermark-2.png")
    if(EXISTS "${path}")
        message(FATAL_ERROR "Watermark Studio left a new output after preflight rejected the batch: ${path}")
    endif()
endforeach()
file(READ "${collision_sentinel}" collision_contents)
if(NOT collision_contents STREQUAL "keep-existing-output")
    message(FATAL_ERROR "Watermark Studio changed an existing destination while rejecting the batch.")
endif()

file(WRITE "${malformed_input}" "not-a-png")
execute_process(
    COMMAND "${NUDGLET_CLI}" image watermark
        --input "${source_one}" --input "${malformed_input}"
        --output-directory "${failure_directory}" --text "Studio"
    RESULT_VARIABLE render_failure_result
    OUTPUT_VARIABLE render_failure_output
    ERROR_VARIABLE render_failure_error
)
if(NOT render_failure_result EQUAL 1)
    message(FATAL_ERROR "Watermark Studio did not report an individual render failure: ${render_failure_result}\n${render_failure_error}\n${render_failure_output}")
endif()
foreach(expected IN ITEMS
        "\"atomic_batch_committed\": false" "\"render_failed_count\": 1"
        "\"not_saved_count\": 1" "\"state\": \"not_saved\"")
    string(FIND "${render_failure_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Failed watermark render report omitted ${expected}:\n${render_failure_output}")
    endif()
endforeach()
file(GLOB failed_outputs "${failure_directory}/watermark-*")
if(failed_outputs)
    message(FATAL_ERROR "Watermark Studio wrote files although one batch item failed to render: ${failed_outputs}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image watermark
        --input "${source_one}" --output-directory "${pdf_directory}"
        --text "PDF" --format pdf
    RESULT_VARIABLE pdf_result
    OUTPUT_VARIABLE pdf_output
    ERROR_VARIABLE pdf_error
)
if(NOT pdf_result EQUAL 0)
    message(FATAL_ERROR "Raster-PDF watermark export failed: ${pdf_result}\n${pdf_error}\n${pdf_output}")
endif()
foreach(expected IN ITEMS
        "\"atomic_batch_committed\": true" "\"pdf_is_raster_export\": true"
        "\"existing_pdf_input_supported\": false")
    string(FIND "${pdf_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Raster-PDF watermark report omitted ${expected}:\n${pdf_output}")
    endif()
endforeach()
foreach(path IN ITEMS "${pdf_directory}/watermark-1.pdf" "${pdf_directory}/watermark-1.preview.png")
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "Watermark Studio did not create the raster-PDF artifact and preview: ${path}")
    endif()
endforeach()

execute_process(
    COMMAND "${NUDGLET_CLI}" image watermark
        --input "${source_one}" --output-directory "${image_layer_directory}"
        --mark-image "${source_two}" --placement center
    RESULT_VARIABLE image_layer_result
    OUTPUT_VARIABLE image_layer_output
    ERROR_VARIABLE image_layer_error
)
if(NOT image_layer_result EQUAL 0)
    message(FATAL_ERROR "Image-layer watermark export failed: ${image_layer_result}\n${image_layer_error}\n${image_layer_output}")
endif()
if(NOT EXISTS "${image_layer_directory}/watermark-1.png" OR
   NOT EXISTS "${image_layer_directory}/watermark-1.preview.png")
    message(FATAL_ERROR "Watermark Studio did not create both image-layer artifacts.")
endif()

file(SHA256 "${source_one}" source_one_hash_final)
file(SHA256 "${source_two}" source_two_hash_final)
if(NOT source_one_hash_before STREQUAL source_one_hash_final OR
   NOT source_two_hash_before STREQUAL source_two_hash_final)
    message(FATAL_ERROR "Watermark Studio changed a selected source or image mark.")
endif()
