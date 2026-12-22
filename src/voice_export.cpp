#include "voice_export.h"

#include "voice_check.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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
    std::string name = std::string("voice-") + stamp + "_mic-" + mic + "_out-" + output;
    if (clip.externalMic) return name + "_ec-bypass_agc-bypass_ns-bypass";

    name += !clip.echoKnown ? "_ec-unknown_agc-unknown"
                           : !clip.echo ? "_ec-off_agc-na" : clip.gain ? "_ec-on_agc-on" : "_ec-on_agc-off";
    name += std::string("_ns-") + (clip.noiseKnown ? noiseModeName(clip.noiseMode) : "unknown");
    if (clip.noiseKnown && clip.noiseMode == NoiseMode::Valve && clip.nsParamsKnown) {
        name += "_vad-" + std::to_string(std::lround(clip.nsVad)) + "pct";
        name += "_grace-" + std::to_string(std::lround(clip.nsGrace)) + "ms";
    }
    if (clip.noiseKnown && isFft(clip.noiseMode) && clip.steadyDbKnown)
        name += "_strength-" + std::to_string(std::lround(clip.steadyDb)) + "db";
    return name;
}

void appendLe(std::vector<unsigned char>& bytes, uint32_t value, int count) {
    for (int i = 0; i < count; ++i) {
        bytes.push_back(static_cast<unsigned char>(value));
        value >>= 8;
    }
}

std::vector<unsigned char> encodeWav(const VoiceClip& clip) {
    const uint32_t dataBytes = clip.samples.size() * sizeof(int16_t);
    std::vector<unsigned char> bytes;
    bytes.reserve(44 + dataBytes);
    bytes.insert(bytes.end(), {'R', 'I', 'F', 'F'});
    appendLe(bytes, 36 + dataBytes, 4);
    bytes.insert(bytes.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    appendLe(bytes, 16, 4);             // PCM format chunk size
    appendLe(bytes, 1, 2);              // PCM
    appendLe(bytes, 1, 2);              // Mono
    appendLe(bytes, kVoiceRate, 4);
    appendLe(bytes, kVoiceRate * 2, 4); // Byte rate
    appendLe(bytes, 2, 2);              // Block alignment
    appendLe(bytes, 16, 2);             // Bits per sample
    bytes.insert(bytes.end(), {'d', 'a', 't', 'a'});
    appendLe(bytes, dataBytes, 4);
    for (int16_t sample : clip.samples) appendLe(bytes, static_cast<uint16_t>(sample), 2);
    return bytes;
}

[[noreturn]] void exportError(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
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

    const auto bytes = encodeWav(clip);
    const int fd = ::openat(dir.fd, kStagingName, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) exportError("Create WAV");
    try {
        const ScopedFd staging {fd};
        size_t offset = 0;
        while (offset < bytes.size()) {
            const ssize_t n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) exportError("Write WAV");
            offset += static_cast<size_t>(n);
        }
        if (::fsync(fd) < 0) exportError("Flush WAV");
        rotateExports(directory);
        if (::renameat(dir.fd, kStagingName, dir.fd, filename.c_str()) < 0) exportError("Publish WAV");
    } catch (...) {
        ::unlinkat(dir.fd, kStagingName, 0);
        throw;
    }
    return directory / filename;
}
