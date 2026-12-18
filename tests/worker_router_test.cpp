// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/worker_router.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>
#include <vector>

using namespace nudglet;
using namespace nudglet::workers;

TEST_CASE("worker operation routes map only to implemented executable families") {
    const auto expect = [](WorkerOperation operation, WorkerFamily family, std::string_view executable,
                           std::string_view argument) {
        const auto route = route_worker_operation(operation);
        REQUIRE(route.has_value());
        CHECK(route->family == family);
        CHECK(route->executable_stem == executable);
        CHECK(route->protocol_argument == argument);
    };
    expect(WorkerOperation::pdf_inspect_document, WorkerFamily::pdfium, "nudglet-worker-pdf",
           "--protocol-stdio-v1");
    expect(WorkerOperation::pdf_extract_page_text, WorkerFamily::pdfium, "nudglet-worker-pdf",
           "--protocol-stdio-v1");
    expect(WorkerOperation::pdf_extract_page_text_layout, WorkerFamily::pdfium, "nudglet-worker-pdf",
           "--protocol-stdio-v1");
    expect(WorkerOperation::pdf_render_page_rgb24, WorkerFamily::pdfium, "nudglet-worker-pdf",
           "--protocol-stdio-v1");
    expect(WorkerOperation::ocr_list_installed_languages, WorkerFamily::tesseract_ocr,
           "nudglet-worker-ocr", {});
    expect(WorkerOperation::ocr_recognize_rgb24, WorkerFamily::tesseract_ocr,
           "nudglet-worker-ocr", {});
    expect(WorkerOperation::face_count_rgb24, WorkerFamily::opencv_face_detection,
           "nudglet-worker-face-detection", {});
    expect(WorkerOperation::searchable_pdf_add_invisible_text, WorkerFamily::podofo_searchable_pdf,
           "nudglet-worker-searchable-pdf", "--protocol-stdio-v1");
    expect(WorkerOperation::archive_list_entries, WorkerFamily::archive, "nudglet-worker-archive", {});
    expect(WorkerOperation::network_public_http_hop, WorkerFamily::network, "nudglet-worker-network", {});
    expect(WorkerOperation::media_probe_streams, WorkerFamily::media, "nudglet-worker-media", {});
    expect(WorkerOperation::image_decode_rgb24, WorkerFamily::image, "nudglet-worker-image", {});
    expect(WorkerOperation::image_encode_png, WorkerFamily::image, "nudglet-worker-image", {});

    CHECK_FALSE(route_worker_operation(static_cast<WorkerOperation>(255)).has_value());
}

TEST_CASE("worker launch resolution preserves direct argv and reports missing workers truthfully") {
    const auto application = std::filesystem::current_path() / "bin" / "nudglet";
#if defined(_WIN32)
    const auto expected_executable = application.parent_path() / "nudglet-worker-pdf.exe";
#else
    const auto expected_executable = application.parent_path() / "nudglet-worker-pdf";
#endif
    std::vector<std::filesystem::path> probes;
    const auto installed = [&](const std::filesystem::path& path) {
        probes.push_back(path);
        return path.filename() == expected_executable.filename();
    };

    const auto resolved = resolve_worker_launch_target(WorkerOperation::pdf_inspect_document,
                                                       application, {}, installed);
    REQUIRE(std::holds_alternative<WorkerLaunchTarget>(resolved));
    const auto& launch = std::get<WorkerLaunchTarget>(resolved);
    CHECK(launch.executable == expected_executable);
    CHECK(launch.arguments == std::vector<std::string>{"--protocol-stdio-v1"});
    REQUIRE(probes.size() == 1U);
    CHECK(probes.front() == launch.executable);

    const auto absent = resolve_worker_launch_target(WorkerOperation::ocr_list_installed_languages,
                                                     application, {}, [](const auto&) { return false; });
    REQUIRE(std::holds_alternative<OperationError>(absent));
    CHECK(std::get<OperationError>(absent).code == OperationErrorCode::unsupported);
    CHECK(std::get<OperationError>(absent).message.find("Tesseract OCR") != std::string::npos);

    const auto explicit_missing = resolve_worker_launch_target(
        WorkerOperation::face_count_rgb24, application, application.parent_path() / "selected-worker",
        [](const auto&) { return false; });
    REQUIRE(std::holds_alternative<OperationError>(explicit_missing));
    CHECK(std::get<OperationError>(explicit_missing).code == OperationErrorCode::not_found);

    const auto relative = resolve_worker_launch_target(
        WorkerOperation::face_count_rgb24, application, "worker", [](const auto&) { return true; });
    REQUIRE(std::holds_alternative<OperationError>(relative));
    CHECK(std::get<OperationError>(relative).code == OperationErrorCode::invalid_input);

    const auto archive_probe = [](const std::filesystem::path& path) {
        const auto filename = path.filename().string();
        return filename == "nudglet-worker-archive" || filename == "nudglet-worker-archive.exe";
    };
    const auto archive_installed =
        resolve_worker_launch_target(WorkerOperation::archive_list_entries, application, {}, archive_probe);
    REQUIRE(std::holds_alternative<WorkerLaunchTarget>(archive_installed));
    const auto& archive_launch = std::get<WorkerLaunchTarget>(archive_installed);
    CHECK(archive_launch.route.family == WorkerFamily::archive);
    CHECK(archive_launch.arguments.empty());
    CHECK(archive_launch.executable.parent_path() == application.parent_path());

    const auto archive_absent = resolve_worker_launch_target(
        WorkerOperation::archive_list_entries, application, {}, [](const auto&) { return false; });
    REQUIRE(std::holds_alternative<OperationError>(archive_absent));
    CHECK(std::get<OperationError>(archive_absent).code == OperationErrorCode::unsupported);
    CHECK(std::get<OperationError>(archive_absent).message.find("libarchive") != std::string::npos);

    const auto network_probe = [](const std::filesystem::path& path) {
        const auto filename = path.filename().string();
        return filename == "nudglet-worker-network" || filename == "nudglet-worker-network.exe";
    };
    const auto network_installed =
        resolve_worker_launch_target(WorkerOperation::network_public_http_hop, application, {}, network_probe);
    REQUIRE(std::holds_alternative<WorkerLaunchTarget>(network_installed));
    const auto& network_launch = std::get<WorkerLaunchTarget>(network_installed);
    CHECK(network_launch.route.family == WorkerFamily::network);
    CHECK(network_launch.arguments.empty());
    CHECK(network_launch.executable.parent_path() == application.parent_path());

    const auto network_absent = resolve_worker_launch_target(
        WorkerOperation::network_public_http_hop, application, {}, [](const auto&) { return false; });
    REQUIRE(std::holds_alternative<OperationError>(network_absent));
    CHECK(std::get<OperationError>(network_absent).code == OperationErrorCode::unsupported);
    CHECK(std::get<OperationError>(network_absent).message.find("libcurl") != std::string::npos);

    const auto media_probe = [](const std::filesystem::path& path) {
        const auto filename = path.filename().string();
        return filename == "nudglet-worker-media" || filename == "nudglet-worker-media.exe";
    };
    const auto media_installed =
        resolve_worker_launch_target(WorkerOperation::media_probe_streams, application, {}, media_probe);
    REQUIRE(std::holds_alternative<WorkerLaunchTarget>(media_installed));
    const auto& media_launch = std::get<WorkerLaunchTarget>(media_installed);
    CHECK(media_launch.route.family == WorkerFamily::media);
    CHECK(media_launch.arguments.empty());
    CHECK(media_launch.executable.parent_path() == application.parent_path());

    const auto media_absent = resolve_worker_launch_target(
        WorkerOperation::media_probe_streams, application, {}, [](const auto&) { return false; });
    REQUIRE(std::holds_alternative<OperationError>(media_absent));
    CHECK(std::get<OperationError>(media_absent).code == OperationErrorCode::unsupported);
    CHECK(std::get<OperationError>(media_absent).message.find("FFmpeg") != std::string::npos);

    const auto image_probe = [](const std::filesystem::path& path) {
        const auto filename = path.filename().string();
        return filename == "nudglet-worker-image" || filename == "nudglet-worker-image.exe";
    };
    const auto image_installed =
        resolve_worker_launch_target(WorkerOperation::image_decode_rgb24, application, {}, image_probe);
    REQUIRE(std::holds_alternative<WorkerLaunchTarget>(image_installed));
    const auto& image_launch = std::get<WorkerLaunchTarget>(image_installed);
    CHECK(image_launch.route.family == WorkerFamily::image);
    CHECK(image_launch.arguments.empty());
    CHECK(image_launch.executable.parent_path() == application.parent_path());

    const auto image_absent = resolve_worker_launch_target(
        WorkerOperation::image_encode_png, application, {}, [](const auto&) { return false; });
    REQUIRE(std::holds_alternative<OperationError>(image_absent));
    CHECK(std::get<OperationError>(image_absent).code == OperationErrorCode::unsupported);
    CHECK(std::get<OperationError>(image_absent).message.find("FFmpeg image") != std::string::npos);
}

TEST_CASE("worker families without a request flag retain an empty argument vector") {
    const auto resolved = resolve_worker_launch_target(
        WorkerOperation::face_count_rgb24, std::filesystem::current_path() / "nudglet", {},
        [](const auto&) { return true; });
    REQUIRE(std::holds_alternative<WorkerLaunchTarget>(resolved));
    CHECK(std::get<WorkerLaunchTarget>(resolved).arguments.empty());
}
