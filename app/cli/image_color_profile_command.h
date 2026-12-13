// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace CLI { class App; }

void register_image_color_profile_command(CLI::App* image_app, int& operation_exit_code);
