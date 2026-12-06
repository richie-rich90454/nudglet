cmake_minimum_required(VERSION 3.28)

project(Nudglet VERSION 0.1.0 LANGUAGES CXX)

include(CTest)

option(NUDGLET_BUILD_TESTS "Build Nudglet automated tests" ${BUILD_TESTING})

find_package(CLI11 CONFIG QUIET)
if(TARGET CLI11::CLI11)
    set(NUDGLET_CLI11_TARGET CLI11::CLI11)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(CLI11 REQUIRED IMPORTED_TARGET cli11)
    set(NUDGLET_CLI11_TARGET PkgConfig::CLI11)
endif()

find_package(nlohmann_json CONFIG QUIET)
if(TARGET nlohmann_json::nlohmann_json)
    set(NUDGLET_JSON_TARGET nlohmann_json::nlohmann_json)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(NLOHMANN_JSON REQUIRED IMPORTED_TARGET nlohmann_json)
    set(NUDGLET_JSON_TARGET PkgConfig::NLOHMANN_JSON)
endif()

find_package(spdlog CONFIG REQUIRED)
find_package(ICU REQUIRED COMPONENTS uc i18n)
find_package(CURL CONFIG QUIET)
if(TARGET CURL::libcurl)
    set(NUDGLET_CURL_TARGET CURL::libcurl)
else()
    find_package(CURL QUIET)
    if(TARGET CURL::libcurl)
        set(NUDGLET_CURL_TARGET CURL::libcurl)
    else()
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
        set(NUDGLET_CURL_TARGET PkgConfig::CURL)
    endif()
endif()

add_library(nudglet_core
    core/src/capabilities/capability_registry.cpp
    core/src/diagnostics/drive_preflight.cpp
    core/src/diagnostics/citation_auditor.cpp
    core/src/diagnostics/citation_network.cpp
    core/src/diagnostics/csv_repair.cpp
    core/src/diagnostics/email_thread_cleaner.cpp
    core/src/diagnostics/file_identity.cpp
    core/src/diagnostics/markdown_asset_auditor.cpp
    core/src/diagnostics/markdown_repair.cpp
    core/src/diagnostics/natural_rewrite.cpp
    core/src/diagnostics/terminology_auditor.cpp
    core/src/diagnostics/text_secret_scrubber.cpp
    core/src/diagnostics/text_compare.cpp
    core/src/diagnostics/text_cleanup.cpp
    core/src/diagnostics/unicode_detective.cpp
    core/src/utility/text_input.cpp
)

target_include_directories(nudglet_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/core/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_features(nudglet_core PUBLIC cxx_std_20)
target_link_libraries(nudglet_core PRIVATE ICU::uc ICU::i18n ${NUDGLET_CURL_TARGET})
if(WIN32)
    target_link_libraries(nudglet_core PRIVATE ws2_32)
endif()
set_target_properties(nudglet_core PROPERTIES CXX_EXTENSIONS OFF)

if(WIN32)
    add_library(nudglet_platform platform/windows/command_line.cpp)
    target_link_libraries(nudglet_platform PRIVATE Shell32)
else()
    add_library(nudglet_platform platform/posix/command_line.cpp)
endif()
target_include_directories(nudglet_platform PUBLIC platform/include)
target_link_libraries(nudglet_platform PUBLIC nudglet_core)
target_compile_features(nudglet_platform PUBLIC cxx_std_20)
set_target_properties(nudglet_platform PROPERTIES CXX_EXTENSIONS OFF)

if(MSVC)
    target_compile_options(nudglet_core PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(nudglet_core PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
endif()

add_executable(nudglet app/cli/main.cpp)
target_compile_features(nudglet PRIVATE cxx_std_20)
set_target_properties(nudglet PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(nudglet
    PRIVATE
        nudglet_core
        ${NUDGLET_CLI11_TARGET}
        ${NUDGLET_JSON_TARGET}
        spdlog::spdlog
        nudglet_platform
)

if(NUDGLET_BUILD_TESTS)
    find_package(Catch2 3 CONFIG REQUIRED)
    find_package(Threads REQUIRED)

    add_executable(nudglet_core_tests
        tests/diagnostics_test.cpp
        tests/csv_repair_test.cpp
        tests/text_secret_scrubber_test.cpp
    )
    target_compile_features(nudglet_core_tests PRIVATE cxx_std_20)
    set_target_properties(nudglet_core_tests PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_core_tests
        PRIVATE
            nudglet_core
            Catch2::Catch2WithMain
            Threads::Threads
    )

    include(Catch)
    catch_discover_tests(nudglet_core_tests)
    add_test(
        NAME terminology_cli_glossary_validation
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/terminology-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/terminology_cli_test.cmake"
    )
    add_test(
        NAME text_compare_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/text-compare-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/text_compare_cli_test.cmake"
    )
    add_test(
        NAME citation_audit_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/citation-audit-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/citation_audit_cli_test.cmake"
    )
    add_test(
        NAME markdown_repair_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/markdown-repair-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/markdown_repair_cli_test.cmake"
    )
    add_test(
        NAME markdown_asset_audit_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/markdown-asset-audit-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/markdown_asset_audit_cli_test.cmake"
    )
    add_test(
        NAME email_thread_cleaner_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/email-thread-cleaner-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/email_thread_cleaner_cli_test.cmake"
    )
    add_test(
        NAME text_secret_scrubber_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/text-secret-scrubber-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/text_secret_scrubber_cli_test.cmake"
    )
    add_test(
        NAME csv_repair_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/csv-repair-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/csv_repair_cli_test.cmake"
    )
endif()

include(GNUInstallDirs)
install(TARGETS nudglet nudglet_core
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY core/include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

include(CPack)
