cmake_minimum_required(VERSION 3.28)

project(Nudglet VERSION 0.1.0 LANGUAGES CXX)
if(APPLE)
    enable_language(OBJCXX)
endif()

option(NUDGLET_ENABLE_SANITIZERS "Enable address and undefined-behavior sanitizers where supported" OFF)
if(NUDGLET_ENABLE_SANITIZERS)
    if(MSVC)
        add_compile_options(/fsanitize=address)
        add_link_options(/INFERASANLIBS)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address,undefined -fno-sanitize-recover=all)
    else()
        message(FATAL_ERROR "NUDGLET_ENABLE_SANITIZERS requires MSVC, GCC, Clang, or AppleClang")
    endif()
endif()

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
find_package(FLTK 1.4 CONFIG REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(ICU REQUIRED COMPONENTS uc i18n)
find_package(c-ares CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(re2 CONFIG REQUIRED)
find_package(yaml-cpp CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)
find_package(pugixml CONFIG REQUIRED)
find_package(qpdf CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(LibArchive REQUIRED)
find_package(FFMPEG REQUIRED)
find_package(Threads REQUIRED)
find_package(ZXing CONFIG REQUIRED)
option(NUDGLET_ENABLE_WHISPER_CPP "Enable the optional local whisper.cpp recognition engine when installed" ON)
set(NUDGLET_WHISPER_TARGET "")
if(NUDGLET_ENABLE_WHISPER_CPP)
    find_package(whisper CONFIG QUIET)
    if(TARGET whisper)
        set(NUDGLET_WHISPER_TARGET whisper)
    elseif(TARGET whisper::whisper)
        set(NUDGLET_WHISPER_TARGET whisper::whisper)
    endif()
endif()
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
    core/src/diagnostics/batch_link_extractor.cpp
    core/src/diagnostics/archive_inspector.cpp
    core/src/diagnostics/archive_safety_preflight.cpp
    core/src/diagnostics/audio_gap_inspector.cpp
    core/src/diagnostics/audio_speaker_diarizer.cpp
    core/src/diagnostics/audio_transcriber.cpp
    core/src/diagnostics/whisper_cpp_audio_transcription_provider.cpp
    core/src/diagnostics/audio_video_sync_diagnoser.cpp
    core/src/diagnostics/audio_video_sync_event_matcher.cpp
    core/src/diagnostics/binary_hex_inspector.cpp
    core/src/diagnostics/broken_link_checker.cpp
    core/src/diagnostics/build_log_root_cause.cpp
    core/src/diagnostics/drive_preflight.cpp
    core/src/diagnostics/har_privacy_sanitizer.cpp
    core/src/diagnostics/har_timeline_explorer.cpp
    core/src/diagnostics/http_response_diagnoser.cpp
    core/src/diagnostics/citation_auditor.cpp
    core/src/diagnostics/citation_network.cpp
    core/src/diagnostics/configuration_file_doctor.cpp
    core/src/diagnostics/corrupt_media_triage.cpp
    core/src/diagnostics/csv_locale_normalizer.cpp
    core/src/diagnostics/csv_repair.cpp
    core/src/diagnostics/dependency_sbom_auditor.cpp
    core/src/diagnostics/encoding_line_endings.cpp
    core/src/diagnostics/email_thread_cleaner.cpp
    core/src/diagnostics/email_attachment_extractor.cpp
    core/src/diagnostics/email_authentication_analyzer.cpp
    core/src/diagnostics/ics_calendar_repair.cpp
    core/src/diagnostics/loudness_clipping_auditor.cpp
    core/src/diagnostics/loudness_media_decoder.cpp
    core/src/diagnostics/media_metadata_privacy_cleaner.cpp
    core/src/diagnostics/media_compatibility_doctor.cpp
    core/src/diagnostics/ffmpeg_video_frame_decoder.cpp
    core/src/diagnostics/ffmpeg_image_decoder.cpp
    core/src/diagnostics/ffmpeg_image_encoder.cpp
    core/src/diagnostics/image_format_compatibility_doctor.cpp
    core/src/diagnostics/animated_image_integrity.cpp
    core/src/diagnostics/ai_provenance_inspector.cpp
    core/src/diagnostics/alpha_edge_halo_repair.cpp
    core/src/diagnostics/image_color_profile_doctor.cpp
    core/src/diagnostics/exif_timestamp_corrector.cpp
    core/src/diagnostics/local_network_drop.cpp
    core/src/diagnostics/local_drop_camera_scanner.cpp
    core/src/diagnostics/cross_device_handoff.cpp
    core/src/diagnostics/local_network_drop_handoff_adapter.cpp
    core/src/diagnostics/local_network_drop_handoff_receiver.cpp
    core/src/diagnostics/private_file_local_drop_staging_sink.cpp
    core/src/diagnostics/image_print_preflight.cpp
    core/src/diagnostics/image_metadata_privacy_auditor.cpp
    core/src/diagnostics/authorized_watermark_cleanup.cpp
    core/src/diagnostics/watermark_studio.cpp
    core/src/workflows/workflow_composer.cpp
    core/src/workers/worker_protocol.cpp
    core/src/workers/worker_exchange.cpp
    core/src/workers/worker_router.cpp
    core/src/workers/tesseract_ocr_worker_protocol.cpp
    core/src/workers/opencv_face_detection_worker_protocol.cpp
    core/src/workers/podofo_searchable_pdf_worker_protocol.cpp
    core/src/workers/archive_worker_protocol.cpp
    core/src/workers/network_worker_protocol.cpp
    core/src/workers/media_worker_protocol.cpp
    core/src/workers/image_worker_protocol.cpp
    core/src/engines/engine_manager.cpp
    core/src/engines/engine_catalog.cpp
    core/src/engines/local_archive_engine_store.cpp
    core/src/engines/engine_signature_trust_store.cpp
    core/src/diagnostics/document_photo_rectifier.cpp
    core/src/diagnostics/scroll_capture_stitcher.cpp
    core/src/diagnostics/raster_pdf_encoder.cpp
    core/src/diagnostics/screen_to_table_extractor.cpp
    core/src/diagnostics/scan_batch_deskewer.cpp
    core/src/diagnostics/scan_batch_deskewer_pdf.cpp
    core/src/diagnostics/share_check.cpp
    core/src/diagnostics/visual_difference_alignment.cpp
    core/src/diagnostics/pdf_redaction_verifier.cpp
    core/src/diagnostics/pdf_structure_doctor.cpp
    core/src/diagnostics/pdf_target_size_optimizer.cpp
    core/src/diagnostics/pdf_target_size_optimizer_qpdf_backend.cpp
    core/src/diagnostics/pdf_geometry_normalizer.cpp
    core/src/diagnostics/pdf_geometry_normalizer_qpdf_backend.cpp
    core/src/diagnostics/pdf_font_glyph_auditor.cpp
    core/src/diagnostics/pdf_form_annotation_integrity_doctor.cpp
    core/src/diagnostics/pdf_submission_preflight.cpp
    core/src/diagnostics/searchable_pdf_maker.cpp
    core/src/diagnostics/true_pdf_redaction.cpp
    core/src/diagnostics/upload_doctor.cpp
    core/src/diagnostics/table_rescue.cpp
    core/src/workflows/quick_capture_shelf.cpp
    core/src/diagnostics/batch_action_queue.cpp
    core/src/diagnostics/visual_duplicate_clusterer.cpp
    core/src/diagnostics/file_identity.cpp
    core/src/diagnostics/file_folder_content_diff.cpp
    core/src/diagnostics/filename_portability_resolver.cpp
    core/src/diagnostics/git_patch_inspector.cpp
    core/src/diagnostics/json_schema_workbench.cpp
    core/src/diagnostics/jsonl_repair.cpp
    core/src/diagnostics/markdown_asset_auditor.cpp
    core/src/diagnostics/markdown_repair.cpp
    core/src/diagnostics/natural_rewrite.cpp
    core/src/diagnostics/jwt_inspector.cpp
    core/src/diagnostics/log_timeline_correlator.cpp
    core/src/diagnostics/link_rescue.cpp
    core/src/diagnostics/near_duplicate_document_finder.cpp
    core/src/diagnostics/openapi_contract_diff.cpp
    core/src/diagnostics/pem_bundle_inspector.cpp
    core/src/diagnostics/redirect_chain_auditor.cpp
    core/src/diagnostics/release_artifact_preflight.cpp
    core/src/diagnostics/regex_workbench.cpp
    core/src/diagnostics/domain_homograph_inspector.cpp
    core/src/diagnostics/dns_tls_diagnoser.cpp
    core/src/diagnostics/exact_duplicate_finder.cpp
    core/src/diagnostics/folder_snapshot.cpp
    core/src/diagnostics/secret_scanner.cpp
    core/src/diagnostics/sql_schema_migration_diff.cpp
    core/src/diagnostics/stack_trace_organizer.cpp
    core/src/diagnostics/structured_data_workbench.cpp
    core/src/diagnostics/submission_package_validator.cpp
    core/src/diagnostics/submission_package_validator_qpdf_backend.cpp
    core/src/diagnostics/subtitle_repair.cpp
    core/src/diagnostics/subtitle_sync.cpp
    core/src/diagnostics/terminology_auditor.cpp
    core/src/diagnostics/text_secret_scrubber.cpp
    core/src/diagnostics/text_compare.cpp
    core/src/diagnostics/text_cleanup.cpp
    core/src/diagnostics/unicode_detective.cpp
    core/src/diagnostics/url_query_inspector.cpp
    core/src/diagnostics/verified_file_splitter.cpp
    core/src/diagnostics/vcf_contact_repair.cpp
    core/src/diagnostics/video_frame_extractor.cpp
    core/src/diagnostics/universal_code_reader.cpp
    core/src/diagnostics/qr_barcode_payload_builder.cpp
    core/src/utility/text_input.cpp
)

target_include_directories(nudglet_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/core/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_features(nudglet_core PUBLIC cxx_std_20)
target_link_libraries(nudglet_core PRIVATE ICU::uc ICU::i18n ${NUDGLET_CURL_TARGET}
    ${NUDGLET_JSON_TARGET} re2::re2 yaml-cpp::yaml-cpp tomlplusplus::tomlplusplus pugixml::pugixml
    qpdf::libqpdf LibArchive::LibArchive c-ares::cares OpenSSL::SSL OpenSSL::Crypto)
target_link_libraries(nudglet_core PRIVATE ZXing::ZXing)
target_link_libraries(nudglet_core PRIVATE ZLIB::ZLIB)
target_include_directories(nudglet_core PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_directories(nudglet_core PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(nudglet_core PRIVATE ${FFMPEG_LIBRARIES})
if(NUDGLET_WHISPER_TARGET)
    target_link_libraries(nudglet_core PRIVATE ${NUDGLET_WHISPER_TARGET})
    target_compile_definitions(nudglet_core PRIVATE NUDGLET_HAS_WHISPER=1)
else()
    message(STATUS "whisper.cpp not found or disabled; Audio Transcriber core and CLI remain available, but local recognition reports unsupported")
endif()
if(WIN32)
    target_link_libraries(nudglet_core PRIVATE ws2_32 advapi32)
endif()
set_target_properties(nudglet_core PROPERTIES CXX_EXTENSIONS OFF)

if(WIN32)
    add_library(nudglet_platform platform/windows/command_line.cpp platform/windows/process.cpp
        platform/worker_process.cpp platform/windows/local_drop_transport.cpp
        platform/windows/local_camera_frame_source.cpp
        platform/common/scroll_capture_provider.cpp platform/windows/scroll_capture_provider.cpp
        platform/common/user_directories.cpp platform/common/private_temporary_workspace.cpp)
    target_link_libraries(nudglet_platform PRIVATE Shell32 Ws2_32 Gdi32 User32 Ole32 Advapi32 Bcrypt Iphlpapi
        mfplat mfreadwrite mfuuid mf)
elseif(APPLE)
    find_library(NUDGLET_COREGRAPHICS_FRAMEWORK CoreGraphics REQUIRED)
    find_library(NUDGLET_APPLICATIONSERVICES_FRAMEWORK ApplicationServices REQUIRED)
    find_library(NUDGLET_AVFOUNDATION_FRAMEWORK AVFoundation REQUIRED)
    find_library(NUDGLET_FOUNDATION_FRAMEWORK Foundation REQUIRED)
    find_library(NUDGLET_COREMEDIA_FRAMEWORK CoreMedia REQUIRED)
    find_library(NUDGLET_COREVIDEO_FRAMEWORK CoreVideo REQUIRED)
    add_library(nudglet_platform platform/posix/command_line.cpp platform/posix/process.cpp
        platform/worker_process.cpp platform/posix/local_drop_transport.cpp
        platform/macos/local_camera_frame_source.mm
        platform/common/scroll_capture_provider.cpp platform/macos/scroll_capture_provider.cpp
        platform/common/user_directories.cpp platform/common/private_temporary_workspace.cpp)
    target_link_libraries(nudglet_platform PRIVATE
        ${NUDGLET_COREGRAPHICS_FRAMEWORK}
        ${NUDGLET_APPLICATIONSERVICES_FRAMEWORK}
        ${NUDGLET_AVFOUNDATION_FRAMEWORK}
        ${NUDGLET_FOUNDATION_FRAMEWORK}
        ${NUDGLET_COREMEDIA_FRAMEWORK}
        ${NUDGLET_COREVIDEO_FRAMEWORK})
    set_source_files_properties(platform/macos/local_camera_frame_source.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    set_target_properties(nudglet_platform PROPERTIES
        OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON OBJCXX_EXTENSIONS OFF)
else()
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(NUDGLET_DBUS1 QUIET IMPORTED_TARGET dbus-1)
        pkg_check_modules(NUDGLET_PIPEWIRE QUIET IMPORTED_TARGET libpipewire-0.3)
    endif()
    find_package(X11 QUIET)
    if(X11_FOUND)
        set(NUDGLET_LINUX_SCROLL_CAPTURE_SOURCE platform/linux/scroll_capture_provider.cpp)
    else()
        set(NUDGLET_LINUX_SCROLL_CAPTURE_SOURCE platform/linux/scroll_capture_provider_unavailable.cpp)
        message(STATUS "X11 development files were not found; local X11 scrolling capture will report unavailable")
    endif()
    add_library(nudglet_platform platform/posix/command_line.cpp platform/posix/process.cpp
        platform/worker_process.cpp platform/posix/local_drop_transport.cpp
        platform/linux/local_camera_frame_source.cpp
        platform/common/scroll_capture_provider.cpp ${NUDGLET_LINUX_SCROLL_CAPTURE_SOURCE}
        platform/linux/wayland_screen_cast_provider.cpp
        platform/common/user_directories.cpp platform/common/private_temporary_workspace.cpp)
    if(TARGET PkgConfig::NUDGLET_DBUS1 AND TARGET PkgConfig::NUDGLET_PIPEWIRE)
        target_link_libraries(nudglet_platform PRIVATE PkgConfig::NUDGLET_DBUS1 PkgConfig::NUDGLET_PIPEWIRE)
        set_source_files_properties(platform/linux/wayland_screen_cast_provider.cpp PROPERTIES
            COMPILE_DEFINITIONS NUDGLET_HAS_WAYLAND_SCREENCAST=1)
    else()
        message(STATUS "D-Bus or PipeWire development files were not found; Wayland screen capture will report unavailable")
    endif()
    if(X11_FOUND)
        target_link_libraries(nudglet_platform PRIVATE X11::X11)
    endif()
endif()
target_include_directories(nudglet_platform PUBLIC platform/include)
target_sources(nudglet_platform PRIVATE
    platform/common/local_camera_pixel_conversion.cpp
    platform/common/local_camera_bgra_conversion.cpp)
target_link_libraries(nudglet_platform PUBLIC nudglet_core Threads::Threads)
target_sources(nudglet_platform PRIVATE core/src/workers/pdfium_worker_client.cpp)
target_sources(nudglet_platform PRIVATE core/src/workers/tesseract_ocr_worker_client.cpp)
target_sources(nudglet_platform PRIVATE core/src/workers/opencv_face_detection_worker_client.cpp)
target_sources(nudglet_platform PRIVATE core/src/workers/archive_worker_client.cpp)
target_sources(nudglet_platform PRIVATE core/src/workers/network_worker_client.cpp)
target_sources(nudglet_platform PRIVATE
    core/src/workers/podofo_searchable_pdf_worker_client.cpp
    core/src/diagnostics/pdf_redaction_pdf_backend.cpp
    core/src/diagnostics/true_pdf_redaction_qpdf_backend.cpp
    core/src/diagnostics/share_check_extraction_backend.cpp
    core/src/diagnostics/searchable_pdf_workflow.cpp
)
target_sources(nudglet_platform PRIVATE platform/common/screen_table_tesseract_ocr.cpp)
target_link_libraries(nudglet_platform PRIVATE ${NUDGLET_JSON_TARGET})
target_link_libraries(nudglet_platform PRIVATE qpdf::libqpdf OpenSSL::Crypto ZLIB::ZLIB)
target_compile_features(nudglet_platform PUBLIC cxx_std_20)
set_target_properties(nudglet_platform PROPERTIES CXX_EXTENSIONS OFF)

add_library(nudglet_worker_protocol STATIC core/src/workers/worker_protocol.cpp)
target_include_directories(nudglet_worker_protocol PUBLIC core/include)
target_compile_features(nudglet_worker_protocol PUBLIC cxx_std_20)
set_target_properties(nudglet_worker_protocol PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(nudglet_worker_protocol PRIVATE ${NUDGLET_JSON_TARGET})

option(NUDGLET_ENABLE_TESSERACT_WORKER
    "Build the optional local OCR worker when Tesseract is installed" ON)
set(NUDGLET_TESSERACT_TARGET "")
if(NUDGLET_ENABLE_TESSERACT_WORKER)
    find_package(Tesseract CONFIG QUIET)
    if(TARGET Tesseract::libtesseract)
        set(NUDGLET_TESSERACT_TARGET Tesseract::libtesseract)
    elseif(TARGET Tesseract::Tesseract)
        set(NUDGLET_TESSERACT_TARGET Tesseract::Tesseract)
    endif()
endif()

option(NUDGLET_ENABLE_OPENCV_FACE_WORKER
    "Build the optional isolated local OpenCV face-count worker when OpenCV is installed" ON)
set(NUDGLET_OPENCV_TARGETS "")
if(NUDGLET_ENABLE_OPENCV_FACE_WORKER)
    find_package(OpenCV CONFIG QUIET COMPONENTS core imgproc xobjdetect)
    if(OpenCV_FOUND)
        set(NUDGLET_OPENCV_TARGETS ${OpenCV_LIBS})
    endif()
endif()
if(NUDGLET_OPENCV_TARGETS)
    add_executable(nudglet-worker-face-detection app/worker/opencv_face_detection_worker.cpp)
    target_include_directories(nudglet-worker-face-detection PRIVATE core/include ${OpenCV_INCLUDE_DIRS})
    target_compile_features(nudglet-worker-face-detection PRIVATE cxx_std_20)
    set_target_properties(nudglet-worker-face-detection PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet-worker-face-detection PRIVATE
        nudglet_worker_protocol ${NUDGLET_JSON_TARGET} ${NUDGLET_OPENCV_TARGETS})
    if(MSVC)
        target_compile_options(nudglet-worker-face-detection PRIVATE /W4 /permissive- /EHsc)
    else()
        target_compile_options(nudglet-worker-face-detection PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
    endif()
    message(STATUS "Optional isolated OpenCV face-count worker enabled")
else()
    message(STATUS "OpenCV is not installed or disabled; local face-detection coverage remains incomplete")
endif()

option(NUDGLET_ENABLE_PODOFO_WORKER
    "Build the isolated PoDoFo searchable-PDF writer when the pinned package is installed" ON)
set(NUDGLET_PODOFO_TARGET "")
if(NUDGLET_ENABLE_PODOFO_WORKER)
    find_package(podofo 1.1.3 EXACT CONFIG QUIET)
    if(TARGET podofo::podofo)
        set(NUDGLET_PODOFO_TARGET podofo::podofo)
    endif()
endif()
if(NUDGLET_PODOFO_TARGET)
    add_executable(nudglet-worker-searchable-pdf app/worker/podofo_searchable_pdf_worker.cpp
        core/src/workers/podofo_searchable_pdf_worker_protocol.cpp)
    target_include_directories(nudglet-worker-searchable-pdf PRIVATE core/include)
    target_compile_features(nudglet-worker-searchable-pdf PRIVATE cxx_std_20)
    set_target_properties(nudglet-worker-searchable-pdf PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet-worker-searchable-pdf PRIVATE
        nudglet_worker_protocol ${NUDGLET_JSON_TARGET} ${NUDGLET_PODOFO_TARGET})
    if(MSVC)
        target_compile_options(nudglet-worker-searchable-pdf PRIVATE /W4 /permissive- /EHsc)
    else()
        target_compile_options(nudglet-worker-searchable-pdf PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
    endif()
    message(STATUS "Optional local PoDoFo searchable-PDF worker enabled (1.1.3)")
else()
    message(STATUS "PoDoFo 1.1.3 is not installed or disabled; searchable-PDF writer reports unavailable")
endif()
if(NUDGLET_TESSERACT_TARGET)
    add_executable(nudglet-worker-ocr app/worker/tesseract_ocr_worker.cpp)
    target_include_directories(nudglet-worker-ocr PRIVATE core/include)
    target_compile_features(nudglet-worker-ocr PRIVATE cxx_std_20)
    set_target_properties(nudglet-worker-ocr PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet-worker-ocr PRIVATE
        nudglet_worker_protocol ${NUDGLET_JSON_TARGET} ${NUDGLET_TESSERACT_TARGET})
    if(MSVC)
        target_compile_options(nudglet-worker-ocr PRIVATE /W4 /permissive- /EHsc)
    else()
        target_compile_options(nudglet-worker-ocr PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
    endif()
    message(STATUS "Optional local Tesseract OCR worker enabled")
else()
    message(STATUS "Tesseract is not installed or disabled; local OCR operations report the provider unavailable")
endif()

add_executable(nudglet-worker-archive app/worker/archive_worker.cpp)
target_include_directories(nudglet-worker-archive PRIVATE core/include)
target_compile_features(nudglet-worker-archive PRIVATE cxx_std_20)
set_target_properties(nudglet-worker-archive PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(nudglet-worker-archive PRIVATE
    nudglet_worker_protocol ${NUDGLET_JSON_TARGET} LibArchive::LibArchive)
if(MSVC)
    target_compile_options(nudglet-worker-archive PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(nudglet-worker-archive PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
endif()

add_executable(nudglet-worker-network
    app/worker/network_worker.cpp
    core/src/workers/network_worker_protocol.cpp
    core/src/workers/media_worker_protocol.cpp
    core/src/workers/image_worker_protocol.cpp
    core/src/diagnostics/citation_network.cpp
    core/src/diagnostics/citation_auditor.cpp)
target_include_directories(nudglet-worker-network PRIVATE core/include)
target_compile_features(nudglet-worker-network PRIVATE cxx_std_20)
set_target_properties(nudglet-worker-network PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(nudglet-worker-network PRIVATE
    nudglet_worker_protocol ${NUDGLET_JSON_TARGET} ${NUDGLET_CURL_TARGET} ICU::uc ICU::i18n)
if(WIN32)
    target_link_libraries(nudglet-worker-network PRIVATE ws2_32)
endif()
if(MSVC)
    target_compile_options(nudglet-worker-network PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(nudglet-worker-network PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
endif()

add_executable(nudglet-worker-media
    app/worker/media_worker.cpp
    core/src/workers/media_worker_protocol.cpp)
target_include_directories(nudglet-worker-media PRIVATE core/include ${FFMPEG_INCLUDE_DIRS})
target_compile_features(nudglet-worker-media PRIVATE cxx_std_20)
set_target_properties(nudglet-worker-media PROPERTIES CXX_EXTENSIONS OFF)
target_link_directories(nudglet-worker-media PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(nudglet-worker-media PRIVATE
    nudglet_worker_protocol ${NUDGLET_JSON_TARGET} ${FFMPEG_LIBRARIES})
if(MSVC)
    target_compile_options(nudglet-worker-media PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(nudglet-worker-media PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
endif()
add_executable(nudglet-worker-image
    app/worker/image_worker.cpp
    core/src/workers/image_worker_protocol.cpp
    core/src/diagnostics/ffmpeg_image_decoder.cpp
    core/src/diagnostics/ffmpeg_image_encoder.cpp)
target_include_directories(nudglet-worker-image PRIVATE core/include ${FFMPEG_INCLUDE_DIRS})
target_compile_features(nudglet-worker-image PRIVATE cxx_std_20)
set_target_properties(nudglet-worker-image PROPERTIES CXX_EXTENSIONS OFF)
target_link_directories(nudglet-worker-image PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(nudglet-worker-image PRIVATE
    nudglet_worker_protocol ${NUDGLET_JSON_TARGET} ${FFMPEG_LIBRARIES})
if(MSVC)
    target_compile_options(nudglet-worker-image PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(nudglet-worker-image PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
endif()
set(NUDGLET_PDFIUM_SDK_ROOT "" CACHE PATH
    "Path to a source-built PDFium SDK artifact containing include/ and lib/")
option(NUDGLET_BUILD_PDFIUM_WORKER "Build the isolated PDFium worker when its SDK is available" ON)
if(NOT NUDGLET_PDFIUM_SDK_ROOT)
    if(WIN32)
        set(NUDGLET_PDFIUM_PLATFORM windows)
    elseif(APPLE)
        set(NUDGLET_PDFIUM_PLATFORM macos)
    else()
        set(NUDGLET_PDFIUM_PLATFORM linux)
    endif()
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" NUDGLET_PDFIUM_PROCESSOR)
    if(NUDGLET_PDFIUM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        set(NUDGLET_PDFIUM_ARCH arm64)
    else()
        set(NUDGLET_PDFIUM_ARCH x64)
    endif()
    set(NUDGLET_PDFIUM_SDK_ROOT
        "${CMAKE_CURRENT_SOURCE_DIR}/build/pdfium-sdk/artifacts/${NUDGLET_PDFIUM_PLATFORM}-${NUDGLET_PDFIUM_ARCH}")
endif()

if(WIN32)
    set(NUDGLET_PDFIUM_LIBRARY "${NUDGLET_PDFIUM_SDK_ROOT}/lib/pdfium.lib")
else()
    set(NUDGLET_PDFIUM_LIBRARY "${NUDGLET_PDFIUM_SDK_ROOT}/lib/libpdfium.a")
endif()
if(NUDGLET_BUILD_PDFIUM_WORKER AND EXISTS "${NUDGLET_PDFIUM_SDK_ROOT}/include/fpdfview.h" AND
   EXISTS "${NUDGLET_PDFIUM_LIBRARY}")
    add_library(nudglet_pdfium_sdk UNKNOWN IMPORTED GLOBAL)
    set_target_properties(nudglet_pdfium_sdk PROPERTIES
        IMPORTED_LOCATION "${NUDGLET_PDFIUM_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${NUDGLET_PDFIUM_SDK_ROOT}/include")
    add_executable(nudglet-worker-pdf app/worker/pdfium_worker.cpp)
    target_include_directories(nudglet-worker-pdf PRIVATE core/include)
    target_compile_features(nudglet-worker-pdf PRIVATE cxx_std_20)
    set_target_properties(nudglet-worker-pdf PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet-worker-pdf PRIVATE
        nudglet_worker_protocol ${NUDGLET_JSON_TARGET} nudglet_pdfium_sdk)
    if(MSVC)
        target_compile_options(nudglet-worker-pdf PRIVATE /W4 /permissive- /EHsc)
    else()
        target_compile_options(nudglet-worker-pdf PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
    endif()
    message(STATUS "PDFium worker enabled from source-built SDK: ${NUDGLET_PDFIUM_SDK_ROOT}")
else()
    message(STATUS "Source-built PDFium SDK not found; PDFium-dependent workflows must report the renderer unavailable")
endif()

if(MSVC)
    target_compile_options(nudglet_core PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(nudglet_core PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
endif()

add_executable(nudglet
    app/cli/main.cpp
    app/desktop/near_duplicate_pdfium_provider.cpp
    app/desktop/table_rescue_pdfium_provider.cpp
    app/desktop/table_rescue_raster_adapter.cpp
    app/cli/audio_transcriber_command.cpp
    app/cli/audio_video_sync_event_match_cli_command.cpp
    app/cli/authorized_watermark_cleanup_command.cpp
    app/cli/pdf_submission_preflight_command.cpp
    app/cli/true_pdf_redaction_command.cpp
    app/cli/workflow_composer_command.cpp
    app/cli/animated_image_integrity_command.cpp
    app/cli/image_format_compatibility_command.cpp
    app/cli/ai_provenance_inspector_command.cpp
    app/cli/alpha_edge_halo_repair_command.cpp
    app/cli/image_color_profile_command.cpp
    app/cli/exif_timestamp_corrector_command.cpp
)
# Windows filesystems are case-insensitive, so the CLI "nudglet" and the desktop
# "Nudglet" cannot coexist in one directory. Keep both executables distinct there.
if(WIN32)
    set_target_properties(nudglet PROPERTIES OUTPUT_NAME "nudglet-cli")
endif()
target_compile_features(nudglet PRIVATE cxx_std_20)
set_target_properties(nudglet PROPERTIES CXX_EXTENSIONS OFF)
target_include_directories(nudglet PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_directories(nudglet PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(nudglet
    PRIVATE
        nudglet_core
        ${NUDGLET_CLI11_TARGET}
        ${NUDGLET_JSON_TARGET}
        spdlog::spdlog
        nudglet_platform
        ${FFMPEG_LIBRARIES}
)

set(NUDGLET_DESKTOP_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/desktop")
file(MAKE_DIRECTORY "${NUDGLET_DESKTOP_GENERATED_DIR}")
set(NUDGLET_DESKTOP_FLUID_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/app/desktop/main_ui.fl")
set(NUDGLET_DESKTOP_FLUID_CPP "${NUDGLET_DESKTOP_GENERATED_DIR}/main_ui.cxx")
set(NUDGLET_DESKTOP_FLUID_HEADER "${NUDGLET_DESKTOP_GENERATED_DIR}/main_ui.h")
if(TARGET fltk::fluid-cmd)
    set(NUDGLET_FLUID_TARGET fltk::fluid-cmd)
else()
    set(NUDGLET_FLUID_TARGET fltk::fluid)
endif()
add_custom_command(
    OUTPUT "${NUDGLET_DESKTOP_FLUID_CPP}" "${NUDGLET_DESKTOP_FLUID_HEADER}"
    COMMAND "$<TARGET_FILE:${NUDGLET_FLUID_TARGET}>" -c "${NUDGLET_DESKTOP_FLUID_SOURCE}"
    WORKING_DIRECTORY "${NUDGLET_DESKTOP_GENERATED_DIR}"
    DEPENDS "${NUDGLET_DESKTOP_FLUID_SOURCE}" ${NUDGLET_FLUID_TARGET}
    VERBATIM
)
add_executable(Nudglet WIN32 MACOSX_BUNDLE
    app/desktop/main.cpp
    app/desktop/command_palette_workspace.cpp
    app/desktop/json_schema_workbench_workspace.cpp
    app/desktop/ai_provenance_inspector_workspace.cpp
    app/desktop/alpha_edge_halo_repair_workspace.cpp
    app/desktop/animated_image_integrity_workspace.cpp
    app/desktop/archive_inspector_workspace.cpp
    app/desktop/archive_safety_preflight_workspace.cpp
    app/desktop/binary_hex_inspector_workspace.cpp
    app/desktop/binary_region_export.cpp
    app/desktop/log_timeline_correlator_workspace.cpp
    app/desktop/audio_video_sync_diagnoser_workspace.cpp
    app/desktop/audio_gap_inspector_trim.cpp
    app/desktop/audio_gap_inspector_workspace.cpp
    app/desktop/audio_transcriber_workspace.cpp
    app/desktop/image_color_profile_workspace.cpp
    app/desktop/image_format_compatibility_workspace.cpp
    app/desktop/image_metadata_privacy_auditor_workspace.cpp
    app/desktop/batch_link_extractor_workspace.cpp
    app/desktop/broken_link_checker_workspace.cpp
    app/desktop/build_log_root_cause_workspace.cpp
    app/desktop/configuration_file_doctor_workspace.cpp
    app/desktop/cross_device_handoff_workspace.cpp
    app/desktop/cross_device_handoff_inbound_provider.cpp
    app/desktop/domain_homograph_inspector_workspace.cpp
    app/desktop/dns_tls_diagnoser_workspace.cpp
    app/desktop/drive_preflight_workspace.cpp
    app/desktop/git_patch_inspector_workspace.cpp
    app/desktop/image_print_size_workspace.cpp
    app/desktop/batch_action_queue_workspace.cpp
    app/desktop/email_attachment_extractor_workspace.cpp
    app/desktop/email_authentication_workspace.cpp
    app/desktop/jwt_inspector_workspace.cpp
    app/desktop/pem_bundle_inspector_workspace.cpp
    app/desktop/encoding_line_ending_doctor_workspace.cpp
    app/desktop/openapi_contract_diff_workspace.cpp
    app/desktop/email_thread_cleaner_workspace.cpp
    app/desktop/terminology_auditor_workspace.cpp
    app/desktop/text_secret_scrubber_workspace.cpp
    app/desktop/structured_data_workbench_workspace.cpp
    app/desktop/file_identity_workspace.cpp
    app/desktop/dependency_sbom_auditor_workspace.cpp
    app/desktop/engine_manager_workspace.cpp
    app/desktop/desktop_settings_workspace.cpp
    app/desktop/exact_duplicate_finder_workspace.cpp
    app/desktop/exif_timestamp_corrector_workspace.cpp
    app/desktop/file_folder_content_diff_workspace.cpp
    app/desktop/filename_portability_workspace.cpp
    app/desktop/folder_snapshot_workspace.cpp
    app/desktop/har_privacy_sanitizer_workspace.cpp
    app/desktop/har_timeline_explorer_workspace.cpp
    app/desktop/http_response_diagnoser_workspace.cpp
    app/desktop/ics_calendar_repair_workspace.cpp
    app/desktop/loudness_clipping_auditor_workspace.cpp
    app/desktop/local_network_drop_workspace.cpp
    app/desktop/local_network_drop_address_discovery.cpp
    app/desktop/link_rescue_workspace.cpp
    app/desktop/media_compatibility_doctor_workspace.cpp
    app/desktop/media_metadata_privacy_cleaner_workspace.cpp
    app/desktop/corrupt_media_triage_workspace.cpp
    app/desktop/document_photo_rectifier_workspace.cpp
    app/desktop/visual_difference_alignment_workspace.cpp
    app/desktop/regex_workbench_workspace.cpp
    app/desktop/visual_duplicate_clusterer_workspace.cpp
    app/desktop/pdf_structure_doctor_workspace.cpp
    app/desktop/pdf_submission_preflight_workspace.cpp
    app/desktop/pdf_target_size_optimizer_workspace.cpp
    app/desktop/pdf_geometry_normalizer_workspace.cpp
    app/desktop/pdf_redaction_verifier_workspace.cpp
    app/desktop/true_pdf_redaction_workspace.cpp
    app/desktop/pdf_font_glyph_auditor_workspace.cpp
    app/desktop/pdf_form_annotation_integrity_doctor_workspace.cpp
    app/desktop/searchable_pdf_maker_workspace.cpp
    app/desktop/share_check_workspace.cpp
    app/desktop/share_check_face_detection.cpp
    app/desktop/upload_doctor_workspace.cpp
    app/desktop/csv_repair_workspace.cpp
    app/desktop/csv_locale_normalizer_workspace.cpp
    app/desktop/jsonl_repair_workspace.cpp
    app/desktop/near_duplicate_document_finder_workspace.cpp
    app/desktop/near_duplicate_pdfium_provider.cpp
    app/desktop/quick_capture_shelf_workspace.cpp
    app/desktop/redirect_chain_auditor_workspace.cpp
    app/desktop/release_artifact_preflight_workspace.cpp
    app/desktop/sql_schema_migration_diff_workspace.cpp
    app/desktop/screen_to_table_workspace.cpp
    app/desktop/table_rescue_workspace.cpp
    app/desktop/table_rescue_raster_adapter.cpp
    app/desktop/table_rescue_pdfium_provider.cpp
    app/desktop/citation_doi_auditor_workspace.cpp
    app/desktop/markdown_repair_workspace.cpp
    app/desktop/markdown_asset_auditor_workspace.cpp
    app/desktop/scroll_capture_stitcher_workspace.cpp
    app/desktop/scan_batch_deskewer_output.cpp
    app/desktop/scan_batch_deskewer_workspace.cpp
    app/desktop/stack_trace_organizer_workspace.cpp
    app/desktop/secret_scanner_workspace.cpp
    app/desktop/submission_package_validator_workspace.cpp
    app/desktop/workflow_composer_workspace.cpp
    app/desktop/subtitle_sync_workspace.cpp
    app/desktop/subtitle_repair_workspace.cpp
    app/desktop/url_query_inspector_workspace.cpp
    app/desktop/text_compare_workspace.cpp
    app/desktop/text_diagnostics_workspace.cpp
    app/desktop/verified_file_splitter_workspace.cpp
    app/desktop/video_frame_contact_sheet_workspace.cpp
    app/desktop/authorized_watermark_cleanup_workspace.cpp
    app/desktop/watermark_studio_workspace.cpp
    app/desktop/vcf_contact_repair_workspace.cpp
    "${NUDGLET_DESKTOP_FLUID_CPP}"
)
if(APPLE)
    set_target_properties(Nudglet PROPERTIES
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/app/macos/Info.plist.in"
        MACOSX_BUNDLE_GUI_IDENTIFIER "org.nudglet.Nudglet"
        MACOSX_BUNDLE_BUNDLE_NAME "Nudglet"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}")
endif()
target_compile_features(Nudglet PRIVATE cxx_std_20)
set_target_properties(Nudglet PROPERTIES CXX_EXTENSIONS OFF)
target_include_directories(Nudglet PRIVATE "${NUDGLET_DESKTOP_GENERATED_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/app/desktop")
target_include_directories(Nudglet PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_directories(Nudglet PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(Nudglet PRIVATE nudglet_core nudglet_platform fltk::fltk SQLite::SQLite3 ${NUDGLET_JSON_TARGET})
target_link_libraries(Nudglet PRIVATE ${FFMPEG_LIBRARIES})
if(WIN32)
    target_link_libraries(Nudglet PRIVATE Advapi32)
endif()

if(NUDGLET_BUILD_TESTS)
    find_package(Catch2 3 CONFIG REQUIRED)

    add_executable(nudglet_core_tests
        tests/binary_hex_inspector_test.cpp
        tests/batch_link_extractor_test.cpp
        tests/broken_link_checker_test.cpp
        tests/build_log_root_cause_test.cpp
        tests/diagnostics_test.cpp
        tests/url_query_inspector_test.cpp
        tests/media_metadata_privacy_cleaner_test.cpp
        tests/image_print_preflight_test.cpp
        tests/image_format_compatibility_doctor_test.cpp
        tests/animated_image_integrity_test.cpp
        tests/ai_provenance_inspector_test.cpp
        tests/alpha_edge_halo_repair_test.cpp
        tests/image_color_profile_doctor_test.cpp
        tests/exif_timestamp_corrector_test.cpp
        tests/local_network_drop_test.cpp
        tests/local_drop_camera_scanner_test.cpp
        tests/local_network_drop_handoff_adapter_test.cpp
        tests/local_network_drop_handoff_receiver_test.cpp
        tests/local_drop_transport_test.cpp
        tests/private_file_local_drop_staging_sink_test.cpp
        tests/cross_device_handoff_test.cpp
        tests/worker_protocol_test.cpp
        tests/worker_exchange_test.cpp
        tests/worker_router_test.cpp
        tests/media_compatibility_doctor_test.cpp
        tests/corrupt_media_triage_test.cpp
        tests/audio_video_sync_diagnoser_test.cpp
        tests/audio_video_sync_event_matcher_test.cpp
        tests/universal_code_reader_test.cpp
        tests/qr_barcode_payload_builder_test.cpp
        tests/document_photo_rectifier_test.cpp
        tests/scroll_capture_stitcher_test.cpp
        tests/raster_pdf_encoder_test.cpp
        tests/screen_to_table_extractor_test.cpp
        tests/screen_table_tesseract_ocr_test.cpp
        tests/scan_batch_deskewer_test.cpp
        tests/scan_batch_deskewer_pdf_test.cpp
        tests/share_check_test.cpp
        tests/share_check_extraction_backend_test.cpp
        tests/visual_difference_alignment_test.cpp
        tests/pdf_redaction_verifier_test.cpp
        tests/pdf_redaction_pdf_backend_test.cpp
        tests/pdf_structure_doctor_test.cpp
        tests/pdf_target_size_optimizer_test.cpp
        tests/pdf_target_size_optimizer_qpdf_backend_test.cpp
        tests/pdf_geometry_normalizer_test.cpp
        tests/pdf_geometry_normalizer_qpdf_backend_test.cpp
        tests/pdf_font_glyph_auditor_test.cpp
        tests/pdf_form_annotation_integrity_doctor_test.cpp
        tests/pdf_submission_preflight_test.cpp
        tests/searchable_pdf_maker_test.cpp
        tests/submission_package_validator_test.cpp
        tests/true_pdf_redaction_test.cpp
        tests/true_pdf_redaction_qpdf_backend_test.cpp
        tests/markdown_asset_auditor_test.cpp
        tests/upload_doctor_test.cpp
        tests/pdf_upload_doctor_readiness_test.cpp
        tests/table_rescue_test.cpp
        tests/citation_auditor_test.cpp
        tests/quick_capture_shelf_test.cpp
        tests/batch_action_queue_test.cpp
        tests/archive_inspector_test.cpp
        tests/archive_safety_preflight_test.cpp
        tests/audio_gap_inspector_test.cpp
        tests/audio_speaker_diarizer_test.cpp
        app/desktop/audio_gap_inspector_trim.cpp
        app/desktop/table_rescue_raster_adapter.cpp
        tests/audio_transcriber_test.cpp
        tests/whisper_cpp_audio_transcription_provider_test.cpp
        tests/email_attachment_extractor_test.cpp
        tests/email_authentication_analyzer_test.cpp
        tests/email_thread_cleaner_test.cpp
        tests/exact_duplicate_finder_test.cpp
        tests/exact_duplicate_finder_report_test.cpp
        tests/file_folder_content_diff_test.cpp
        tests/folder_snapshot_test.cpp
        tests/har_privacy_sanitizer_test.cpp
        tests/har_timeline_explorer_test.cpp
        tests/http_response_diagnoser_test.cpp
        tests/ics_calendar_repair_test.cpp
        tests/image_metadata_privacy_auditor_test.cpp
        tests/authorized_watermark_cleanup_test.cpp
        tests/loudness_clipping_auditor_test.cpp
        tests/loudness_media_decoder_test.cpp
        tests/near_duplicate_document_finder_test.cpp
        tests/subtitle_sync_test.cpp
        tests/subtitle_repair_test.cpp
        tests/vcf_contact_repair_test.cpp
        tests/verified_file_splitter_test.cpp
        tests/watermark_studio_test.cpp
        tests/workflow_composer_test.cpp
        tests/workflow_composer_adapter_catalog_test.cpp
        tests/visual_duplicate_clusterer_test.cpp
        tests/video_frame_extractor_test.cpp
        tests/ffmpeg_video_frame_decoder_test.cpp
        tests/ffmpeg_image_encoder_test.cpp
        tests/configuration_file_doctor_test.cpp
        tests/dependency_sbom_auditor_test.cpp
        tests/csv_locale_normalizer_test.cpp
        tests/encoding_line_endings_test.cpp
        tests/json_schema_workbench_test.cpp
        tests/regex_workbench_test.cpp
        tests/terminology_auditor_test.cpp
        tests/markdown_repair_core_test.cpp
        tests/jwt_inspector_test.cpp
        tests/git_patch_inspector_test.cpp
        tests/log_timeline_correlator_test.cpp
        tests/domain_homograph_inspector_test.cpp
        tests/public_http_hop_test.cpp
        tests/pem_bundle_inspector_test.cpp
        tests/release_artifact_preflight_test.cpp
        tests/link_rescue_test.cpp
        tests/redirect_chain_auditor_test.cpp
        tests/openapi_contract_diff_test.cpp
        tests/secret_scanner_test.cpp
        tests/filename_portability_resolver_test.cpp
        tests/sql_schema_migration_diff_test.cpp
        tests/stack_trace_organizer_test.cpp
        tests/csv_repair_test.cpp
        tests/jsonl_repair_test.cpp
        tests/structured_data_workbench_test.cpp
        tests/text_secret_scrubber_test.cpp
        tests/engine_manager_test.cpp
        tests/engine_catalog_test.cpp
        tests/local_archive_engine_store_test.cpp
        tests/engine_signature_trust_store_test.cpp
        tests/user_directories_test.cpp
        tests/tesseract_ocr_worker_protocol_test.cpp
        tests/tesseract_ocr_worker_client_test.cpp
        tests/opencv_face_detection_worker_protocol_test.cpp
        tests/opencv_face_detection_worker_client_test.cpp
        tests/podofo_searchable_pdf_worker_protocol_test.cpp
        tests/archive_worker_protocol_test.cpp
        tests/network_worker_protocol_test.cpp
        tests/media_worker_protocol_test.cpp
        tests/image_worker_protocol_test.cpp
    )
    target_compile_features(nudglet_core_tests PRIVATE cxx_std_20)
    set_target_properties(nudglet_core_tests PROPERTIES CXX_EXTENSIONS OFF)
    target_include_directories(nudglet_core_tests PRIVATE ${FFMPEG_INCLUDE_DIRS})
    target_link_directories(nudglet_core_tests PRIVATE ${FFMPEG_LIBRARY_DIRS})
    target_link_libraries(nudglet_core_tests
        PRIVATE
            nudglet_core
            nudglet_platform
            Catch2::Catch2WithMain
            Threads::Threads
            OpenSSL::Crypto
            ZLIB::ZLIB
            ${FFMPEG_LIBRARIES}
    )
    if(TARGET nudglet-worker-pdf)
        add_dependencies(nudglet_core_tests nudglet-worker-pdf)
        target_compile_definitions(nudglet_core_tests PRIVATE
            "NUDGLET_PDFIUM_WORKER_PATH=\"$<TARGET_FILE:nudglet-worker-pdf>\"")
    endif()

    add_executable(nudglet_desktop_workspace_tests
        tests/command_palette_workspace_test.cpp
        tests/engine_manager_workspace_test.cpp
        tests/batch_action_queue_workspace_test.cpp
        tests/visual_difference_alignment_workspace_test.cpp
        tests/visual_duplicate_clusterer_workspace_test.cpp
        tests/table_rescue_raster_adapter_test.cpp
        tests/audio_gap_inspector_trim_test.cpp
        tests/audio_transcriber_workspace_test.cpp
        tests/binary_hex_inspector_workspace_test.cpp
        tests/batch_link_extractor_workspace_test.cpp
        tests/archive_inspector_workspace_test.cpp
        tests/archive_safety_preflight_workspace_test.cpp
        tests/cross_device_handoff_inbound_provider_test.cpp
        tests/cross_device_handoff_workspace_test.cpp
        tests/cross_device_handoff_content_sources_test.cpp
        tests/json_schema_workbench_workspace_test.cpp
        tests/quick_capture_shelf_workspace_test.cpp
        tests/scan_batch_deskewer_output_test.cpp
        tests/scan_batch_deskewer_workspace_test.cpp
        tests/document_photo_rectifier_workspace_test.cpp
        tests/screen_to_table_engine_pack_test.cpp
        tests/scroll_capture_stitcher_workspace_test.cpp
        tests/loudness_clipping_auditor_workspace_test.cpp
        tests/audio_video_sync_diagnoser_workspace_test.cpp
        tests/citation_doi_auditor_workspace_test.cpp
        tests/git_patch_inspector_workspace_test.cpp
        tests/log_timeline_correlator_workspace_test.cpp
        tests/release_artifact_preflight_workspace_test.cpp
        tests/build_log_root_cause_workspace_test.cpp
        tests/link_rescue_workspace_test.cpp
        tests/broken_link_checker_workspace_test.cpp
        tests/redirect_chain_auditor_workspace_test.cpp
        tests/dns_tls_diagnoser_workspace_test.cpp
        tests/drive_preflight_workspace_test.cpp
        tests/domain_homograph_inspector_workspace_test.cpp
        tests/sql_schema_migration_diff_workspace_test.cpp
        tests/email_thread_cleaner_workspace_test.cpp
        tests/markdown_repair_workspace_test.cpp
        tests/terminology_auditor_workspace_test.cpp
        tests/markdown_asset_auditor_workspace_test.cpp
        tests/text_secret_scrubber_workspace_test.cpp
        tests/structured_data_workbench_workspace_test.cpp
        tests/authorized_watermark_cleanup_workspace_test.cpp
        tests/exif_timestamp_corrector_workspace_test.cpp
        tests/file_identity_workspace_test.cpp
        tests/file_folder_content_diff_workspace_test.cpp
        tests/filename_portability_workspace_test.cpp
        tests/ai_provenance_inspector_workspace_test.cpp
        tests/image_color_profile_workspace_test.cpp
        tests/image_format_compatibility_workspace_test.cpp
        tests/share_check_workspace_test.cpp
        app/desktop/share_check_face_detection.cpp
        tests/upload_doctor_workspace_test.cpp
        tests/pdf_target_size_optimizer_workspace_test.cpp
        tests/table_rescue_workspace_test.cpp
        tests/pdf_geometry_normalizer_workspace_test.cpp
        tests/pdf_geometry_normalizer_qpdf_workspace_test.cpp
        tests/pdf_submission_preflight_workspace_test.cpp
        tests/pdf_font_glyph_auditor_workspace_test.cpp
        tests/pdf_form_annotation_integrity_doctor_workspace_test.cpp
        tests/true_pdf_redaction_workspace_test.cpp
        tests/searchable_pdf_maker_workspace_test.cpp
        tests/submission_package_validator_workspace_test.cpp
        tests/http_response_diagnoser_workspace_test.cpp
        tests/text_compare_workspace_test.cpp
        tests/text_cleanup_workspace_test.cpp
        tests/csv_repair_workspace_test.cpp
        tests/csv_locale_normalizer_workspace_test.cpp
        tests/jsonl_repair_workspace_test.cpp
        tests/regex_workbench_workspace_test.cpp
        tests/jwt_inspector_workspace_test.cpp
        tests/pem_bundle_inspector_workspace_test.cpp
        tests/encoding_line_ending_doctor_workspace_test.cpp
        tests/openapi_contract_diff_workspace_test.cpp
        tests/dependency_sbom_auditor_workspace_test.cpp
        tests/local_network_drop_workspace_test.cpp
        tests/local_network_drop_address_discovery_test.cpp
        tests/local_camera_pixel_conversion_test.cpp
        tests/local_camera_bgra_conversion_test.cpp
        tests/email_attachment_extractor_workspace_test.cpp
        tests/workflow_composer_workspace_test.cpp
        tests/url_query_inspector_workspace_test.cpp
        tests/har_privacy_sanitizer_workspace_test.cpp
        tests/har_timeline_explorer_workspace_test.cpp
        tests/exact_duplicate_finder_workspace_test.cpp
        app/desktop/email_thread_cleaner_workspace.cpp
        app/desktop/jwt_inspector_workspace.cpp
        app/desktop/pem_bundle_inspector_workspace.cpp
        app/desktop/encoding_line_ending_doctor_workspace.cpp
        app/desktop/openapi_contract_diff_workspace.cpp
        app/desktop/dependency_sbom_auditor_workspace.cpp
        app/desktop/local_network_drop_workspace.cpp
        app/desktop/local_network_drop_address_discovery.cpp
        app/desktop/email_attachment_extractor_workspace.cpp
        app/desktop/workflow_composer_workspace.cpp
        app/desktop/url_query_inspector_workspace.cpp
        app/desktop/archive_safety_preflight_workspace.cpp
        app/desktop/archive_inspector_workspace.cpp
        app/desktop/broken_link_checker_workspace.cpp
        app/desktop/dns_tls_diagnoser_workspace.cpp
        app/desktop/drive_preflight_workspace.cpp
        app/desktop/har_privacy_sanitizer_workspace.cpp
        app/desktop/har_timeline_explorer_workspace.cpp
        app/desktop/submission_package_validator_workspace.cpp
        app/desktop/http_response_diagnoser_workspace.cpp
        app/desktop/text_compare_workspace.cpp
        app/desktop/command_palette_workspace.cpp
        app/desktop/engine_manager_workspace.cpp
        app/desktop/batch_action_queue_workspace.cpp
        app/desktop/binary_hex_inspector_workspace.cpp
        app/desktop/batch_link_extractor_workspace.cpp
        app/desktop/binary_region_export.cpp
        app/desktop/cross_device_handoff_workspace.cpp
        app/desktop/cross_device_handoff_inbound_provider.cpp
        app/desktop/json_schema_workbench_workspace.cpp
        app/desktop/quick_capture_shelf_workspace.cpp
        app/desktop/scan_batch_deskewer_output.cpp
        app/desktop/scan_batch_deskewer_workspace.cpp
        app/desktop/document_photo_rectifier_workspace.cpp
        app/desktop/scroll_capture_stitcher_workspace.cpp
        app/desktop/citation_doi_auditor_workspace.cpp
        app/desktop/git_patch_inspector_workspace.cpp
        app/desktop/log_timeline_correlator_workspace.cpp
        app/desktop/release_artifact_preflight_workspace.cpp
        app/desktop/build_log_root_cause_workspace.cpp
        app/desktop/link_rescue_workspace.cpp
        app/desktop/redirect_chain_auditor_workspace.cpp
        app/desktop/domain_homograph_inspector_workspace.cpp
        app/desktop/sql_schema_migration_diff_workspace.cpp
        app/desktop/markdown_repair_workspace.cpp
        app/desktop/terminology_auditor_workspace.cpp
        app/desktop/markdown_asset_auditor_workspace.cpp
        app/desktop/text_secret_scrubber_workspace.cpp
        app/desktop/structured_data_workbench_workspace.cpp
        app/desktop/file_identity_workspace.cpp
        app/desktop/file_folder_content_diff_workspace.cpp
        app/desktop/filename_portability_workspace.cpp
        app/desktop/exact_duplicate_finder_workspace.cpp
        app/desktop/authorized_watermark_cleanup_workspace.cpp
        app/desktop/image_color_profile_workspace.cpp
        app/desktop/audio_transcriber_workspace.cpp
        app/desktop/loudness_clipping_auditor_workspace.cpp
        app/desktop/share_check_workspace.cpp
        app/desktop/upload_doctor_workspace.cpp
        app/desktop/pdf_target_size_optimizer_workspace.cpp
        app/desktop/table_rescue_workspace.cpp
        app/desktop/pdf_geometry_normalizer_workspace.cpp
        app/desktop/pdf_submission_preflight_workspace.cpp
        app/desktop/pdf_font_glyph_auditor_workspace.cpp
        app/desktop/pdf_form_annotation_integrity_doctor_workspace.cpp
        app/desktop/true_pdf_redaction_workspace.cpp
        app/desktop/searchable_pdf_maker_workspace.cpp
        app/desktop/table_rescue_raster_adapter.cpp
        app/desktop/visual_difference_alignment_workspace.cpp
        app/desktop/regex_workbench_workspace.cpp
        app/desktop/visual_duplicate_clusterer_workspace.cpp
        app/desktop/csv_repair_workspace.cpp
        app/desktop/csv_locale_normalizer_workspace.cpp
        app/desktop/jsonl_repair_workspace.cpp
        app/desktop/audio_gap_inspector_trim.cpp
        app/desktop/audio_video_sync_diagnoser_workspace.cpp
        app/desktop/ai_provenance_inspector_workspace.cpp
        app/desktop/exif_timestamp_corrector_workspace.cpp
        app/desktop/text_diagnostics_workspace.cpp
        app/desktop/image_format_compatibility_workspace.cpp
        app/desktop/screen_to_table_workspace.cpp
        tests/ics_calendar_repair_workspace_test.cpp
        app/desktop/ics_calendar_repair_workspace.cpp
        tests/stack_trace_organizer_workspace_test.cpp
        app/desktop/stack_trace_organizer_workspace.cpp
        tests/vcf_contact_repair_workspace_test.cpp
        app/desktop/vcf_contact_repair_workspace.cpp
        tests/desktop_settings_workspace_test.cpp
        app/desktop/desktop_settings_workspace.cpp
    )
    target_compile_features(nudglet_desktop_workspace_tests PRIVATE cxx_std_20)
    set_target_properties(nudglet_desktop_workspace_tests PROPERTIES CXX_EXTENSIONS OFF)
    target_include_directories(nudglet_desktop_workspace_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}" ${FFMPEG_INCLUDE_DIRS})
    target_link_directories(nudglet_desktop_workspace_tests PRIVATE ${FFMPEG_LIBRARY_DIRS})
    target_link_libraries(nudglet_desktop_workspace_tests
        PRIVATE nudglet_core nudglet_platform fltk::fltk Catch2::Catch2WithMain Threads::Threads
                ${FFMPEG_LIBRARIES})
    if(WIN32)
        target_link_libraries(nudglet_desktop_workspace_tests PRIVATE
            mfplat mfreadwrite mfuuid ole32)
    endif()
    include(Catch)
    catch_discover_tests(nudglet_desktop_workspace_tests)

    add_executable(nudglet_platform_process_exchange_test tests/platform_process_exchange_test.cpp)
    target_compile_features(nudglet_platform_process_exchange_test PRIVATE cxx_std_20)
    set_target_properties(nudglet_platform_process_exchange_test PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_platform_process_exchange_test PRIVATE nudglet_platform Threads::Threads)

    add_executable(nudglet_private_temporary_workspace_test tests/private_temporary_workspace_test.cpp)
    target_compile_features(nudglet_private_temporary_workspace_test PRIVATE cxx_std_20)
    set_target_properties(nudglet_private_temporary_workspace_test PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_private_temporary_workspace_test
        PRIVATE nudglet_platform Catch2::Catch2WithMain)
    add_test(NAME private_temporary_workspace COMMAND $<TARGET_FILE:nudglet_private_temporary_workspace_test>)

    add_executable(nudglet_scroll_capture_provider_test tests/scroll_capture_provider_test.cpp)
    target_compile_features(nudglet_scroll_capture_provider_test PRIVATE cxx_std_20)
    set_target_properties(nudglet_scroll_capture_provider_test PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_scroll_capture_provider_test
        PRIVATE nudglet_platform Catch2::Catch2WithMain Threads::Threads)

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(nudglet_wayland_screen_cast_provider_test tests/wayland_screen_cast_provider_test.cpp)
        target_compile_features(nudglet_wayland_screen_cast_provider_test PRIVATE cxx_std_20)
        set_target_properties(nudglet_wayland_screen_cast_provider_test PROPERTIES CXX_EXTENSIONS OFF)
        target_link_libraries(nudglet_wayland_screen_cast_provider_test
            PRIVATE nudglet_platform Catch2::Catch2WithMain Threads::Threads)
    endif()

    add_executable(nudglet_pdfium_worker_client_test tests/pdfium_worker_client_test.cpp)
    target_sources(nudglet_pdfium_worker_client_test PRIVATE
        app/desktop/near_duplicate_pdfium_provider.cpp
        app/desktop/table_rescue_pdfium_provider.cpp)
    target_compile_features(nudglet_pdfium_worker_client_test PRIVATE cxx_std_20)
    set_target_properties(nudglet_pdfium_worker_client_test PROPERTIES CXX_EXTENSIONS OFF)
    target_include_directories(nudglet_pdfium_worker_client_test PRIVATE app/desktop)
    target_link_libraries(nudglet_pdfium_worker_client_test
        PRIVATE nudglet_platform ${NUDGLET_JSON_TARGET} Threads::Threads)

    add_executable(nudglet_podofo_searchable_pdf_worker_client_test
        tests/podofo_searchable_pdf_worker_client_test.cpp)
    target_compile_features(nudglet_podofo_searchable_pdf_worker_client_test PRIVATE cxx_std_20)
    set_target_properties(nudglet_podofo_searchable_pdf_worker_client_test PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_podofo_searchable_pdf_worker_client_test
        PRIVATE nudglet_platform ${NUDGLET_JSON_TARGET} Threads::Threads)

    add_executable(nudglet_searchable_pdf_workflow_fixture
        tests/searchable_pdf_workflow_fixture_worker.cpp)
    target_compile_features(nudglet_searchable_pdf_workflow_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_searchable_pdf_workflow_fixture PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_searchable_pdf_workflow_fixture
        PRIVATE nudglet_core ${NUDGLET_JSON_TARGET})

    add_executable(nudglet_searchable_pdf_workflow_test tests/searchable_pdf_workflow_test.cpp)
    target_compile_features(nudglet_searchable_pdf_workflow_test PRIVATE cxx_std_20)
    set_target_properties(nudglet_searchable_pdf_workflow_test PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_searchable_pdf_workflow_test
        PRIVATE nudglet_core nudglet_platform Catch2::Catch2WithMain Threads::Threads)
    target_compile_definitions(nudglet_searchable_pdf_workflow_test PRIVATE
        NUDGLET_SEARCHABLE_PDF_WORKFLOW_FIXTURE_PATH="$<TARGET_FILE:nudglet_searchable_pdf_workflow_fixture>")
    add_dependencies(nudglet_searchable_pdf_workflow_test nudglet_searchable_pdf_workflow_fixture)

    add_executable(nudglet_alpha_edge_cli_fixture tests/alpha_edge_halo_repair_cli_fixture.cpp)
    target_compile_features(nudglet_alpha_edge_cli_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_alpha_edge_cli_fixture PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_alpha_edge_cli_fixture PRIVATE nudglet_core)

    add_executable(nudglet_image_color_profile_cli_fixture tests/image_color_profile_cli_fixture.cpp)
    target_compile_features(nudglet_image_color_profile_cli_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_image_color_profile_cli_fixture PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_image_color_profile_cli_fixture PRIVATE ZLIB::ZLIB)

    add_executable(nudglet_exif_timestamp_cli_fixture tests/exif_timestamp_corrector_cli_fixture.cpp)
    target_compile_features(nudglet_exif_timestamp_cli_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_exif_timestamp_cli_fixture PROPERTIES CXX_EXTENSIONS OFF)

    add_executable(nudglet_image_metadata_privacy_cli_fixture tests/image_metadata_privacy_auditor_cli_fixture.cpp)
    target_compile_features(nudglet_image_metadata_privacy_cli_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_image_metadata_privacy_cli_fixture PROPERTIES CXX_EXTENSIONS OFF)

    add_executable(nudglet_media_metadata_privacy_cleaner_cli_fixture
        tests/media_metadata_privacy_cleaner_cli_fixture.cpp)
    target_compile_features(nudglet_media_metadata_privacy_cleaner_cli_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_media_metadata_privacy_cleaner_cli_fixture PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_media_metadata_privacy_cleaner_cli_fixture PRIVATE ZLIB::ZLIB)

    add_executable(nudglet_screen_table_cli_fixture tests/screen_to_table_cli_fixture.cpp)
    target_compile_features(nudglet_screen_table_cli_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_screen_table_cli_fixture PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_screen_table_cli_fixture PRIVATE nudglet_core)

    add_executable(nudglet_scroll_capture_cli_fixture tests/scroll_capture_stitcher_cli_fixture.cpp)
    target_compile_features(nudglet_scroll_capture_cli_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_scroll_capture_cli_fixture PROPERTIES CXX_EXTENSIONS OFF)

    add_executable(nudglet_scan_deskewer_pdf_cli_fixture tests/scan_batch_deskewer_pdf_cli_fixture.cpp)
    target_compile_features(nudglet_scan_deskewer_pdf_cli_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_scan_deskewer_pdf_cli_fixture PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(nudglet_scan_deskewer_pdf_cli_fixture PRIVATE nudglet_core)

    add_executable(nudglet_batch_queue_cli_fixture tests/batch_action_queue_cli_fixture.cpp)
    target_compile_features(nudglet_batch_queue_cli_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_batch_queue_cli_fixture PROPERTIES CXX_EXTENSIONS OFF)

    add_executable(nudglet_archive_inspector_cli_fixture tests/archive_inspector_cli_fixture.cpp)
    target_compile_features(nudglet_archive_inspector_cli_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_archive_inspector_cli_fixture PROPERTIES CXX_EXTENSIONS OFF)

    add_executable(nudglet_audio_gap_inspector_cli_fixture tests/audio_gap_inspector_cli_fixture.cpp)
    target_compile_features(nudglet_audio_gap_inspector_cli_fixture PRIVATE cxx_std_20)
    set_target_properties(nudglet_audio_gap_inspector_cli_fixture PROPERTIES CXX_EXTENSIONS OFF)
    target_include_directories(nudglet_audio_gap_inspector_cli_fixture PRIVATE ${FFMPEG_INCLUDE_DIRS})
    target_link_directories(nudglet_audio_gap_inspector_cli_fixture PRIVATE ${FFMPEG_LIBRARY_DIRS})
    target_link_libraries(nudglet_audio_gap_inspector_cli_fixture PRIVATE ${FFMPEG_LIBRARIES})

    catch_discover_tests(nudglet_core_tests)
    add_test(NAME platform_process_exchange COMMAND $<TARGET_FILE:nudglet_platform_process_exchange_test>)
    add_test(NAME scroll_capture_provider COMMAND $<TARGET_FILE:nudglet_scroll_capture_provider_test>)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME wayland_screen_cast_provider
            COMMAND $<TARGET_FILE:nudglet_wayland_screen_cast_provider_test>)
    endif()
    add_test(NAME pdfium_worker_client_protocol COMMAND $<TARGET_FILE:nudglet_pdfium_worker_client_test>)
    add_test(NAME podofo_searchable_pdf_worker_client_protocol
        COMMAND $<TARGET_FILE:nudglet_podofo_searchable_pdf_worker_client_test>)
    add_test(NAME searchable_pdf_workflow COMMAND $<TARGET_FILE:nudglet_searchable_pdf_workflow_test>)
    add_test(
        NAME archive_inspector_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DARCHIVE_FIXTURE=$<TARGET_FILE:nudglet_archive_inspector_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/archive-inspector-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/archive_inspector_cli_test.cmake"
    )
    add_test(
        NAME archive_safety_preflight_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DARCHIVE_FIXTURE=$<TARGET_FILE:nudglet_archive_inspector_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/archive-safety-preflight-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/archive_safety_preflight_cli_test.cmake"
    )
    add_test(
        NAME audio_gap_inspector_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DAUDIO_GAP_FIXTURE=$<TARGET_FILE:nudglet_audio_gap_inspector_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/audio-gap-inspector-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/audio_gap_inspector_cli_test.cmake"
    )
    add_test(
        NAME http_response_diagnoser_cli_privacy_and_export
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/http-response-diagnoser-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/http_response_diagnoser_cli_test.cmake"
    )
    add_test(
        NAME terminology_cli_glossary_validation
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/terminology-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/terminology_cli_test.cmake"
    )
    add_test(
        NAME share_check_cli_privacy
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DNUDGLET_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/share_check_cli_test.cmake"
    )
    if(TARGET nudglet-worker-pdf)
        add_test(
            NAME pdf_redaction_inspect_cli_privacy
            COMMAND "${CMAKE_COMMAND}"
                "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
                "-DNUDGLET_PDFIUM_WORKER=$<TARGET_FILE:nudglet-worker-pdf>"
                "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/pdf-redaction-inspect-cli-test"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/pdf_redaction_inspect_cli_test.cmake"
        )
    endif()
    add_test(
        NAME upload_doctor_cli_workflow
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DNUDGLET_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/upload_doctor_cli_test.cmake"
    )
    add_test(
        NAME text_compare_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/text-compare-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/text_compare_cli_test.cmake"
    )
    add_test(
        NAME text_cleanup_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/text-cleanup-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/text_cleanup_cli_test.cmake"
    )
    add_test(
        NAME natural_rewrite_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/natural-rewrite-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/natural_rewrite_cli_test.cmake"
    )
    add_test(
        NAME unicode_detective_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/unicode-detective-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/unicode_detective_cli_test.cmake"
    )
    add_test(
        NAME citation_audit_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/citation-audit-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/citation_audit_cli_test.cmake"
    )
    add_test(
        NAME authorized_watermark_cleanup_cli_safety
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/authorized-watermark-cleanup-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/authorized_watermark_cleanup_cli_test.cmake"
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
        NAME markdown_asset_auditor_extended_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/markdown-asset-auditor-extended-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/markdown_asset_auditor_cli_test.cmake"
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
    add_test(
        NAME csv_locale_normalizer_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/csv-locale-normalizer-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/csv_locale_normalizer_cli_test.cmake"
    )
    add_test(
        NAME structured_data_workbench_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/structured-data-workbench-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/structured_data_workbench_cli_test.cmake"
    )
    add_test(
        NAME jsonl_repair_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/jsonl-repair-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/jsonl_repair_cli_test.cmake"
    )
    add_test(
        NAME encoding_line_endings_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/encoding-line-endings-cli-test"
            "-DNUDGLET_SOURCE_DIRECTORY=${CMAKE_CURRENT_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/encoding_line_endings_cli_test.cmake"
    )
    add_test(
        NAME json_schema_workbench_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/json-schema-workbench-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/json_schema_workbench_cli_test.cmake"
    )
    add_test(
        NAME regex_workbench_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/regex-workbench-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/regex_workbench_cli_test.cmake"
    )
    add_test(
        NAME jwt_inspector_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/jwt-inspector-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/jwt_inspector_cli_test.cmake"
    )
    add_test(
        NAME secret_scanner_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/secret-scanner-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/secret_scanner_cli_test.cmake"
    )
    add_test(
        NAME openapi_contract_diff_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/openapi-contract-diff-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/openapi_contract_diff_cli_test.cmake"
    )
    add_test(
        NAME pem_bundle_inspector_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/pem-bundle-inspector-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/pem_bundle_inspector_cli_test.cmake"
    )
    add_test(
        NAME log_timeline_correlator_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/log-timeline-correlator-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/log_timeline_correlator_cli_test.cmake"
    )
    add_test(
        NAME stack_trace_organizer_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/stack-trace-organizer-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/stack_trace_organizer_cli_test.cmake"
    )
    add_test(
        NAME git_patch_inspector_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/git-patch-inspector-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/git_patch_inspector_cli_test.cmake"
    )
    add_test(
        NAME configuration_file_doctor_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/configuration-file-doctor-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/configuration_file_doctor_cli_test.cmake"
    )
    add_test(
        NAME binary_hex_inspector_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/binary-hex-inspector-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/binary_hex_inspector_cli_test.cmake"
    )
    add_test(
        NAME release_artifact_preflight_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/release-artifact-preflight-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/release_artifact_preflight_cli_test.cmake"
    )
    add_test(
        NAME link_rescue_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/link-rescue-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/link_rescue_cli_test.cmake"
    )
    add_test(
        NAME redirect_chain_auditor_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/redirect-chain-auditor-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/redirect_chain_auditor_cli_test.cmake"
    )
    add_test(
        NAME domain_homograph_inspector_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/domain-homograph-inspector-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/domain_homograph_inspector_cli_test.cmake"
    )
    add_test(
        NAME build_log_root_cause_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/build-log-root-cause-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/build_log_root_cause_cli_test.cmake"
    )
    add_test(
        NAME dependency_sbom_auditor_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/dependency-sbom-auditor-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/dependency_sbom_auditor_cli_test.cmake"
    )
    add_test(
        NAME sql_schema_migration_diff_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/sql-schema-migration-diff-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/sql_schema_migration_diff_cli_test.cmake"
    )
    add_test(
        NAME batch_link_extractor_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/batch-link-extractor-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/batch_link_extractor_cli_test.cmake"
    )
    add_test(
        NAME broken_link_checker_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/broken-link-checker-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/broken_link_checker_cli_test.cmake"
    )
    add_test(
        NAME qr_barcode_builder_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DNUDGLET_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/qr-barcode-builder-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/qr_barcode_builder_cli_test.cmake"
    )
    add_test(
        NAME pdf_fit_plan_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DNUDGLET_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/pdf_fit_plan_cli_test.cmake"
    )
    add_test(
        NAME pdf_target_size_optimizer_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/pdf_target_size_optimizer_cli_test.cmake"
    )
    add_test(
        NAME upload_doctor_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DNUDGLET_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/upload-doctor-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/upload_doctor_cli_test.cmake"
    )
    add_test(
        NAME table_rescue_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DNUDGLET_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DSCREEN_TABLE_FIXTURE=$<TARGET_FILE:nudglet_screen_table_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/table-rescue-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/table_rescue_cli_test.cmake"
    )
    add_test(
        NAME visual_duplicate_clusterer_recursive_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DIMAGE_FIXTURE=$<TARGET_FILE:nudglet_screen_table_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/visual-duplicate-clusterer-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/visual_duplicate_clusterer_cli_test.cmake"
    )
    add_test(
        NAME pdf_geometry_plan_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DNUDGLET_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/pdf-geometry-plan-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/pdf_geometry_plan_cli_test.cmake"
    )
    add_test(
        NAME pdf_structure_doctor_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/pdf-structure-doctor-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/pdf_structure_doctor_cli_test.cmake"
    )
    add_test(
        NAME image_print_preflight_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/image-print-preflight-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/image_print_preflight_cli_test.cmake"
    )
    add_test(
        NAME filename_portability_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/filename-portability-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/filename_portability_cli_test.cmake"
    )
    add_test(
        NAME drive_preflight_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/drive-preflight-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/drive_preflight_cli_test.cmake"
    )
    add_test(
        NAME screen_to_table_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DSCREEN_TABLE_FIXTURE=$<TARGET_FILE:nudglet_screen_table_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/screen-to-table-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/screen_to_table_cli_test.cmake"
    )
    add_test(
        NAME scroll_capture_stitcher_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DSCROLL_CAPTURE_FIXTURE=$<TARGET_FILE:nudglet_scroll_capture_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/scroll-capture-stitcher-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/scroll_capture_stitcher_cli_test.cmake"
    )
    add_test(
        NAME scan_batch_deskewer_pdf_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DSCAN_DESKEW_FIXTURE=$<TARGET_FILE:nudglet_scan_deskewer_pdf_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/scan-batch-deskewer-pdf-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/scan_batch_deskewer_pdf_cli_test.cmake"
    )
    add_test(
        NAME near_duplicate_document_finder_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/near-duplicate-document-finder-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/near_duplicate_document_finder_cli_test.cmake"
    )
    add_test(
        NAME file_folder_content_diff_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/file-folder-content-diff-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/file_folder_content_diff_cli_test.cmake"
    )
    add_test(
        NAME folder_snapshot_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/folder-snapshot-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/folder_snapshot_cli_test.cmake"
    )
    add_test(
        NAME verified_file_splitter_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/verified-file-splitter-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/verified_file_splitter_cli_test.cmake"
    )
    add_test(
        NAME exact_duplicate_finder_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/exact-duplicate-finder-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/exact_duplicate_finder_cli_test.cmake"
    )
    add_test(
        NAME vcf_contact_repair_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/vcf-contact-repair-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/vcf_contact_repair_cli_test.cmake"
    )
    add_test(
        NAME email_attachment_extractor_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/email-attachment-extractor-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/email_attachment_extractor_cli_test.cmake"
    )
    add_test(
        NAME loudness_media_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/loudness-media-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/loudness_media_cli_test.cmake"
    )
    add_test(
        NAME email_authentication_analyzer_cli_privacy
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/email-authentication-analyzer-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/email_authentication_analyzer_cli_test.cmake"
    )
    add_test(
        NAME submission_package_validator_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/submission-package-validator-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/submission_package_validator_cli_test.cmake"
    )
    add_test(
        NAME subtitle_sync_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/subtitle-sync-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/subtitle_sync_cli_test.cmake"
    )
    add_test(
        NAME subtitle_repair_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/subtitle-repair-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/subtitle_repair_cli_test.cmake"
    )
    add_test(
        NAME pdf_submission_preflight_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/pdf-submission-preflight-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/pdf_submission_preflight_cli_test.cmake"
    )
    add_test(
        NAME batch_action_queue_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/batch-action-queue-cli-test"
            "-DBATCH_QUEUE_FIXTURE=$<TARGET_FILE:nudglet_batch_queue_cli_fixture>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/batch_action_queue_cli_test.cmake"
    )
    add_test(
        NAME workflow_composer_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/workflow-composer-cli-test"
            "-DSOURCE_DIRECTORY=${CMAKE_CURRENT_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/workflow_composer_cli_test.cmake"
    )
    add_test(
        NAME audio_transcriber_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/audio-transcriber-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/audio_transcriber_cli_test.cmake"
    )
    add_test(
        NAME audio_video_sync_auto_cli_privacy
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/audio-video-sync-auto-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/audio_video_sync_event_match_cli_test.cmake"
    )
    add_test(
        NAME watermark_studio_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DALPHA_EDGE_FIXTURE=$<TARGET_FILE:nudglet_alpha_edge_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/watermark-studio-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/watermark_studio_cli_test.cmake"
    )
    add_test(
        NAME animated_image_integrity_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/animated-image-integrity-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/animated_image_integrity_cli_test.cmake"
    )
    add_test(
        NAME image_format_compatibility_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/image-format-compatibility-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/image_format_compatibility_cli_test.cmake"
    )
    add_test(
        NAME image_metadata_privacy_auditor_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DIMAGE_METADATA_FIXTURE=$<TARGET_FILE:nudglet_image_metadata_privacy_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/image-metadata-privacy-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/image_metadata_privacy_auditor_cli_test.cmake"
    )
    add_test(
        NAME media_metadata_privacy_cleaner_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DMETADATA_CLEANER_FIXTURE=$<TARGET_FILE:nudglet_media_metadata_privacy_cleaner_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/media-metadata-privacy-cleaner-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/media_metadata_privacy_cleaner_cli_test.cmake"
    )
    add_test(
        NAME visual_difference_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/visual-difference-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/visual_difference_cli_test.cmake"
    )
    add_test(
        NAME ai_provenance_inspector_cli_privacy
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/ai-provenance-inspector-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/ai_provenance_inspector_cli_test.cmake"
    )
    add_test(
        NAME alpha_edge_halo_repair_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/alpha-edge-halo-repair-cli-test"
            "-DALPHA_EDGE_FIXTURE=$<TARGET_FILE:nudglet_alpha_edge_cli_fixture>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/alpha_edge_halo_repair_cli_test.cmake"
    )
    add_test(
        NAME image_color_profile_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DIMAGE_COLOR_PROFILE_FIXTURE=$<TARGET_FILE:nudglet_image_color_profile_cli_fixture>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/image-color-profile-cli-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/image_color_profile_cli_test.cmake"
    )
    add_test(
        NAME exif_timestamp_corrector_cli_workflows
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/exif-timestamp-corrector-cli-test"
            "-DEXIF_FIXTURE=$<TARGET_FILE:nudglet_exif_timestamp_cli_fixture>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/exif_timestamp_corrector_cli_test.cmake"
    )
    add_test(
        NAME url_query_inspector_cli_privacy_and_edits
        COMMAND "${CMAKE_COMMAND}"
            "-DNUDGLET_CLI=$<TARGET_FILE:nudglet>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/url_query_inspector_cli_test.cmake"
    )
endif()

include(GNUInstallDirs)
if(APPLE)
    set_target_properties(Nudglet PROPERTIES INSTALL_RPATH "@executable_path/../Frameworks")
    set_target_properties(nudglet PROPERTIES INSTALL_RPATH "@executable_path/../Nudglet.app/Contents/Frameworks")
    set(NUDGLET_WORKER_INSTALL_RPATH "@executable_path/../Frameworks")
elseif(UNIX)
    set_target_properties(Nudglet nudglet PROPERTIES INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
    set(NUDGLET_WORKER_INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
endif()
if(DEFINED NUDGLET_WORKER_INSTALL_RPATH)
    foreach(worker_target IN ITEMS
            nudglet-worker-pdf nudglet-worker-ocr nudglet-worker-archive
            nudglet-worker-network nudglet-worker-face-detection nudglet-worker-searchable-pdf)
        if(TARGET ${worker_target})
            set_target_properties(${worker_target} PROPERTIES INSTALL_RPATH "${NUDGLET_WORKER_INSTALL_RPATH}")
        endif()
    endforeach()
endif()

set(NUDGLET_RUNTIME_DEPENDENCY_DIRECTORIES "")
foreach(_runtime_prefix IN LISTS CMAKE_PREFIX_PATH)
    if(IS_DIRECTORY "${_runtime_prefix}/bin")
        list(APPEND NUDGLET_RUNTIME_DEPENDENCY_DIRECTORIES "${_runtime_prefix}/bin")
    endif()
endforeach()

if(WIN32)
    set(NUDGLET_RUNTIME_DEPENDENCY_FILTERS
        PRE_EXCLUDE_REGEXES "api-ms-win-.*" "ext-ms-win-.*"
        POST_EXCLUDE_REGEXES ".*[Ww]indows[/\\\\].*"
        DIRECTORIES ${NUDGLET_RUNTIME_DEPENDENCY_DIRECTORIES})
elseif(APPLE)
    set(NUDGLET_RUNTIME_DEPENDENCY_FILTERS
        PRE_EXCLUDE_REGEXES ".*/System/Library/.*" ".*/usr/lib/.*"
        POST_EXCLUDE_REGEXES ".*/System/Library/.*" ".*/usr/lib/.*")
else()
    set(NUDGLET_RUNTIME_DEPENDENCY_FILTERS
        PRE_EXCLUDE_REGEXES "linux-vdso.*"
        POST_EXCLUDE_REGEXES "^/lib/.*" "^/usr/lib/.*")
endif()
install(TARGETS nudglet Nudglet
    RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
    BUNDLE DESTINATION .
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
if(UNIX AND NOT APPLE)
    install(FILES packaging/linux/org.nudglet.Nudglet.desktop
        DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
    install(FILES packaging/linux/org.nudglet.Nudglet.svg
        DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps")
    install(FILES packaging/linux/org.nudglet.Nudglet.metainfo.xml
        DESTINATION "${CMAKE_INSTALL_DATADIR}/metainfo")
endif()
if(TARGET nudglet-worker-pdf)
    if(APPLE)
        install(TARGETS nudglet-worker-pdf
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION Nudglet.app/Contents/MacOS
        )
    else()
        install(TARGETS nudglet-worker-pdf
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        )
    endif()
    if(EXISTS "${NUDGLET_PDFIUM_SDK_ROOT}/licenses")
        install(DIRECTORY "${NUDGLET_PDFIUM_SDK_ROOT}/licenses/"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/Nudglet/pdfium")
    endif()
    foreach(pdfium_metadata IN ITEMS
            "${NUDGLET_PDFIUM_SDK_ROOT}/README.md"
            "${NUDGLET_PDFIUM_SDK_ROOT}/metadata/build-metadata.json"
            "${NUDGLET_PDFIUM_SDK_ROOT}/metadata/dependency-revisions.txt"
            "${NUDGLET_PDFIUM_SDK_ROOT}/metadata/args.gn"
            "${NUDGLET_PDFIUM_SDK_ROOT}/SHA256SUMS")
        if(EXISTS "${pdfium_metadata}")
            install(FILES "${pdfium_metadata}"
                DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/Nudglet/pdfium")
        endif()
    endforeach()
endif()
if(TARGET nudglet-worker-ocr)
    if(APPLE)
        install(TARGETS nudglet-worker-ocr
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION Nudglet.app/Contents/MacOS
        )
    else()
        install(TARGETS nudglet-worker-ocr
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        )
    endif()
endif()
if(TARGET nudglet-worker-archive)
    if(APPLE)
        install(TARGETS nudglet-worker-archive
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION Nudglet.app/Contents/MacOS
        )
    else()
        install(TARGETS nudglet-worker-archive
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        )
    endif()
endif()
if(TARGET nudglet-worker-network)
    if(APPLE)
        install(TARGETS nudglet-worker-network
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION Nudglet.app/Contents/MacOS
        )
    else()
        install(TARGETS nudglet-worker-network
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        )
    endif()
endif()
if(TARGET nudglet-worker-media)
    if(APPLE)
        install(TARGETS nudglet-worker-media
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION Nudglet.app/Contents/MacOS
        )
    else()
        install(TARGETS nudglet-worker-media
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        )
    endif()
endif()
if(TARGET nudglet-worker-image)
    if(APPLE)
        install(TARGETS nudglet-worker-image
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION Nudglet.app/Contents/MacOS
        )
    else()
        install(TARGETS nudglet-worker-image
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        )
    endif()
endif()
if(TARGET nudglet-worker-face-detection)
    if(APPLE)
        install(TARGETS nudglet-worker-face-detection
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION Nudglet.app/Contents/MacOS
        )
    else()
        install(TARGETS nudglet-worker-face-detection
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        )
    endif()
endif()
if(TARGET nudglet-worker-searchable-pdf)
    if(APPLE)
        install(TARGETS nudglet-worker-searchable-pdf
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION Nudglet.app/Contents/MacOS)
    else()
        install(TARGETS nudglet-worker-searchable-pdf
            RUNTIME_DEPENDENCIES ${NUDGLET_RUNTIME_DEPENDENCY_FILTERS}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()
    if(EXISTS "${podofo_DIR}/copyright")
        install(FILES "${podofo_DIR}/copyright"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/Nudglet/podofo")
    endif()
endif()
install(TARGETS nudglet_core
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY core/include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES LICENSE THIRD_PARTY_NOTICES.md README.md
    DESTINATION ${CMAKE_INSTALL_DOCDIR}
)
install(DIRECTORY docs/ DESTINATION ${CMAKE_INSTALL_DOCDIR})

set(CPACK_PACKAGE_NAME "Nudglet")
set(CPACK_PACKAGE_VENDOR "Nudglet contributors")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Native local-first utility suite")
set(CPACK_PACKAGE_INSTALL_DIRECTORY "Nudglet")
set(CPACK_PACKAGE_DESCRIPTION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
set(CPACK_PACKAGE_FILE_NAME "Nudglet-${PROJECT_VERSION}-${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}")
if(WIN32)
    set(CPACK_GENERATOR "ZIP;NSIS")
elseif(APPLE)
    set(CPACK_GENERATOR "DragNDrop;TGZ")
else()
    set(CPACK_GENERATOR "TGZ;DEB;RPM")
    set(CPACK_DEBIAN_PACKAGE_MAINTAINER "Nudglet contributors")
    set(CPACK_RPM_PACKAGE_LICENSE "GPL-3.0-only")
endif()
include(CPack)
