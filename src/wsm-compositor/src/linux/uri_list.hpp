#pragma once
// The text/uri-list both desktops hand over when files are dropped on a window.
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace wsm::compositor::host {

inline constexpr size_t kMaxDroppedFiles = 64;        // as on Windows
inline constexpr size_t kMaxUriList = 1u << 20;

// The local files in it; anything else (web links, files of another machine) is left out.
inline std::vector<std::filesystem::path> files_of_uri_list(const std::string& list) {
    std::vector<std::filesystem::path> files;
    char name[256]{};
    if (gethostname(name, sizeof(name) - 1) != 0) name[0] = 0;
    for (size_t at = 0; at < list.size() && files.size() < kMaxDroppedFiles;) {
        size_t end = list.find_first_of("\r\n", at);
        if (end == std::string::npos) end = list.size();
        std::string_view line(list.data() + at, end - at);
        at = end + 1;
        if (line.rfind("file:", 0) != 0) continue;
        line.remove_prefix(5);
        if (line.rfind("//", 0) == 0) {   // file://host/path: an empty host is this one
            line.remove_prefix(2);
            const size_t slash = line.find('/');
            if (slash == std::string_view::npos) continue;
            const std::string_view host = line.substr(0, slash);
            if (!host.empty() && host != "localhost" && host != name) continue;
            line.remove_prefix(slash);
        }
        if (line.empty() || line[0] != '/') continue;
        std::string path;
        for (size_t i = 0; i < line.size(); ++i) {
            auto hex = [](char c) {
                return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            };
            if (line[i] == '%' && i + 2 < line.size() && hex(line[i + 1]) >= 0 && hex(line[i + 2]) >= 0) {
                path += static_cast<char>(hex(line[i + 1]) * 16 + hex(line[i + 2]));
                i += 2;
            } else {
                path += line[i];
            }
        }
        if (path.find('\0') == std::string::npos) files.emplace_back(path);
    }
    return files;
}

} // namespace wsm::compositor::host
