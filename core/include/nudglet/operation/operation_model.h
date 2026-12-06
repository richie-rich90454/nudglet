// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/capabilities/capability_registry.h"
#include "nudglet/operation/operation_result.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace nudglet {

struct InputArtifact {
    std::string name;
    std::variant<std::filesystem::path, std::string> source;
    std::string media_type;
    std::uintmax_t size_bytes{};
};

struct OutputArtifact {
    std::filesystem::path path;
    std::string media_type;
    std::uintmax_t size_bytes{};
    bool verified{};
};

struct OperationRequest {
    std::string capability_id;
    std::vector<InputArtifact> inputs;
    std::map<std::string, std::string, std::less<>> options;
};

struct OperationPlan {
    std::string summary;
    std::vector<OperationError> validation_errors;
    std::vector<capabilities::PermissionRequirement> required_permissions;
    std::vector<capabilities::DependencyDescriptor> dependencies;
    bool preview_available{};
    capabilities::Reversibility reversibility{capabilities::Reversibility::unknown};
};

class ProgressReporter {
  public:
    virtual ~ProgressReporter() = default;
    virtual void report(double fraction_complete, std::string_view message) = 0;
};

using CancellationToken = std::stop_token;

struct OperationContext {
    CancellationToken cancellation;
    ProgressReporter* progress{}; // Non-owning; the caller keeps it alive during the operation.
};

using PreviewProvider =
    std::function<OperationResult<OutputArtifact>(const OperationRequest&, const OperationContext&)>;

} // namespace nudglet
