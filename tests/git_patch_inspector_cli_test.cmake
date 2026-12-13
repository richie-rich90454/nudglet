if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(patch_file "${TEST_DIRECTORY}/change.patch")
set(source_file "${TEST_DIRECTORY}/original.cpp")
file(WRITE "${patch_file}"
    "diff --git a/src/app.cpp b/src/app.cpp\n"
    "index 1111111..2222222 100644\n"
    "--- a/src/app.cpp\n"
    "+++ b/src/app.cpp\n"
    "@@ -1,2 +1,2 @@\n"
    "-int old_value = 1;\n"
    "+int new_value = 2;\n"
    " keep\n")
file(WRITE "${source_file}" "int old_value = 1;\nkeep\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" project patch-inspect
        --patch-file "${patch_file}"
        --source-file "src/app.cpp=${source_file}"
        --json
    RESULT_VARIABLE default_result
    OUTPUT_VARIABLE default_output
    ERROR_VARIABLE default_error)
if(NOT default_result EQUAL 0)
    message(FATAL_ERROR "Default patch inspection failed (${default_result}): ${default_error}\n${default_output}")
endif()
if(NOT default_output MATCHES "\"preview_content_included\": false" OR
   default_output MATCHES "old_value|new_value|preview_text")
    message(FATAL_ERROR "Default JSON output disclosed preview content or omitted its privacy state: ${default_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project patch-inspect
        --patch-file "${patch_file}"
        --source-file "src/app.cpp=${source_file}"
        --include-previews
        --json
    RESULT_VARIABLE preview_result
    OUTPUT_VARIABLE preview_output
    ERROR_VARIABLE preview_error)
if(NOT preview_result EQUAL 0)
    message(FATAL_ERROR "Explicit patch preview failed (${preview_result}): ${preview_error}\n${preview_output}")
endif()
if(NOT preview_output MATCHES "\"preview_content_included\": true" OR
   NOT preview_output MATCHES "int new_value = 2;" OR
   preview_output MATCHES "int old_value = 1;")
    message(FATAL_ERROR "Explicit JSON preview did not contain only the resulting source content: ${preview_output}")
endif()

set(conflict_patch "${TEST_DIRECTORY}/conflict.patch")
file(WRITE "${conflict_patch}"
    "diff --git a/new.txt b/new.txt\n"
    "new file mode 100644\n"
    "--- /dev/null\n"
    "+++ b/new.txt\n"
    "@@ -0,0 +1,3 @@\n"
    "+<<<<<<< branch\n"
    "+=======\n"
    "+>>>>>>> main\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" project patch-inspect --patch-file "${conflict_patch}" --json
    RESULT_VARIABLE conflict_result
    OUTPUT_VARIABLE conflict_output
    ERROR_VARIABLE conflict_error)
if(NOT conflict_result EQUAL 1 OR NOT conflict_output MATCHES "conflict_marker")
    message(FATAL_ERROR "Conflict markers were not reported with the expected status: ${conflict_result}\n${conflict_error}\n${conflict_output}")
endif()
