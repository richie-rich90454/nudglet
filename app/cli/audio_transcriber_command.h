// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace CLI { class App; }

void register_audio_transcriber_commands(CLI::App* app, int& operation_exit_code);
