#pragma once

#include <filesystem>

struct VoiceClip;

/** Save a WAV under the app data directory and rotate older exports. Throws on failure. */
std::filesystem::path exportVoiceWav(const VoiceClip& clip);
