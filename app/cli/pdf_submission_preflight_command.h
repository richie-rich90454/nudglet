// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace CLI { class App; }

void register_pdf_submission_preflight_command(CLI::App* pdf_command, int& operation_exit_code);
