#pragma once
// Path text for both hosts. WSM's sources spell runtime paths with '\\' ("\\runtime\\config");
// np() turns such a literal into the host's own form and is the identity on Windows, so the
// Windows paths stay byte for byte what they were.
#include <string>

namespace wsm::platform {

#ifdef _WIN32
inline constexpr char kPathSep = '\\';
inline constexpr const char* kExeSuffix = ".exe";
inline constexpr const char* kNullDevice = "NUL";
#else
inline constexpr char kPathSep = '/';
inline constexpr const char* kExeSuffix = "";
inline constexpr const char* kNullDevice = "/dev/null";
#endif

// "native path": for WSM's own literals only, never for a path the user or macOS gave (a
// backslash is an ordinary character in a POSIX file name).
inline std::string np(std::string literal) {
#ifndef _WIN32
    for (char& c : literal)
        if (c == '\\') c = '/';
#endif
    return literal;
}

} // namespace wsm::platform
