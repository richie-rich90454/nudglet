if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY OR NOT DEFINED BATCH_QUEUE_FIXTURE)
    message(FATAL_ERROR "NUDGLET_CLI, TEST_DIRECTORY, and BATCH_QUEUE_FIXTURE are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/results")
execute_process(COMMAND "${BATCH_QUEUE_FIXTURE}" "${TEST_DIRECTORY}"
    RESULT_VARIABLE fixture_result OUTPUT_VARIABLE fixture_output ERROR_VARIABLE fixture_error)
if(NOT fixture_result EQUAL 0)
    message(FATAL_ERROR "Could not create audio queue fixtures: ${fixture_error} ${fixture_output}")
endif()
set(pdf "%PDF-1.4\n")
string(LENGTH "${pdf}" object_one_offset)
string(APPEND pdf "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n")
string(LENGTH "${pdf}" object_two_offset)
string(APPEND pdf "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n")
string(LENGTH "${pdf}" object_three_offset)
string(APPEND pdf "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << >> >>\nendobj\n")
string(LENGTH "${pdf}" xref_offset)
function(pad_xref_offset output_name input_value)
    string(LENGTH "${input_value}" digit_count)
    math(EXPR zero_count "10 - ${digit_count}")
    string(REPEAT "0" ${zero_count} prefix)
    set(${output_name} "${prefix}${input_value}" PARENT_SCOPE)
endfunction()
pad_xref_offset(object_one_offset_padded "${object_one_offset}")
pad_xref_offset(object_two_offset_padded "${object_two_offset}")
pad_xref_offset(object_three_offset_padded "${object_three_offset}")
string(APPEND pdf "xref\n0 4\n0000000000 65535 f \n${object_one_offset_padded} 00000 n \n${object_two_offset_padded} 00000 n \n${object_three_offset_padded} 00000 n \n")
string(APPEND pdf "trailer\n<< /Size 4 /Root 1 0 R >>\nstartxref\n${xref_offset}\n%%EOF\n")
set(pdf_file "${TEST_DIRECTORY}/minimal.pdf")
# The xref offsets above assume LF; file(WRITE) would store CRLF on Windows and invalidate them.
file(CONFIGURE OUTPUT "${pdf_file}" CONTENT "${pdf}" NEWLINE_STYLE UNIX)
set(profile_file "${TEST_DIRECTORY}/profile.json")
file(WRITE "${profile_file}" "{\"profile\":{\"profile_id\":\"queue-fixture\",\"minimum_page_count\":1}}")
file(TO_CMAKE_PATH "${pdf_file}" pdf_path_json)
file(TO_CMAKE_PATH "${profile_file}" profile_path_json)
file(TO_CMAKE_PATH "${TEST_DIRECTORY}/queue-audio.raw" raw_audio_path_json)
file(TO_CMAKE_PATH "${TEST_DIRECTORY}/queue-audio.wav" wave_audio_path_json)
file(TO_CMAKE_PATH "${TEST_DIRECTORY}/queue-image.png" provenance_path_json)
file(TO_CMAKE_PATH "${TEST_DIRECTORY}/queue-video.mp4" triage_path_json)
file(TO_CMAKE_PATH "${TEST_DIRECTORY}/queue-archive.zip" archive_path_json)
set(unicode_file "${TEST_DIRECTORY}/unicode.txt")
file(WRITE "${unicode_file}" "Plain ASCII queue fixture.\n")
file(TO_CMAKE_PATH "${unicode_file}" unicode_path_json)
set(har_file "${TEST_DIRECTORY}/timeline.har")
file(WRITE "${har_file}"
    "{\"log\":{\"version\":\"1.2\",\"creator\":{\"name\":\"fixture\",\"version\":\"1\"},\"entries\":[]}}")
file(TO_CMAKE_PATH "${har_file}" har_path_json)
set(email_file "${TEST_DIRECTORY}/message.eml")
file(WRITE "${email_file}" "From: sender@example.test\nTo: team@example.test\nSubject: queue fixture\n\nBody text.\n")
file(TO_CMAKE_PATH "${email_file}" email_path_json)
set(queue_manifest "${TEST_DIRECTORY}/queue.json")
file(WRITE "${queue_manifest}"
    "{\"schema_version\":1,\"items\":["
    "{\"work_id\":\"structure\",\"operation_id\":\"nudglet.capability.014\",\"inputs\":[{\"reference\":\"doc\",\"path\":\"${pdf_path_json}\"}],\"options\":{}},"
    "{\"work_id\":\"fonts\",\"operation_id\":\"nudglet.capability.018\",\"inputs\":[{\"reference\":\"doc\",\"path\":\"${pdf_path_json}\"}],\"options\":{}},"
    "{\"work_id\":\"identity\",\"operation_id\":\"nudglet.capability.071\",\"inputs\":[{\"reference\":\"doc\",\"path\":\"${pdf_path_json}\"}],\"options\":{}},"
    "{\"work_id\":\"forms\",\"operation_id\":\"nudglet.capability.019\",\"inputs\":[{\"reference\":\"doc\",\"path\":\"${pdf_path_json}\"}],\"options\":{}},"
    "{\"work_id\":\"preflight\",\"operation_id\":\"nudglet.capability.020\",\"inputs\":[{\"reference\":\"doc\",\"path\":\"${pdf_path_json}\"}],\"options\":{\"profile\":\"${profile_path_json}\"}},"
    "{\"work_id\":\"loudness\",\"operation_id\":\"nudglet.capability.085\",\"inputs\":[{\"reference\":\"raw-audio\",\"path\":\"${raw_audio_path_json}\"}],\"options\":{\"layout\":\"stereo\",\"source\":\"raw\",\"sample_format\":\"s16le\",\"sample_rate\":\"48000\"}},"
    "{\"work_id\":\"compatibility\",\"operation_id\":\"nudglet.capability.086\",\"inputs\":[{\"reference\":\"wave-audio\",\"path\":\"${wave_audio_path_json}\"}],\"options\":{\"target\":\"mp4\"}},"
    "{\"work_id\":\"provenance\",\"operation_id\":\"nudglet.capability.024\",\"inputs\":[{\"reference\":\"image\",\"path\":\"${provenance_path_json}\"}],\"options\":{}},"
    "{\"work_id\":\"unicode\",\"operation_id\":\"nudglet.capability.031\",\"inputs\":[{\"reference\":\"text\",\"path\":\"${unicode_path_json}\"}],\"options\":{}},"
    "{\"work_id\":\"har-timeline\",\"operation_id\":\"nudglet.capability.067\",\"inputs\":[{\"reference\":\"har\",\"path\":\"${har_path_json}\"}],\"options\":{}},"
    "{\"work_id\":\"archive-preflight\",\"operation_id\":\"nudglet.capability.074\",\"inputs\":[{\"reference\":\"archive\",\"path\":\"${archive_path_json}\"}],\"options\":{}},"
    "{\"work_id\":\"audio-gaps\",\"operation_id\":\"nudglet.capability.084\",\"inputs\":[{\"reference\":\"wave-audio\",\"path\":\"${wave_audio_path_json}\"}],\"options\":{}},"
    "{\"work_id\":\"triage\",\"operation_id\":\"nudglet.capability.089\",\"inputs\":[{\"reference\":\"video\",\"path\":\"${triage_path_json}\"}],\"options\":{}},"
    "{\"work_id\":\"email-auth\",\"operation_id\":\"nudglet.capability.096\",\"inputs\":[{\"reference\":\"email\",\"path\":\"${email_path_json}\"}],\"options\":{}}]}")
set(output_manifest "${TEST_DIRECTORY}/queue-result.json")
execute_process(
    COMMAND "${NUDGLET_CLI}" batch run --manifest "${queue_manifest}"
        --output-directory "${TEST_DIRECTORY}/results" --output-manifest "${output_manifest}"
        --max-concurrency 2
    RESULT_VARIABLE queue_result OUTPUT_VARIABLE queue_output ERROR_VARIABLE queue_error)
if(NOT queue_result EQUAL 0)
    message(FATAL_ERROR "Batch queue failed (${queue_result}): ${queue_error} ${queue_output}")
endif()
string(FIND "${queue_output}" "\"succeeded_count\": 14" succeeded_found)
string(FIND "${queue_output}" "\"failed_count\": 0" failed_found)
if(succeeded_found EQUAL -1 OR failed_found EQUAL -1)
    message(FATAL_ERROR "Batch result omitted expected item counts: ${queue_output}")
endif()
foreach(result_name structure fonts identity forms preflight loudness compatibility provenance unicode
        har-timeline archive-preflight audio-gaps triage email-auth)
    if(NOT EXISTS "${TEST_DIRECTORY}/results/${result_name}.json")
        message(FATAL_ERROR "Batch queue did not publish ${result_name}.json")
    endif()
endforeach()
if(NOT EXISTS "${output_manifest}")
    message(FATAL_ERROR "Batch queue did not publish its output manifest")
endif()
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/results-resume")
set(resumed_manifest "${TEST_DIRECTORY}/queue-resumed.json")
execute_process(
    COMMAND "${NUDGLET_CLI}" batch run --resume-manifest "${output_manifest}"
        --output-directory "${TEST_DIRECTORY}/results-resume" --output-manifest "${resumed_manifest}"
        --max-attempts 2
    RESULT_VARIABLE resume_result OUTPUT_VARIABLE resume_output ERROR_VARIABLE resume_error)
if(NOT resume_result EQUAL 0)
    message(FATAL_ERROR "Batch queue resume failed (${resume_result}): ${resume_error} ${resume_output}")
endif()
string(FIND "${resume_output}" "\"schema_version\": 2" resume_schema_found)
string(FIND "${resume_output}" "\"request\"" resume_request_found)
string(FIND "${resume_output}" "\"succeeded_count\": 14" resume_succeeded_found)
if(resume_schema_found EQUAL -1 OR resume_request_found EQUAL -1 OR resume_succeeded_found EQUAL -1)
    message(FATAL_ERROR "Resumed result omitted its bounded request or preserved outcomes: ${resume_output}")
endif()
file(GLOB resumed_item_reports "${TEST_DIRECTORY}/results-resume/*.json")
if(resumed_item_reports)
    message(FATAL_ERROR "Resume reran already successful work: ${resumed_item_reports}")
endif()
