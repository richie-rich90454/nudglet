// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/folder_snapshot.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

namespace {

using namespace nudglet::diagnostics;

[[nodiscard]] std::string unique_suffix() {
    static std::atomic<unsigned long long> sequence{0U};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::to_string(stamp) + "-" + std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed));
}

class TemporaryTree final {
public:
    TemporaryTree() {
        root_ = std::filesystem::temp_directory_path() / ("nudglet-folder-snapshot-" + unique_suffix());
        std::filesystem::create_directories(root_);
    }

    ~TemporaryTree() {
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }

    TemporaryTree(const TemporaryTree&) = delete;
    TemporaryTree& operator=(const TemporaryTree&) = delete;

    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

    void write(std::string_view relative_path, std::string_view contents) const {
        const auto path = root_ / std::filesystem::path(std::string(relative_path));
        std::filesystem::create_directories(path.parent_path());
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        REQUIRE(output.good());
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        REQUIRE(output.good());
    }

private:
    std::filesystem::path root_;
};

class TemporaryManifest final {
public:
    TemporaryManifest() : path_(std::filesystem::temp_directory_path() / ("nudglet-snapshot-" + unique_suffix())) {}
    ~TemporaryManifest() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }
    TemporaryManifest(const TemporaryManifest&) = delete;
    TemporaryManifest& operator=(const TemporaryManifest&) = delete;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

template <typename T> T value_of(const nudglet::OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

template <typename T> nudglet::OperationError error_of(const nudglet::OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    return std::get<nudglet::OperationError>(result);
}

[[nodiscard]] const FolderSnapshotChange& change_for(const FolderSnapshotComparisonReport& report,
                                                      std::string_view path) {
    const auto found = std::find_if(report.changes.begin(), report.changes.end(),
                                    [path](const auto& change) { return change.relative_path == path; });
    REQUIRE(found != report.changes.end());
    return *found;
}

} // namespace

TEST_CASE("Folder Snapshot creates sorted reproducible inventories with optional streaming checksums") {
    TemporaryTree tree;
    tree.write("z/last.txt", "last");
    tree.write("a/first.txt", "same content");
    tree.write("a/copy.txt", "same content");
    FolderSnapshotOptions options;
    options.include_sha256 = true;

    const auto snapshot = value_of(create_folder_snapshot(tree.root(), options));
    REQUIRE(snapshot.schema_version == 1U);
    REQUIRE(snapshot.entries.size() == 5U);
    REQUIRE(snapshot.directories_seen == 2U);
    REQUIRE(snapshot.regular_files_seen == 3U);
    REQUIRE(snapshot.checksum_bytes_read == 28U);
    REQUIRE(std::is_sorted(snapshot.entries.begin(), snapshot.entries.end(), [](const auto& left, const auto& right) {
        return left.relative_path < right.relative_path;
    }));
    for (const auto& entry : snapshot.entries) {
        REQUIRE_FALSE(entry.relative_path.empty());
        if (entry.type == FolderSnapshotEntryType::regular_file) {
            REQUIRE(entry.size_bytes.has_value());
            REQUIRE(entry.modified_time_unix_ns.has_value());
            REQUIRE(entry.sha256.has_value());
            REQUIRE(entry.sha256->size() == 64U);
        }
    }

    const auto first_manifest = value_of(serialize_folder_snapshot_manifest(snapshot));
    const auto second_manifest = value_of(serialize_folder_snapshot_manifest(snapshot));
    REQUIRE(first_manifest == second_manifest);
}

TEST_CASE("Folder Snapshot comparison reports additions, removals and metadata changes") {
    TemporaryTree tree;
    tree.write("keep.txt", "before");
    tree.write("remove.txt", "gone");
    FolderSnapshotOptions options;
    options.include_sha256 = true;
    const auto before = value_of(create_folder_snapshot(tree.root(), options));

    tree.write("keep.txt", "content changed");
    tree.write("added.txt", "new");
    std::filesystem::remove(tree.root() / "remove.txt");
    const auto after = value_of(create_folder_snapshot(tree.root(), options));

    const auto comparison = value_of(compare_folder_snapshots(before, after));
    REQUIRE(comparison.added_count == 1U);
    REQUIRE(comparison.removed_count == 1U);
    REQUIRE(comparison.changed_count == 1U);
    REQUIRE(change_for(comparison, "added.txt").kind == FolderSnapshotChangeKind::added);
    REQUIRE(change_for(comparison, "remove.txt").kind == FolderSnapshotChangeKind::removed);
    const auto& changed = change_for(comparison, "keep.txt");
    REQUIRE(changed.kind == FolderSnapshotChangeKind::changed);
    REQUIRE(std::find(changed.changed_fields.begin(), changed.changed_fields.end(),
                      FolderSnapshotChangedField::size) != changed.changed_fields.end());
    REQUIRE(std::find(changed.changed_fields.begin(), changed.changed_fields.end(),
                      FolderSnapshotChangedField::checksum) != changed.changed_fields.end());
}

TEST_CASE("Folder Snapshot manifests round-trip, refuse replacement and detect tampering") {
    TemporaryTree tree;
    tree.write("file.txt", "manifest payload");
    FolderSnapshotOptions options;
    options.include_sha256 = true;
    const auto snapshot = value_of(create_folder_snapshot(tree.root(), options));
    TemporaryManifest manifest;

    const auto written = value_of(write_folder_snapshot_manifest(snapshot, manifest.path()));
    REQUIRE(written.bytes_written > 0U);
    REQUIRE(written.sha256.size() == 64U);
    REQUIRE(error_of(write_folder_snapshot_manifest(snapshot, manifest.path())).code ==
            nudglet::OperationErrorCode::invalid_input);
    REQUIRE(error_of(write_folder_snapshot_manifest(snapshot, tree.root() / "inside.json")).code ==
            nudglet::OperationErrorCode::invalid_input);

    const auto loaded = value_of(load_folder_snapshot_manifest(manifest.path()));
    const auto round_trip_comparison = value_of(compare_folder_snapshots(snapshot, loaded));
    REQUIRE(round_trip_comparison.changes.empty());

    const auto original = [&] {
        std::ifstream input(manifest.path(), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }();
    auto tampered = original;
    const auto payload = tampered.find("manifest payload");
    REQUIRE(payload == std::string::npos);
    const auto digest_marker = tampered.find("sha256");
    REQUIRE(digest_marker != std::string::npos);
    const auto digest_value = tampered.find(':', digest_marker);
    REQUIRE(digest_value != std::string::npos);
    const auto hex_value = tampered.find_first_of("0123456789abcdef", digest_value);
    REQUIRE(hex_value != std::string::npos);
    tampered[hex_value] = tampered[hex_value] == '0' ? '1' : '0';
    {
        std::ofstream output(manifest.path(), std::ios::binary | std::ios::trunc);
        REQUIRE(output.good());
        output.write(tampered.data(), static_cast<std::streamsize>(tampered.size()));
        REQUIRE(output.good());
    }
    REQUIRE(error_of(load_folder_snapshot_manifest(manifest.path())).code ==
            nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("Folder Snapshot enforces entry, checksum, result and cancellation limits") {
    TemporaryTree tree;
    tree.write("nested/file-a", "same");
    tree.write("nested/file-b", "same");
    FolderSnapshotOptions entry_limited;
    entry_limited.maximum_entries = 1U;
    REQUIRE(error_of(create_folder_snapshot(tree.root(), entry_limited)).code ==
            nudglet::OperationErrorCode::invalid_input);

    FolderSnapshotOptions depth_limited;
    depth_limited.maximum_depth = 1U;
    REQUIRE(error_of(create_folder_snapshot(tree.root(), depth_limited)).code ==
            nudglet::OperationErrorCode::invalid_input);

    FolderSnapshotOptions checksum_limited;
    checksum_limited.include_sha256 = true;
    checksum_limited.maximum_checksum_bytes = 2U;
    REQUIRE(error_of(create_folder_snapshot(tree.root(), checksum_limited)).code ==
            nudglet::OperationErrorCode::invalid_input);

    FolderSnapshotOptions result_limited;
    result_limited.maximum_result_bytes = 512U;
    REQUIRE(error_of(create_folder_snapshot(tree.root(), result_limited)).code ==
            nudglet::OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    REQUIRE(error_of(create_folder_snapshot(tree.root(), {}, cancellation.get_token())).code ==
            nudglet::OperationErrorCode::cancelled);
}

#ifndef _WIN32
TEST_CASE("Folder Snapshot records symbolic links without following them") {
    TemporaryTree tree;
    TemporaryTree outside_tree;
    tree.write("inside.txt", "inside");
    outside_tree.write("payload.txt", "outside target");
    const auto outside = outside_tree.root() / "payload.txt";
    std::filesystem::create_symlink(outside, tree.root() / "linked.txt");

    FolderSnapshotOptions options;
    options.include_sha256 = true;
    const auto snapshot = value_of(create_folder_snapshot(tree.root(), options));
    REQUIRE(snapshot.symbolic_links_seen == 1U);
    REQUIRE(snapshot.regular_files_seen == 1U);
    REQUIRE(snapshot.checksum_bytes_read == 6U);
    const auto found = std::find_if(snapshot.entries.begin(), snapshot.entries.end(), [](const auto& entry) {
        return entry.relative_path == "linked.txt";
    });
    REQUIRE(found != snapshot.entries.end());
    REQUIRE(found->type == FolderSnapshotEntryType::symbolic_link);
    REQUIRE_FALSE(found->size_bytes.has_value());
    REQUIRE_FALSE(found->modified_time_unix_ns.has_value());
}
#endif

