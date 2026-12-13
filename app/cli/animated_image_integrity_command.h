// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace CLI { class App; }

void register_animated_image_integrity_command(CLI::App* image_command, int& operation_exit_code);
