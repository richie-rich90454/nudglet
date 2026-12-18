# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/output")
string(CONCAT message_text
    "From: sender@example.test\r\n"
    "Message-ID: <private-message-id@example.test>\r\n"
    "MIME-Version: 1.0\r\n"
    "Content-Type: multipart/mixed; boundary=sample-boundary\r\n\r\n"
    "--sample-boundary\r\n"
    "Content-Type: application/octet-stream\r\n"
    "Content-Disposition: attachment; filename=../../first.bin\r\n"
    "Content-Transfer-Encoding: base64\r\n\r\n"
    "aGVsbG8=\r\n"
    "--sample-boundary\r\n"
    "Content-Type: application/octet-stream\r\n"
    "Content-Disposition: attachment; filename=duplicate.bin\r\n"
    "Content-Transfer-Encoding: base64\r\n\r\n"
    "aGVsbG8=\r\n"
    "--sample-boundary\r\n"
    "Content-Type: multipart/mixed; boundary=attached-boundary\r\n"
    "Content-Disposition: attachment; filename=forwarded-container.mime\r\n\r\n"
    "--attached-boundary\r\n"
    "Content-Type: message/rfc822\r\n"
    "Content-Disposition: attachment; filename=forwarded-message.eml\r\n\r\n"
    "From: forwarded@example.test\r\n"
    "MIME-Version: 1.0\r\n"
    "Content-Type: multipart/mixed; boundary=forwarded-boundary\r\n\r\n"
    "--forwarded-boundary\r\n"
    "Content-Type: text/plain; name=nested.txt\r\n"
    "Content-Disposition: attachment; filename=../../nested.txt\r\n"
    "Content-Transfer-Encoding: base64\r\n\r\n"
    "bmVzdGVk\r\n"
    "--forwarded-boundary\r\n"
    "Content-Type: text/plain\r\n\r\n"
    "unmarked\r\n"
    "--forwarded-boundary--\r\n"
    "--attached-boundary--\r\n"
    "--sample-boundary--\r\n")
# CMake text-mode writes turn every LF into CRLF on Windows, which would corrupt
# the MIME delimiters of a fixture that already contains CRLF. Write LF-only:
# Windows yields proper CRLF, and the parser also accepts LF on other platforms.
string(REPLACE "\r\n" "\n" message_text "${message_text}")
file(WRITE "${TEST_DIRECTORY}/message.eml" "${message_text}")

execute_process(
    COMMAND "${NUDGLET_CLI}" mail extract-attachments
        --input "${TEST_DIRECTORY}/message.eml"
        --output-dir "${TEST_DIRECTORY}/output"
        --json
    RESULT_VARIABLE extract_result
    OUTPUT_VARIABLE extract_output
    ERROR_VARIABLE extract_error
)
string(JSON message_count ERROR_VARIABLE messages_json_error GET "${extract_output}" messages_scanned)
string(JSON unique_count ERROR_VARIABLE unique_json_error GET "${extract_output}" unique_attachments_written)
string(JSON duplicate_count ERROR_VARIABLE duplicate_json_error GET "${extract_output}" duplicate_attachments)
string(JSON record_count ERROR_VARIABLE records_json_error LENGTH "${extract_output}" attachments)
string(JSON source_name ERROR_VARIABLE source_json_error GET "${extract_output}" attachments 0 source file)
if(NOT extract_result EQUAL 0 OR messages_json_error OR unique_json_error OR duplicate_json_error OR
   records_json_error OR source_json_error OR NOT message_count EQUAL 1 OR NOT unique_count EQUAL 3 OR
   NOT duplicate_count EQUAL 1 OR NOT record_count EQUAL 4 OR NOT source_name STREQUAL "message.eml")
    message(FATAL_ERROR "Extraction should traverse the attached multipart and forwarded message, write unique payloads, and reuse duplicates (${extract_result}): ${extract_error}\n${extract_output}")
endif()
string(FIND "${extract_output}" "private-message-id@example.test" message_id_position)
if(NOT message_id_position EQUAL -1)
    message(FATAL_ERROR "Default extraction output exposed a Message-ID.\n${extract_output}")
endif()
string(JSON manifest_path GET "${extract_output}" manifest)
file(READ "${manifest_path}" manifest_contents)
string(JSON attachment_name ERROR_VARIABLE attachment_json_error GET "${manifest_contents}" attachments 0 output_filename)
if(attachment_json_error OR attachment_name MATCHES "[/\\\\]" OR attachment_name MATCHES "^\\.")
    message(FATAL_ERROR "The manifest contains an unsafe output filename (${attachment_json_error}): ${attachment_name}")
endif()
string(JSON nested_name ERROR_VARIABLE nested_json_error GET "${manifest_contents}" attachments 2 output_filename)
string(JSON nested_original ERROR_VARIABLE nested_original_error GET "${manifest_contents}" attachments 2 original_filename)
if(nested_json_error OR nested_original_error OR nested_name MATCHES "[/\\\\]" OR nested_name MATCHES "^\\." OR
   NOT nested_original STREQUAL "../../nested.txt")
    message(FATAL_ERROR "The nested message attachment should retain its original name in the manifest and use a safe output name: ${nested_json_error} ${nested_original_error}")
endif()
file(READ "${TEST_DIRECTORY}/output/${nested_name}" nested_contents)
if(NOT nested_contents STREQUAL "nested")
    message(FATAL_ERROR "Nested MIME attachment bytes were not decoded and extracted exactly.")
endif()
string(JSON inherited_name ERROR_VARIABLE inherited_json_error GET "${manifest_contents}" attachments 3 output_filename)
string(JSON inherited_original ERROR_VARIABLE inherited_original_error GET "${manifest_contents}" attachments 3 original_filename)
if(inherited_json_error OR inherited_original_error OR NOT inherited_original STREQUAL "attachment-4.bin")
    message(FATAL_ERROR "A leaf inside an attached multipart should be extracted with a generated safe fallback name.")
endif()
file(READ "${TEST_DIRECTORY}/output/${inherited_name}" inherited_contents)
if(NOT inherited_contents STREQUAL "unmarked")
    message(FATAL_ERROR "An unmarked leaf inside an attached multipart was not extracted.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" mail verify-attachments
        --manifest "${manifest_path}"
        --directory "${TEST_DIRECTORY}/output"
        --json
    RESULT_VARIABLE verify_result
    OUTPUT_VARIABLE verify_output
    ERROR_VARIABLE verify_error
)
string(JSON integrity_ok ERROR_VARIABLE verify_json_error GET "${verify_output}" integrity_ok)
if(NOT verify_result EQUAL 0 OR verify_json_error OR NOT integrity_ok)
    message(FATAL_ERROR "The generated manifest should verify its written payloads (${verify_result}): ${verify_error}\n${verify_output}")
endif()

file(READ "${TEST_DIRECTORY}/output/${attachment_name}" payload_before)
execute_process(
    COMMAND "${NUDGLET_CLI}" mail extract-attachments
        --input "${TEST_DIRECTORY}/message.eml"
        --output-dir "${TEST_DIRECTORY}/output"
        --json
    RESULT_VARIABLE overwrite_result
    OUTPUT_VARIABLE overwrite_output
    ERROR_VARIABLE overwrite_error
)
if(NOT overwrite_result EQUAL 2 OR NOT overwrite_output MATCHES "\"error\"")
    message(FATAL_ERROR "Extraction must refuse to replace existing outputs (${overwrite_result}): ${overwrite_error}\n${overwrite_output}")
endif()
file(READ "${TEST_DIRECTORY}/output/${attachment_name}" payload_after)
if(NOT payload_before STREQUAL payload_after)
    message(FATAL_ERROR "A refused extraction attempt changed an existing payload.")
endif()

# Same length as the original payload so verification reaches the SHA-256 comparison.
file(WRITE "${TEST_DIRECTORY}/output/${attachment_name}" "HELLO")
execute_process(
    COMMAND "${NUDGLET_CLI}" mail verify-attachments
        --manifest "${manifest_path}"
        --directory "${TEST_DIRECTORY}/output"
        --json
    RESULT_VARIABLE tampered_result
    OUTPUT_VARIABLE tampered_output
    ERROR_VARIABLE tampered_error
)
string(JSON tampered_integrity ERROR_VARIABLE tampered_json_error GET "${tampered_output}" integrity_ok)
if(NOT tampered_result EQUAL 1 OR tampered_json_error OR tampered_integrity)
    message(FATAL_ERROR "Verification should reject a payload changed after extraction (${tampered_result}): ${tampered_error}\n${tampered_output}")
endif()
