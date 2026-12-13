// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace CLI { class App; }

void register_audio_video_sync_event_match_cli_command(CLI::App* media_app,
                                                        int& operation_exit_code);
