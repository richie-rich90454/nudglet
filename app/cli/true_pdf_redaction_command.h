// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace CLI { class App; }

void register_true_pdf_redaction_command(CLI::App* pdf_command, int& operation_exit_code);
