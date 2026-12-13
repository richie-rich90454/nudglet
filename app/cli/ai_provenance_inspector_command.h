// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace CLI { class App; }

void register_ai_provenance_inspector_command(CLI::App* image_app, int& operation_exit_code);
