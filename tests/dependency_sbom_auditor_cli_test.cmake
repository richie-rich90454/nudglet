if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(package_file "${TEST_DIRECTORY}/package.json")
set(lock_file "${TEST_DIRECTORY}/package-lock.json")
set(sbom_file "${TEST_DIRECTORY}/bom.json")
set(package_text [=[{"name":"sample-app","version":"1.2.0","license":"MIT","dependencies":{"alpha":"^1.0.0"}}]=])
set(lock_text [=[{"name":"sample-app","lockfileVersion":3,"packages":{"":{"name":"sample-app","version":"1.2.0","license":"MIT","dependencies":{"alpha":"^1.0.0"}},"node_modules/alpha":{"version":"1.4.0","license":"Apache-2.0"}}}]=])
file(WRITE "${package_file}" "${package_text}")
file(WRITE "${lock_file}" "${lock_text}")

execute_process(
    COMMAND "${NUDGLET_CLI}" project dependency-audit
        --document "package.json=npm-package-json=${package_file}"
        --document "package-lock.json=npm-package-lock=${lock_file}"
        --sbom-format cyclonedx
        --output "${sbom_file}"
        --json
    RESULT_VARIABLE audit_result
    OUTPUT_VARIABLE audit_output
    ERROR_VARIABLE audit_error)
if(NOT audit_result EQUAL 0)
    message(FATAL_ERROR "Dependency audit failed (${audit_result}): ${audit_error}\n${audit_output}")
endif()
if(NOT audit_output MATCHES "sample-app" OR NOT audit_output MATCHES "alpha" OR
   NOT audit_output MATCHES "Apache-2.0")
    message(FATAL_ERROR "Dependency audit omitted project or component details: ${audit_output}")
endif()
if(NOT EXISTS "${sbom_file}")
    message(FATAL_ERROR "Explicit CycloneDX output was not created.")
endif()
file(READ "${sbom_file}" sbom_text)
if(NOT sbom_text MATCHES "CycloneDX" OR NOT sbom_text MATCHES "alpha")
    message(FATAL_ERROR "Generated CycloneDX output omitted its format or component: ${sbom_text}")
endif()
file(READ "${package_file}" package_after)
file(READ "${lock_file}" lock_after)
if(NOT package_after STREQUAL package_text OR NOT lock_after STREQUAL lock_text)
    message(FATAL_ERROR "Dependency auditing modified a selected manifest or lockfile.")
endif()

file(WRITE "${sbom_file}" "preserve existing output")
execute_process(
    COMMAND "${NUDGLET_CLI}" project dependency-audit
        --document "package.json=npm-package-json=${package_file}"
        --document "package-lock.json=npm-package-lock=${lock_file}"
        --sbom-format cyclonedx
        --output "${sbom_file}"
    RESULT_VARIABLE overwrite_result
    OUTPUT_VARIABLE overwrite_output
    ERROR_VARIABLE overwrite_error)
if(NOT overwrite_result EQUAL 2 OR NOT overwrite_output MATCHES "already exists")
    message(FATAL_ERROR "SBOM generation should refuse overwrite (${overwrite_result}): ${overwrite_error}\n${overwrite_output}")
endif()
file(READ "${sbom_file}" preserved_output)
if(NOT preserved_output STREQUAL "preserve existing output")
    message(FATAL_ERROR "An existing SBOM target was modified despite overwrite protection.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project dependency-audit
        --document "package.json=npm-package-json=${package_file}"
        --sbom-format cyclonedx
        --output "${package_file}"
    RESULT_VARIABLE source_alias_result
    OUTPUT_VARIABLE source_alias_output
    ERROR_VARIABLE source_alias_error)
if(NOT source_alias_result EQUAL 2 OR NOT source_alias_output MATCHES "replace")
    message(FATAL_ERROR "SBOM output should reject an input path (${source_alias_result}): ${source_alias_error}\n${source_alias_output}")
endif()
file(READ "${package_file}" package_after_alias)
if(NOT package_after_alias STREQUAL package_text)
    message(FATAL_ERROR "SBOM output modified a selected source file.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project dependency-audit
        --document "package.json=npm-package-json=${package_file}"
        --document "package-lock.json=npm-package-lock=${lock_file}"
        --sbom-format spdx
        --created-utc 2026-12-06T12:34:56Z
    RESULT_VARIABLE spdx_result
    OUTPUT_VARIABLE spdx_output
    ERROR_VARIABLE spdx_error)
if(NOT spdx_result EQUAL 0 OR NOT spdx_output MATCHES "SPDX-2.3" OR
   NOT spdx_output MATCHES "2026-12-06T12:34:56Z")
    message(FATAL_ERROR "Explicit-timestamp SPDX generation failed (${spdx_result}): ${spdx_error}\n${spdx_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project dependency-audit
        --document "../outside.json=npm-package-json=${package_file}"
    RESULT_VARIABLE unsafe_path_result
    OUTPUT_VARIABLE unsafe_path_output
    ERROR_VARIABLE unsafe_path_error)
if(NOT unsafe_path_result EQUAL 2)
    message(FATAL_ERROR "Dependency auditing should reject a traversal relative path (${unsafe_path_result}): ${unsafe_path_error}\n${unsafe_path_output}")
endif()
