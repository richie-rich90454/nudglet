if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY OR NOT DEFINED SOURCE_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI, TEST_DIRECTORY, and SOURCE_DIRECTORY are required")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(template "${SOURCE_DIRECTORY}/examples/workflow-composer-template.json")
set(overrides "${TEST_DIRECTORY}/inputs.json")
set(input_file "${TEST_DIRECTORY}/sample.txt")
file(WRITE "${input_file}" "Nudglet workflow fixture\n")
file(TO_CMAKE_PATH "${input_file}" input_file_json)
file(WRITE "${overrides}" "{\"file\":{\"type\":\"file_path\",\"value\":\"${input_file_json}\"}}")

execute_process(
    COMMAND "${NUDGLET_CLI}" workflow validate --definition "${template}"
    RESULT_VARIABLE validate_result OUTPUT_VARIABLE validate_output ERROR_VARIABLE validate_error)
if(NOT validate_result EQUAL 0 OR NOT validate_output MATCHES "\"valid\": true")
    message(FATAL_ERROR "Workflow validation failed (${validate_result}): ${validate_error} ${validate_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" workflow preview --definition "${template}" --inputs "${overrides}"
    RESULT_VARIABLE preview_result OUTPUT_VARIABLE preview_output ERROR_VARIABLE preview_error)
if(NOT preview_result EQUAL 0 OR NOT preview_output MATCHES "\"operations_executed\": false")
    message(FATAL_ERROR "Workflow preview failed (${preview_result}): ${preview_error} ${preview_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" workflow template-instantiate --template "${template}" --inputs "${overrides}"
    RESULT_VARIABLE instantiate_result OUTPUT_VARIABLE instantiate_output ERROR_VARIABLE instantiate_error)
string(FIND "${instantiate_output}" "\"missing_required_inputs\": []" instantiate_missing_found)
if(NOT instantiate_result EQUAL 0 OR instantiate_missing_found EQUAL -1)
    message(FATAL_ERROR "Workflow template instantiation failed (${instantiate_result}): ${instantiate_error} ${instantiate_output}")
endif()

set(catalog "${TEST_DIRECTORY}/workflow-template-catalog.json")
file(REMOVE "${catalog}")
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow template-catalog save --template "${template}" --catalog "${catalog}"
    RESULT_VARIABLE catalog_save_result OUTPUT_VARIABLE catalog_save_output ERROR_VARIABLE catalog_save_error)
if(NOT catalog_save_result EQUAL 0 OR NOT catalog_save_output MATCHES "\"saved\": true")
    message(FATAL_ERROR "Workflow catalog save failed (${catalog_save_result}): ${catalog_save_error} ${catalog_save_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" workflow template-catalog save --template "${template}" --catalog "${catalog}"
    RESULT_VARIABLE catalog_duplicate_result OUTPUT_VARIABLE catalog_duplicate_output ERROR_VARIABLE catalog_duplicate_error)
if(NOT catalog_duplicate_result EQUAL 2 OR NOT catalog_duplicate_output MATCHES "--replace")
    message(FATAL_ERROR "Workflow catalog silently replaced an existing item (${catalog_duplicate_result}): ${catalog_duplicate_error} ${catalog_duplicate_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" workflow template-catalog save --template "${template}" --catalog "${catalog}" --replace
    RESULT_VARIABLE catalog_replace_result OUTPUT_VARIABLE catalog_replace_output ERROR_VARIABLE catalog_replace_error)
if(NOT catalog_replace_result EQUAL 0 OR NOT catalog_replace_output MATCHES "\"replaced\": true")
    message(FATAL_ERROR "Explicit workflow catalog replacement failed (${catalog_replace_result}): ${catalog_replace_error} ${catalog_replace_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" workflow template-catalog list --catalog "${catalog}"
    RESULT_VARIABLE catalog_list_result OUTPUT_VARIABLE catalog_list_output ERROR_VARIABLE catalog_list_error)
if(NOT catalog_list_result EQUAL 0 OR NOT catalog_list_output MATCHES "identify-selected-file")
    message(FATAL_ERROR "Workflow catalog listing failed (${catalog_list_result}): ${catalog_list_error} ${catalog_list_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" workflow template-catalog instantiate --id identify-selected-file
            --catalog "${catalog}" --inputs "${overrides}"
    RESULT_VARIABLE catalog_instantiate_result OUTPUT_VARIABLE catalog_instantiate_output ERROR_VARIABLE catalog_instantiate_error)
string(FIND "${catalog_instantiate_output}" "\"missing_required_inputs\": []" catalog_instantiate_missing_found)
if(NOT catalog_instantiate_result EQUAL 0 OR catalog_instantiate_missing_found EQUAL -1)
    message(FATAL_ERROR "Workflow catalog instantiation failed (${catalog_instantiate_result}): ${catalog_instantiate_error} ${catalog_instantiate_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" workflow template-catalog remove --id identify-selected-file --catalog "${catalog}"
    RESULT_VARIABLE catalog_remove_result OUTPUT_VARIABLE catalog_remove_output ERROR_VARIABLE catalog_remove_error)
if(NOT catalog_remove_result EQUAL 0 OR NOT catalog_remove_output MATCHES "\"removed\": true")
    message(FATAL_ERROR "Workflow catalog removal failed (${catalog_remove_result}): ${catalog_remove_error} ${catalog_remove_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" workflow template-catalog list --catalog "${catalog}"
    RESULT_VARIABLE catalog_empty_result OUTPUT_VARIABLE catalog_empty_output ERROR_VARIABLE catalog_empty_error)
string(FIND "${catalog_empty_output}" "\"templates\": []" catalog_empty_found)
if(NOT catalog_empty_result EQUAL 0 OR catalog_empty_found EQUAL -1)
    message(FATAL_ERROR "Workflow catalog was not empty after removal (${catalog_empty_result}): ${catalog_empty_error} ${catalog_empty_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" workflow run --definition "${template}" --inputs "${overrides}"
    RESULT_VARIABLE run_result OUTPUT_VARIABLE run_output ERROR_VARIABLE run_error)
if(NOT run_result EQUAL 0 OR NOT run_output MATCHES "\"succeeded_count\": 1")
    message(FATAL_ERROR "Workflow run failed (${run_result}): ${run_error} ${run_output}")
endif()

set(branch_template "${SOURCE_DIRECTORY}/examples/workflow-composer-branching-template.json")
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow validate --definition "${branch_template}"
    RESULT_VARIABLE branch_validate_result OUTPUT_VARIABLE branch_validate_output ERROR_VARIABLE branch_validate_error)
if(NOT branch_validate_result EQUAL 0 OR NOT branch_validate_output MATCHES "\"valid\": true")
    message(FATAL_ERROR "Branching workflow validation failed (${branch_validate_result}): ${branch_validate_error} ${branch_validate_output}")
endif()

set(pdf_file "${TEST_DIRECTORY}/preview-only.pdf")
file(WRITE "${pdf_file}" "This fixture is intentionally not executed by preview.\n")
file(TO_CMAKE_PATH "${pdf_file}" pdf_file_json)
file(WRITE "${overrides}" "{\"file\":{\"type\":\"file_path\",\"value\":\"${pdf_file_json}\"},\"audit_fonts\":{\"type\":\"boolean\",\"value\":true}}")
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow preview --definition "${branch_template}" --inputs "${overrides}"
    RESULT_VARIABLE branch_preview_result OUTPUT_VARIABLE branch_preview_output ERROR_VARIABLE branch_preview_error)
if(NOT branch_preview_result EQUAL 0 OR NOT branch_preview_output MATCHES "\"operation_count\": 1" OR
   NOT branch_preview_output MATCHES "\"operations_executed\": false" OR
   NOT branch_preview_output MATCHES "\"state\": \"skipped\"")
    message(FATAL_ERROR "Branching workflow preview failed (${branch_preview_result}): ${branch_preview_error} ${branch_preview_output}")
endif()

set(invalid_defaults "${TEST_DIRECTORY}/invalid-defaults.json")
file(WRITE "${invalid_defaults}" [=[
{"schema_version":1,"workflow_id":"invalid-default","name":"Invalid default","inputs":[{"name":"message","type":"text","required":true}],"default_inputs":{"message":{"type":"number","value":4}},"outputs":[],"steps":[]}
]=])
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow validate --definition "${invalid_defaults}"
    RESULT_VARIABLE invalid_defaults_result OUTPUT_VARIABLE invalid_defaults_output ERROR_VARIABLE invalid_defaults_error)
if(NOT invalid_defaults_result EQUAL 1 OR NOT invalid_defaults_output MATCHES "default_inputs")
    message(FATAL_ERROR "Invalid workflow defaults were not rejected (${invalid_defaults_result}): ${invalid_defaults_error} ${invalid_defaults_output}")
endif()

set(missing_output_definition "${TEST_DIRECTORY}/missing-output.json")
file(WRITE "${missing_output_definition}" [=[
{"schema_version":1,"workflow_id":"missing-output","name":"Missing output","inputs":[{"name":"run_identify","type":"boolean","required":true},{"name":"file","type":"file_path","required":true}],"outputs":[{"name":"report_json","type":"text","source":{"scope":"step_output","name":"identify","output_name":"report_json"},"required":true}],"steps":[{"type":"condition","step_id":"choose","left":{"reference":{"scope":"workflow_input","name":"run_identify"}},"comparison":"equal"},{"type":"operation","step_id":"identify","operation_id":"nudglet.capability.071","inputs":{"file":{"reference":{"scope":"workflow_input","name":"file"}}},"guard":{"reference":{"scope":"step_output","name":"choose","output_name":"result"},"run_when":true}}]}
]=])
file(TO_CMAKE_PATH "${input_file}" input_file_json)
file(WRITE "${overrides}" "{\"run_identify\":{\"type\":\"boolean\",\"value\":false},\"file\":{\"type\":\"file_path\",\"value\":\"${input_file_json}\"}}")
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow run --definition "${missing_output_definition}" --inputs "${overrides}"
    RESULT_VARIABLE missing_output_result OUTPUT_VARIABLE missing_output_output ERROR_VARIABLE missing_output_error)
if(NOT missing_output_result EQUAL 1 OR NOT missing_output_output MATCHES "\"terminal_error\"")
    message(FATAL_ERROR "A missing required output did not fail the workflow command (${missing_output_result}): ${missing_output_error} ${missing_output_output}")
endif()

set(adapter_template "${SOURCE_DIRECTORY}/examples/workflow-composer-local-diagnostics.json")
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow validate --definition "${adapter_template}"
    RESULT_VARIABLE adapter_validate_result OUTPUT_VARIABLE adapter_validate_output ERROR_VARIABLE adapter_validate_error)
if(NOT adapter_validate_result EQUAL 0 OR NOT adapter_validate_output MATCHES "\"valid\": true")
    message(FATAL_ERROR "The local diagnostic workflow adapters were not all registered with typed ports (${adapter_validate_result}): ${adapter_validate_error} ${adapter_validate_output}")
endif()

set(media_input "${SOURCE_DIRECTORY}/tests/fixtures/workflow-composer-minimal.mp4")
if(NOT EXISTS "${media_input}")
    message(FATAL_ERROR "The bounded minimal MP4 fixture is missing: ${media_input}")
endif()
file(TO_CMAKE_PATH "${media_input}" media_input_json)
set(header_input "${TEST_DIRECTORY}/adapter-authentication-headers.txt")
file(WRITE "${header_input}" "From: Alice Example <alice@example.com>\nAuthentication-Results: mx.example.net; spf=pass smtp.mailfrom=alice@example.com; dkim=pass header.d=example.com\nReceived: from mx1.example.net by mx2.example.org; Tue, 1 Jan 2030 00:00:00 +0000\n")
file(TO_CMAKE_PATH "${header_input}" header_input_json)
set(adapter_inputs "${TEST_DIRECTORY}/local-diagnostics-inputs.json")
file(WRITE "${adapter_inputs}" "{\"media_file\":{\"type\":\"file_path\",\"value\":\"${media_input_json}\"},\"header_file\":{\"type\":\"file_path\",\"value\":\"${header_input_json}\"}}")
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow run --definition "${adapter_template}" --inputs "${adapter_inputs}"
    RESULT_VARIABLE adapter_run_result OUTPUT_VARIABLE adapter_run_output ERROR_VARIABLE adapter_run_error)
if(NOT adapter_run_result EQUAL 1 OR NOT adapter_run_output MATCHES "\"failed_count\": 1" OR
   NOT adapter_run_output MATCHES "\"succeeded_count\": 3" OR
   NOT adapter_run_output MATCHES "example.com")
    message(FATAL_ERROR "The local media and email adapters did not return bounded workflow results (${adapter_run_result}): ${adapter_run_error} ${adapter_run_output}")
endif()
string(FIND "${adapter_run_output}" "alice@" adapter_local_part_found)
if(NOT adapter_local_part_found EQUAL -1)
    message(FATAL_ERROR "The email authentication adapter exposed a local part: ${adapter_run_output}")
endif()
string(FIND "${adapter_run_output}" "adapter-authentication-headers.txt" adapter_path_found)
if(NOT adapter_path_found EQUAL -1)
    message(FATAL_ERROR "The email authentication adapter exposed the selected path: ${adapter_run_output}")
endif()

set(web_file_template "${SOURCE_DIRECTORY}/examples/workflow-composer-web-and-file-review.json")
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow validate --definition "${web_file_template}"
    RESULT_VARIABLE web_validate_result OUTPUT_VARIABLE web_validate_output ERROR_VARIABLE web_validate_error)
if(NOT web_validate_result EQUAL 0 OR NOT web_validate_output MATCHES "\"valid\": true")
    message(FATAL_ERROR "The five web/file workflow adapters were not registered with typed ports (${web_validate_result}): ${web_validate_error} ${web_validate_output}")
endif()

set(file_review_template "${SOURCE_DIRECTORY}/examples/workflow-composer-file-review.json")
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow validate --definition "${file_review_template}"
    RESULT_VARIABLE file_review_validate_result OUTPUT_VARIABLE file_review_validate_output
    ERROR_VARIABLE file_review_validate_error)
if(NOT file_review_validate_result EQUAL 0 OR NOT file_review_validate_output MATCHES "\"valid\": true")
    message(FATAL_ERROR "The filename, snapshot, subtitle, and metadata review workflow adapters were not registered with typed ports (${file_review_validate_result}): ${file_review_validate_error} ${file_review_validate_output}")
endif()

set(workflow_links "${TEST_DIRECTORY}/workflow-links.md")
file(WRITE "${workflow_links}" "https://example.org/page?utm_source=mail&id=7 and https://example.org/page?id=7\n")
set(workflow_har "${TEST_DIRECTORY}/workflow.har")
file(WRITE "${workflow_har}" [=[{"log":{"version":"1.2","creator":{"name":"fixture","version":"1"},"entries":[{"startedDateTime":"2025-04-05T10:00:02.000Z","time":10,"request":{"method":"GET","url":"https://example.org/?token=private-har-value","headers":[],"cookies":[],"queryString":[],"headersSize":-1,"bodySize":0},"response":{"status":200,"statusText":"OK","headers":[],"cookies":[],"content":{"mimeType":"text/html","size":0,"compression":0},"headersSize":-1,"bodySize":-1,"redirectURL":""},"timings":{}}]}}]=])
set(left_tree "${TEST_DIRECTORY}/left-tree")
set(right_tree "${TEST_DIRECTORY}/right-tree")
set(duplicate_tree "${TEST_DIRECTORY}/duplicate-tree")
file(MAKE_DIRECTORY "${left_tree}" "${right_tree}" "${duplicate_tree}")
file(WRITE "${left_tree}/changed.txt" "before\n")
file(WRITE "${right_tree}/changed.txt" "after\n")
file(WRITE "${right_tree}/added.txt" "new\n")
file(WRITE "${duplicate_tree}/copy-a.bin" "same-content\n")
file(WRITE "${duplicate_tree}/copy-b.bin" "same-content\n")
set(directory_review_definition "${TEST_DIRECTORY}/workflow-file-review.json")
file(WRITE "${directory_review_definition}" [=[
{"schema_version":1,"workflow_id":"directory-review","name":"Directory review","inputs":[{"name":"directory","type":"file_path","required":true}],"outputs":[{"name":"filename_report","type":"text","source":{"scope":"step_output","name":"filename_review","output_name":"report_json"}},{"name":"snapshot_report","type":"text","source":{"scope":"step_output","name":"snapshot","output_name":"report_json"}}],"steps":[{"type":"operation","step_id":"filename_review","operation_id":"nudglet.capability.076","inputs":{"directory":{"reference":{"scope":"workflow_input","name":"directory"}}}},{"type":"operation","step_id":"snapshot","operation_id":"nudglet.capability.080","inputs":{"directory":{"reference":{"scope":"workflow_input","name":"directory"}}}}]}
]=])
file(TO_CMAKE_PATH "${duplicate_tree}" directory_review_path_json)
set(directory_review_inputs "${TEST_DIRECTORY}/workflow-file-review-inputs.json")
file(WRITE "${directory_review_inputs}" "{\"directory\":{\"type\":\"file_path\",\"value\":\"${directory_review_path_json}\"}}")
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow run --definition "${directory_review_definition}"
            --inputs "${directory_review_inputs}"
    RESULT_VARIABLE directory_review_result OUTPUT_VARIABLE directory_review_output
    ERROR_VARIABLE directory_review_error)
if(NOT directory_review_result EQUAL 0 OR NOT directory_review_output MATCHES "\"succeeded_count\": 2" OR
   NOT directory_review_output MATCHES "filename_report" OR NOT directory_review_output MATCHES "snapshot_report")
    message(FATAL_ERROR "The filename portability and folder snapshot workflow adapters did not execute successfully (${directory_review_result}): ${directory_review_error} ${directory_review_output}")
endif()
file(TO_CMAKE_PATH "${workflow_links}" workflow_links_json)
file(TO_CMAKE_PATH "${workflow_har}" workflow_har_json)
file(TO_CMAKE_PATH "${left_tree}" left_tree_json)
file(TO_CMAKE_PATH "${right_tree}" right_tree_json)
file(TO_CMAKE_PATH "${duplicate_tree}" duplicate_tree_json)
set(web_inputs "${TEST_DIRECTORY}/web-file-inputs.json")
file(WRITE "${web_inputs}" "{\"url\":{\"type\":\"text\",\"value\":\"https://example.org/path?utm_source=mail&id=7\"},\"compare_url\":{\"type\":\"text\",\"value\":\"https://example.org/path?id=7\"},\"links_file\":{\"type\":\"file_path\",\"value\":\"${workflow_links_json}\"},\"har_file\":{\"type\":\"file_path\",\"value\":\"${workflow_har_json}\"},\"left_directory\":{\"type\":\"file_path\",\"value\":\"${left_tree_json}\"},\"right_directory\":{\"type\":\"file_path\",\"value\":\"${right_tree_json}\"},\"duplicates_directory\":{\"type\":\"file_path\",\"value\":\"${duplicate_tree_json}\"}}")
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow run --definition "${web_file_template}" --inputs "${web_inputs}"
    RESULT_VARIABLE web_run_result OUTPUT_VARIABLE web_run_output ERROR_VARIABLE web_run_error)
if(NOT web_run_result EQUAL 0 OR NOT web_run_output MATCHES "\"succeeded_count\": 6")
    message(FATAL_ERROR "The six bounded web/file adapters did not complete (${web_run_result}): ${web_run_error} ${web_run_output}")
endif()
string(FIND "${web_run_output}" "workflow-links.md" web_selected_path_index)
string(FIND "${web_run_output}" "private-har-value" web_har_secret_index)
if(NOT web_selected_path_index EQUAL -1 OR NOT web_har_secret_index EQUAL -1)
    message(FATAL_ERROR "A workflow adapter report exposed a selected input path or HAR source metadata: ${web_run_output}")
endif()

set(image_review_definition "${TEST_DIRECTORY}/workflow-image-review.json")
file(WRITE "${image_review_definition}" [=[
{"schema_version":1,"workflow_id":"image-review","name":"Read-only image review",
"inputs":[{"name":"image_file","type":"file_path","required":true},{"name":"profile_file","type":"file_path","required":true}],
"outputs":[],"steps":[
{"type":"operation","step_id":"metadata-audit","operation_id":"nudglet.capability.021","on_failure":"continue_independent_steps","inputs":{"file":{"reference":{"scope":"workflow_input","name":"image_file"}}}},
{"type":"operation","step_id":"icc-inspect","operation_id":"nudglet.capability.025","on_failure":"continue_independent_steps","inputs":{"file":{"reference":{"scope":"workflow_input","name":"profile_file"}},"expected_space":{"literal":{"type":"text","value":"rgb"}}}},
{"type":"operation","step_id":"format-doctor","operation_id":"nudglet.capability.027","on_failure":"continue_independent_steps","inputs":{"file":{"reference":{"scope":"workflow_input","name":"image_file"}}}},
{"type":"operation","step_id":"animation-integrity","operation_id":"nudglet.capability.028","inputs":{"file":{"reference":{"scope":"workflow_input","name":"image_file"}}}}
]}
]=])
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow validate --definition "${image_review_definition}"
    RESULT_VARIABLE image_review_validate_result OUTPUT_VARIABLE image_review_validate_output
    ERROR_VARIABLE image_review_validate_error)
if(NOT image_review_validate_result EQUAL 0 OR NOT image_review_validate_output MATCHES "\"valid\": true")
    message(FATAL_ERROR "The four typed image workflow operations were not registered (${image_review_validate_result}): ${image_review_validate_error} ${image_review_validate_output}")
endif()
file(TO_CMAKE_PATH "${media_input}" image_review_input_path)
set(image_review_inputs "${TEST_DIRECTORY}/workflow-image-review-inputs.json")
file(WRITE "${image_review_inputs}" "{\"image_file\":{\"type\":\"file_path\",\"value\":\"${image_review_input_path}\"},\"profile_file\":{\"type\":\"file_path\",\"value\":\"${image_review_input_path}\"}}")
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow run --definition "${image_review_definition}"
            --inputs "${image_review_inputs}"
    RESULT_VARIABLE image_review_run_result OUTPUT_VARIABLE image_review_run_output
    ERROR_VARIABLE image_review_run_error)
# report_json is a text port, so its JSON is escaped inside the workflow envelope.
string(FIND "${image_review_run_output}" [=[\"container\": \"unknown\"]=] image_review_container_index)
if(NOT image_review_run_result EQUAL 1 OR NOT image_review_run_output MATCHES "\"succeeded_count\": 1" OR
   NOT image_review_run_output MATCHES "\"failed_count\": 3" OR
   NOT image_review_run_output MATCHES "metadata-audit" OR NOT image_review_run_output MATCHES "icc-inspect" OR
   NOT image_review_run_output MATCHES "format-doctor" OR NOT image_review_run_output MATCHES "animation-integrity" OR
   image_review_container_index EQUAL -1)
    message(FATAL_ERROR "The bounded image workflow adapters did not dispatch and return structured reports (${image_review_run_result}): ${image_review_run_error} ${image_review_run_output}")
endif()
string(FIND "${image_review_run_output}" "workflow-composer-minimal.mp4" image_review_path_index)
if(NOT image_review_path_index EQUAL -1)
    message(FATAL_ERROR "The animated image adapter leaked its selected file path into workflow results: ${image_review_run_output}")
endif()

set(unsafe_image_review_definition "${TEST_DIRECTORY}/workflow-image-review-unsafe.json")
file(WRITE "${unsafe_image_review_definition}" [=[
{"schema_version":1,"workflow_id":"image-review-unsafe","name":"Reject output option",
"inputs":[{"name":"image_file","type":"file_path","required":true}],"outputs":[],
"steps":[{"type":"operation","step_id":"metadata-audit","operation_id":"nudglet.capability.021",
"inputs":{"file":{"reference":{"scope":"workflow_input","name":"image_file"}},
"output":{"literal":{"type":"file_path","value":"must-not-be-created.png"}}}}]}
]=])
execute_process(
    COMMAND "${NUDGLET_CLI}" workflow validate --definition "${unsafe_image_review_definition}"
    RESULT_VARIABLE unsafe_image_review_result OUTPUT_VARIABLE unsafe_image_review_output
    ERROR_VARIABLE unsafe_image_review_error)
if(NOT unsafe_image_review_result EQUAL 1 OR NOT unsafe_image_review_output MATCHES "\"valid\": false")
    message(FATAL_ERROR "The metadata workflow accepted an unregistered write-output option (${unsafe_image_review_result}): ${unsafe_image_review_error} ${unsafe_image_review_output}")
endif()
