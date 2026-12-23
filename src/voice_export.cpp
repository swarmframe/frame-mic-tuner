#include "voice_export.h"

#include "voice_check.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace {

namespace fs = std::filesystem;
constexpr size_t kMaxExports = 20;
constexpr char kStagingName[] = ".export.tmp";

struct ScopedFd {
    int fd;
    ~ScopedFd() { if (fd >= 0) ::close(fd); }
};

std::string deviceLabel(const std::string& name) {
    std::string label;
    bool separator = false;
    for (char c : name) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            if (separator && !label.empty()) label += '-';
            label += c;
            if (label.size() >= 28) break;
            separator = false;
        } else {
            separator = true;
        }
    }
    return label.empty() ? "device" : label;
}

std::string exportStem(const VoiceClip& clip) {
    char stamp[32];
    std::tm utc {};
    if (!gmtime_r(&clip.recordedAt, &utc) || !std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc))
        throw std::runtime_error("Invalid recording timestamp");

    const auto output = !clip.outputKnown ? "unknown" : clip.outputSpeaker ? "frame-speaker" : deviceLabel(clip.outputName);
    const auto mic = !clip.inputKnown ? "unknown" : clip.externalMic ? deviceLabel(clip.micName) : "frame-mic";
    const char* noise = clip.externalMic ? "bypass" : clip.noiseKnown ? noiseModeName(clip.noiseMode) : "unknown";
    std::string name = std::string("voice-") + stamp + "_ns-" + noise;
    if (!clip.externalMic && !clip.noiseKnown && clip.selectedNoiseMode)
        name += std::string("_ns-setting-") + noiseModeName(*clip.selectedNoiseMode);
    name += "_test-" + std::to_string(clip.number);
    if (clip.quickMode) name += "_simple";
    name += clip.externalMic ? "_ec-bypass_agc-bypass" :
            !clip.echoKnown ? "_ec-unknown_agc-unknown" :
            !clip.echo ? "_ec-off_agc-na" : clip.gain ? "_ec-on_agc-on" : "_ec-on_agc-off";
    name += "_mic-" + mic + "_out-" + output;
    if (clip.noiseKnown && clip.noiseMode == NoiseMode::Valve && clip.nsParamsKnown) {
        name += "_vad-" + std::to_string(std::lround(clip.nsVad)) + "pct";
        name += "_grace-" + std::to_string(std::lround(clip.nsGrace)) + "ms";
    }
    if (clip.noiseKnown && isFft(clip.noiseMode) && clip.steadyDbKnown)
        name += "_strength-" + std::to_string(std::lround(clip.steadyDb)) + "db";
    return name;
}

[[noreturn]] void exportError(const char* operation, int code = errno) {
    throw std::system_error(code, std::generic_category(), operation);
}

void writeAll(int fd, const unsigned char* bytes, size_t length) {
    while (length > 0) {
        const ssize_t written = ::write(fd, bytes, length);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) exportError("Write WAV", written == 0 ? EIO : errno);
        bytes += written;
        length -= static_cast<size_t>(written);
    }
}

void appendLe(unsigned char*& bytes, uint32_t value, int count) {
    for (int i = 0; i < count; ++i) {
        *bytes++ = static_cast<unsigned char>(value);
        value >>= 8;
    }
}

void writeWav(int fd, const VoiceClip& clip) {
    const uint32_t dataBytes = static_cast<uint32_t>(clip.samples.size() * sizeof(int16_t));
    constexpr size_t kChunkBytes = 8192;
    std::array<unsigned char, kChunkBytes> bytes;
    auto* cursor = bytes.data();
    const auto tag = [&](const char (&name)[5]) {
        std::memcpy(cursor, name, 4);
        cursor += 4;
    };
    tag("RIFF");
    appendLe(cursor, 36 + dataBytes, 4);
    tag("WAVE");
    tag("fmt ");
    appendLe(cursor, 16, 4);             // PCM format chunk size
    appendLe(cursor, 1, 2);              // PCM
    appendLe(cursor, 1, 2);              // Mono
    appendLe(cursor, kVoiceRate, 4);
    appendLe(cursor, kVoiceRate * 2, 4); // Byte rate
    appendLe(cursor, 2, 2);              // Block alignment
    appendLe(cursor, 16, 2);             // Bits per sample
    tag("data");
    appendLe(cursor, dataBytes, 4);
    writeAll(fd, bytes.data(), cursor - bytes.data());

    constexpr size_t kSamplesPerChunk = kChunkBytes / sizeof(int16_t);
    for (size_t first = 0; first < clip.samples.size();) {
        const size_t count = std::min(kSamplesPerChunk, clip.samples.size() - first);
        cursor = bytes.data();
        for (size_t i = first; i < first + count; ++i)
            appendLe(cursor, static_cast<uint16_t>(clip.samples[i]), 2);
        writeAll(fd, bytes.data(), cursor - bytes.data());
        first += count;
    }
}

void rotateExports(const fs::path& directory) {
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    for (const auto& entry : fs::directory_iterator(directory)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("voice-", 0) == 0 && entry.path().extension() == ".wav" &&
            fs::is_regular_file(entry.symlink_status()))
            files.emplace_back(entry.last_write_time(), entry.path());
    }
    std::sort(files.begin(), files.end());
    // Make room before publishing so an interrupted export cannot exceed the limit.
    for (size_t i = 0; i + kMaxExports <= files.size(); ++i) fs::remove(files[i].second);
}

} // namespace

std::filesystem::path exportVoiceWav(const VoiceClip& clip) {
    if (clip.samples.empty() || clip.samples.size() > kVoiceMaxSec * kVoiceRate)
        throw std::runtime_error("Invalid recording length");
    const char* home = std::getenv("HOME");
    if (home == nullptr || home[0] != '/') throw std::runtime_error("HOME is unavailable");

    // The uninstaller always removes this default data directory, including
    // when invoked from a session with different XDG paths.
    const auto directory = fs::path(home) / ".local/share/frame-mic-tuner/recordings";
    fs::create_directories(directory.parent_path());
    if (!fs::is_directory(fs::symlink_status(directory.parent_path())))
        throw std::runtime_error("The app data directory is not a directory");
    if (::mkdir(directory.c_str(), 0700) < 0 && errno != EEXIST) exportError("Create recordings directory");
    const ScopedFd dir {::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (dir.fd < 0 || ::flock(dir.fd, LOCK_EX) < 0) exportError("Lock recordings directory");
    if (::unlinkat(dir.fd, kStagingName, 0) < 0 && errno != ENOENT) exportError("Clear interrupted WAV export");

    const std::string stem = exportStem(clip);
    std::string filename = stem + ".wav";
    struct stat existing {};
    for (size_t copy = 2; ::fstatat(dir.fd, filename.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0; ++copy)
        filename = stem + "_copy-" + std::to_string(copy) + ".wav";
    if (errno != ENOENT) exportError("Choose WAV filename");

    auto path = directory / filename;
    const int fd = ::openat(dir.fd, kStagingName, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) exportError("Create WAV");
    try {
        const ScopedFd staging {fd};
        writeWav(staging.fd, clip);
        int status;
        do {
            status = ::fsync(staging.fd);
        } while (status < 0 && errno == EINTR);
        if (status < 0) exportError("Flush WAV");
        rotateExports(directory);
        if (::renameat(dir.fd, kStagingName, dir.fd, filename.c_str()) < 0) exportError("Publish WAV");
    } catch (...) {
        ::unlinkat(dir.fd, kStagingName, 0);
        throw;
    }
    return path;
}
