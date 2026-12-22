#pragma once
// Restore points: reims-ctl's snapshots of the macOS runtime (`reims-ctl snapshot`), by name.
#include <cctype>
#include <sstream>
#include <string>
#include <vector>

namespace wsm::runtime {

struct RestorePoint {
    std::string name, taken, size;   // "2026-12-22 14:05:00"; "1.2 GB", as reims-ctl says it
};

// A name goes to reims-ctl as one argument: nothing that reads as an option or that a command line
// could end at. reims-ctl itself takes 1 to 64 characters, none of them a control character.
inline bool valid_restore_point_name(const std::string& name) {
    size_t chars = 0;
    for (const unsigned char c : name) {
        if (c < 0x20 || c == 0x7f || c == '"' || c == '\\') return false;
        chars += (c & 0xC0) != 0x80;   // UTF-8: a character's later bytes don't count
    }
    return chars >= 1 && chars <= 64 && name.front() != '-' && name.front() != ' ' && name.back() != ' ';
}

// What `reims-ctl snapshot list` prints: columns two spaces apart, the name padded, and a name can
// hold spaces itself. So each line is read from its end, by the shape of the time.
inline std::vector<RestorePoint> parse_restore_points(const std::string& output) {
    std::vector<RestorePoint> out;
    std::istringstream in(output);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string shape = "  dddd-dd-dd dd:dd:dd  ";
        for (size_t at = line.size() < shape.size() ? std::string::npos : line.size() - shape.size(); at != std::string::npos && at > 0; --at) {
            bool fits = true;
            for (size_t i = 0; fits && i < shape.size(); ++i)
                fits = shape[i] == 'd' ? std::isdigit(static_cast<unsigned char>(line[at + i])) != 0 : line[at + i] == shape[i];
            if (!fits) continue;
            RestorePoint p{line.substr(0, at), line.substr(at + 2, 19), line.substr(at + shape.size())};
            p.name.erase(p.name.find_last_not_of(' ') + 1);
            if (!p.name.empty()) out.push_back(std::move(p));
            break;
        }
    }
    return out;
}

} // namespace wsm::runtime
