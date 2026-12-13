if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY OR NOT DEFINED EXIF_FIXTURE)
    message(FATAL_ERROR "NUDGLET_CLI, TEST_DIRECTORY, and EXIF_FIXTURE are required")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(valid_tiff "${TEST_DIRECTORY}/valid-timestamp.tiff")
execute_process(COMMAND "${EXIF_FIXTURE}" "${valid_tiff}"
    RESULT_VARIABLE fixture_result OUTPUT_VARIABLE fixture_output ERROR_VARIABLE fixture_error)
if(NOT fixture_result EQUAL 0)
    message(FATAL_ERROR "Could not create the bounded TIFF fixture (${fixture_result}): ${fixture_error} ${fixture_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image exif-timestamp-correct --help
    RESULT_VARIABLE help_result OUTPUT_VARIABLE help_output ERROR_VARIABLE help_error)
if(NOT help_result EQUAL 0)
    message(FATAL_ERROR "EXIF timestamp correction help failed (${help_result}): ${help_error} ${help_output}")
endif()
foreach(required_text IN ITEMS "JPEG" "--source-offset-minutes" "--target-offset-minutes"
                               "--camera-drift-seconds" "--output-dir" "detected container formats determine"
                               "256 MiB total" "--write")
    string(FIND "${help_output}" "${required_text}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "EXIF timestamp correction help omitted ${required_text}: ${help_output}")
    endif()
endforeach()

set(input_file "${TEST_DIRECTORY}/not-an-image.bin")
file(WRITE "${input_file}" "not-a-jpeg")
execute_process(
    COMMAND "${NUDGLET_CLI}" image exif-timestamp-correct "${input_file}" --json
    RESULT_VARIABLE invalid_result OUTPUT_VARIABLE invalid_output ERROR_VARIABLE invalid_error)
if(NOT invalid_result EQUAL 2)
    message(FATAL_ERROR "Unsupported input should return exit code 2 (got ${invalid_result}): ${invalid_error} ${invalid_output}")
endif()
string(FIND "${invalid_output}" "\"status\": \"failed\"" failed_status_found)
string(FIND "${invalid_output}" "image format is unsupported" unsupported_found)
string(FIND "${invalid_output}" "\"failed_count\": 1" failed_count_found)
if(failed_status_found EQUAL -1 OR unsupported_found EQUAL -1 OR failed_count_found EQUAL -1)
    message(FATAL_ERROR "Unsupported input did not produce a failed per-image report: ${invalid_output}")
endif()

set(second_input_file "${TEST_DIRECTORY}/also-not-an-image.bin")
file(WRITE "${second_input_file}" "still-not-a-jpeg")
execute_process(
    COMMAND "${NUDGLET_CLI}" image exif-timestamp-correct "${input_file}" "${second_input_file}" --json
    RESULT_VARIABLE batch_result OUTPUT_VARIABLE batch_output ERROR_VARIABLE batch_error)
if(NOT batch_result EQUAL 2)
    message(FATAL_ERROR "A batch containing unsupported images should return exit code 2 (got ${batch_result}): ${batch_error} ${batch_output}")
endif()
string(FIND "${batch_output}" "\"failed_count\": 2" batch_failed_count_found)
string(REGEX MATCHALL "\"status\": \"failed\"" batch_failed_statuses "${batch_output}")
list(LENGTH batch_failed_statuses batch_failed_status_count)
if(batch_failed_count_found EQUAL -1 OR NOT batch_failed_status_count EQUAL 2)
    message(FATAL_ERROR "The batch report omitted one or more per-image failures: ${batch_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image exif-timestamp-correct "${input_file}" "${second_input_file}"
            --output-dir "${TEST_DIRECTORY}" --json
    RESULT_VARIABLE preview_directory_result OUTPUT_VARIABLE preview_directory_output
    ERROR_VARIABLE preview_directory_error)
if(NOT preview_directory_result EQUAL 2)
    message(FATAL_ERROR "A preview batch should report its per-image failures (got ${preview_directory_result}): ${preview_directory_error} ${preview_directory_output}")
endif()
string(FIND "${preview_directory_output}" "image-001.bin" first_indexed_output_found)
string(FIND "${preview_directory_output}" "image-002.bin" second_indexed_output_found)
if(first_indexed_output_found EQUAL -1 OR second_indexed_output_found EQUAL -1)
    message(FATAL_ERROR "The batch report omitted its deterministic collision-safe output names: ${preview_directory_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image exif-timestamp-correct "${input_file}" "${second_input_file}"
            --output "${TEST_DIRECTORY}/single-output.jpg" --json
    RESULT_VARIABLE multi_output_result OUTPUT_VARIABLE multi_output ERROR_VARIABLE multi_output_error)
if(NOT multi_output_result EQUAL 2)
    message(FATAL_ERROR "A single --output path must be rejected for multiple inputs (got ${multi_output_result}): ${multi_output_error} ${multi_output}")
endif()
string(FIND "${multi_output}" "use --output-dir for a batch" multi_output_hint_found)
if(multi_output_hint_found EQUAL -1)
    message(FATAL_ERROR "The CLI did not direct batch writes to --output-dir: ${multi_output}")
endif()

set(missing_output_directory "${TEST_DIRECTORY}/does-not-exist")
execute_process(
    COMMAND "${NUDGLET_CLI}" image exif-timestamp-correct "${input_file}"
            --output-dir "${missing_output_directory}" --write --json
    RESULT_VARIABLE missing_directory_result OUTPUT_VARIABLE missing_directory_output
    ERROR_VARIABLE missing_directory_error)
if(NOT missing_directory_result EQUAL 2)
    message(FATAL_ERROR "A write to a missing output directory should fail (got ${missing_directory_result}): ${missing_directory_error} ${missing_directory_output}")
endif()
string(FIND "${missing_directory_output}" "existing directory" missing_directory_hint_found)
if(missing_directory_hint_found EQUAL -1 OR EXISTS "${missing_output_directory}")
    message(FATAL_ERROR "The CLI did not reject the missing output directory before creating files: ${missing_directory_output}")
endif()

string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef tiff_run_id)
set(tiff_output_directory "${TEST_DIRECTORY}/tiff-outputs-${tiff_run_id}")
file(MAKE_DIRECTORY "${tiff_output_directory}")
execute_process(
    COMMAND "${NUDGLET_CLI}" image exif-timestamp-correct "${valid_tiff}"
            --source-offset-minutes 0 --correction-seconds 60
            --output-dir "${tiff_output_directory}" --write --json
    RESULT_VARIABLE tiff_write_result OUTPUT_VARIABLE tiff_write_output ERROR_VARIABLE tiff_write_error)
if(NOT tiff_write_result EQUAL 0)
    message(FATAL_ERROR "A valid TIFF correction should be written successfully (${tiff_write_result}): ${tiff_write_error} ${tiff_write_output}")
endif()
string(FIND "${tiff_write_output}" "\"format\": \"tiff\"" tiff_format_found)
string(FIND "${tiff_write_output}" "image-001.tiff" tiff_extension_found)
set(tiff_output "${tiff_output_directory}/image-001.tiff")
if(tiff_format_found EQUAL -1 OR tiff_extension_found EQUAL -1 OR NOT EXISTS "${tiff_output}")
    message(FATAL_ERROR "The detected TIFF format was not preserved in report/output naming: ${tiff_write_output}")
endif()
file(SHA256 "${tiff_output}" tiff_output_hash_before)
execute_process(
    COMMAND "${NUDGLET_CLI}" image exif-timestamp-correct "${valid_tiff}"
            --source-offset-minutes 0 --correction-seconds 60
            --output-dir "${tiff_output_directory}" --write --json
    RESULT_VARIABLE tiff_collision_result OUTPUT_VARIABLE tiff_collision_output
    ERROR_VARIABLE tiff_collision_error)
if(NOT tiff_collision_result EQUAL 2)
    message(FATAL_ERROR "An occupied TIFF output must be refused before writing (${tiff_collision_result}): ${tiff_collision_error} ${tiff_collision_output}")
endif()
file(SHA256 "${tiff_output}" tiff_output_hash_after)
if(NOT tiff_output_hash_before STREQUAL tiff_output_hash_after)
    message(FATAL_ERROR "A refused TIFF overwrite changed the existing output.")
endif()

set(too_many_inputs)
foreach(index RANGE 1 257)
    list(APPEND too_many_inputs "not-read-${index}.jpg")
endforeach()
execute_process(
    COMMAND "${NUDGLET_CLI}" image exif-timestamp-correct ${too_many_inputs} --json
    RESULT_VARIABLE too_many_result OUTPUT_VARIABLE too_many_output ERROR_VARIABLE too_many_error)
if(NOT too_many_result EQUAL 2)
    message(FATAL_ERROR "More than 256 inputs should be rejected before files are read (got ${too_many_result}): ${too_many_error} ${too_many_output}")
endif()
string(FIND "${too_many_output}" "between 1 and 256" too_many_limit_found)
if(too_many_limit_found EQUAL -1)
    message(FATAL_ERROR "The CLI did not report the batch item bound: ${too_many_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image exif-timestamp-correct "${input_file}" --write --json
    RESULT_VARIABLE missing_output_result OUTPUT_VARIABLE missing_output ERROR_VARIABLE missing_output_error)
if(NOT missing_output_result EQUAL 2)
    message(FATAL_ERROR "--write without --output should return exit code 2 (got ${missing_output_result}): ${missing_output_error} ${missing_output}")
endif()
string(FIND "${missing_output}" "requires an explicit --output path or --output-dir" output_required_found)
if(output_required_found EQUAL -1)
    message(FATAL_ERROR "--write without --output did not explain the required destination: ${missing_output}")
endif()
