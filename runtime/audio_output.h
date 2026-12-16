// Names survive a restart. SDL device IDs are valid only for the current connection.
#pragma once

enum { AUDIO_OUTPUT_MAX = 32, AUDIO_OUTPUT_NAME = 256 };
int audio_output_names(char names[][AUDIO_OUTPUT_NAME]);
// Shared by the SDK override, the audio device service and every renderer.
int audio_output_channels(void);
