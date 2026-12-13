// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace CLI { class App; }

void register_image_format_compatibility_command(CLI::App* image_app, int& operation_exit_code);
