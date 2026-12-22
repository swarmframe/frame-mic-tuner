#pragma once

#include <syslog.h>

#include <cstdarg>
#include <cstdio>
#include <string_view>

// Set before starting the overlay's worker. Steam can launch the overlay
// outside its systemd unit, so send these events to the journal in either case.
inline bool overlayDiagnostics = false;

inline void diagnosticLog(int priority, const char* format, ...) __attribute__((format(printf, 2, 3)));

inline void diagnosticLog(int priority, const char* format, ...) {
    char message[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    for (char* c = message; *c != '\0'; ++c) {
        if (static_cast<unsigned char>(*c) < 32 || *c == 127) *c = ' ';
    }
    const char* level = priority == LOG_WARNING ? "warning" : "notice";
    if (overlayDiagnostics) {
        syslog(priority, "frame-mic-diag level=%s %s", level, message);
    } else {
        std::fprintf(stderr, "frame-mic-diag level=%s %s\n", level, message);
    }
}

// Keep one event per observed transition, including recovery from an outage.
class DiagnosticState {
public:
    bool changed(std::string_view status) {
        if (status_ == status) return false;
        status_ = status;
        return true;
    }

private:
    std::string_view status_;  // Callers pass string literals.
};
