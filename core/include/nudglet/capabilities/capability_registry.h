// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace nudglet::capabilities {

enum class CapabilityCategory {
    screen_and_visual,
    pdf_and_documents,
    image_integrity,
    text_and_writing,
    structured_data,
    project_diagnostics,
    links_and_network,
    files_and_archives,
    media,
    collaboration_and_workflows
};

enum class ImplementationState { not_started, in_progress, complete };
enum class PlatformSupport { windows, macos, linux };
enum class PermissionRequirement { read_local_files, write_local_files, screen_capture, network_access };
enum class Reversibility { unknown, read_only, reversible, irreversible };

struct DependencyDescriptor {
    std::string_view identifier;
    bool optional;
};

struct CapabilityDescriptor {
    std::string_view identifier;
    std::string_view name;
    CapabilityCategory category;
    std::string_view description;
    // Searchable aliases in addition to the capability's name and description.
    std::string_view search_keywords;
    std::span<const std::string_view> supported_input_formats;
    std::span<const std::string_view> supported_output_formats;
    // Empty until support for a platform has been verified for this capability.
    std::span<const PlatformSupport> supported_platforms;
    std::span<const PermissionRequirement> required_permissions;
    std::span<const DependencyDescriptor> optional_dependencies;
    bool supports_batch;
    bool supports_preview;
    bool supports_cancellation;
    Reversibility reversibility;
    std::string_view documentation_reference;
    ImplementationState implementation_state;
    // False means some metadata is undeclared; empty fields must not be read as "unsupported".
    bool metadata_complete;
};

struct Capability {
    CapabilityDescriptor descriptor;
};

[[nodiscard]] std::span<const Capability> all_capabilities() noexcept;
[[nodiscard]] const Capability* find_capability(std::string_view identifier) noexcept;
[[nodiscard]] std::vector<const Capability*> search_capabilities(std::string_view query);

[[nodiscard]] std::string_view to_string(CapabilityCategory category) noexcept;
[[nodiscard]] std::string_view to_string(ImplementationState state) noexcept;
[[nodiscard]] std::string_view to_string(PlatformSupport platform) noexcept;
[[nodiscard]] std::string_view to_string(PermissionRequirement permission) noexcept;
[[nodiscard]] std::string_view to_string(Reversibility reversibility) noexcept;

} // namespace nudglet::capabilities
