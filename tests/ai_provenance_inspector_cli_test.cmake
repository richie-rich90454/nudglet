file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(input "${TEST_DIRECTORY}/provenance.svg")
file(WRITE "${input}"
    "<?xml version=\"1.0\"?><svg xmlns=\"http://www.w3.org/2000/svg\"><metadata><x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\"><rdf:Description xmp:CreatorTool=\"PrivateGeneratorLabel-91\" xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\"/></rdf:RDF></x:xmpmeta></metadata></svg>\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" image provenance "${input}" --json
    RESULT_VARIABLE redacted_result
    OUTPUT_VARIABLE redacted_output
    ERROR_VARIABLE redacted_error
)
if(NOT redacted_result EQUAL 1)
    message(FATAL_ERROR "Expected unverified provenance evidence to request review; got ${redacted_result}: ${redacted_error}\n${redacted_output}")
endif()
foreach(expected IN ITEMS
        "\"schema_version\": 1"
        "\"container\": \"svg\""
        "\"metadata_values_included\": false"
        "\"cryptographic_verification_performed\": false"
        "\"pixel_content_decoded\": false"
        "\"byte_spans\": ["
        "\"generation_metadata_status\": \"unverified\"")
    string(FIND "${redacted_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Redacted provenance report did not contain ${expected}:\n${redacted_output}")
    endif()
endforeach()
string(FIND "${redacted_output}" "PrivateGeneratorLabel-91" leaked)
if(NOT leaked EQUAL -1)
    message(FATAL_ERROR "Default provenance output exposed a metadata value:\n${redacted_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" image provenance "${input}" --include-values --json
    RESULT_VARIABLE revealed_result
    OUTPUT_VARIABLE revealed_output
    ERROR_VARIABLE revealed_error
)
if(NOT revealed_result EQUAL 1)
    message(FATAL_ERROR "Expected explicitly revealed unverified provenance evidence to request review; got ${revealed_result}: ${revealed_error}\n${revealed_output}")
endif()
foreach(expected IN ITEMS
        "\"metadata_values_included\": true"
        "PrivateGeneratorLabel-91")
    string(FIND "${revealed_output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Explicit provenance report did not contain ${expected}:\n${revealed_output}")
    endif()
endforeach()
