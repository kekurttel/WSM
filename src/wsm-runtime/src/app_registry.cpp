#include "wsm/paths.hpp"
#include "wsm/app_registry.hpp"
#ifdef _WIN32
#include <windows.h>
#else
#include "wsm/shell_integration.hpp"
#endif

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace wsm::runtime {

namespace {

uint32_t bswap32(uint32_t v) noexcept {
    return ((v & 0x000000FFu) << 24) |
           ((v & 0x0000FF00u) << 8)  |
           ((v & 0x00FF0000u) >> 8)  |
           ((v & 0xFF000000u) >> 24);
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

// Lightweight XML Info.plist <key>K</key><string>V</string> extractor
std::string extract_plist_string(const std::string& xml, const std::string& key) {
    std::string needle = "<key>" + key + "</key>";
    auto pos = xml.find(needle);
    if (pos == std::string::npos) return {};
    auto s_open = xml.find("<string>", pos + needle.size());
    if (s_open == std::string::npos) return {};
    auto s_close = xml.find("</string>", s_open + 8);
    if (s_close == std::string::npos) return {};
    return xml.substr(s_open + 8, s_close - (s_open + 8));
}

} // namespace

BinaryArch inspect_macho_architecture(const std::string& file_path) {
    std::ifstream f(file_path, std::ios::binary);
    if (!f) return BinaryArch::Unknown;

    uint32_t magic = 0;
    f.read(reinterpret_cast<char*>(&magic), sizeof(magic));
    if (!f) return BinaryArch::Unknown;

    constexpr uint32_t CPU_TYPE_X86_64 = 0x01000007u;
    constexpr uint32_t CPU_TYPE_ARM64  = 0x0100000Cu;

    // MH_MAGIC_64 (little-endian on x86_64/arm64)
    if (magic == 0xFEEDFACFu) {
        uint32_t cputype = 0;
        f.read(reinterpret_cast<char*>(&cputype), sizeof(cputype));
        if (cputype == CPU_TYPE_X86_64) return BinaryArch::X86_64;
        if (cputype == CPU_TYPE_ARM64)  return BinaryArch::Arm64;
        return BinaryArch::Unknown;
    }

    // FAT_MAGIC / FAT_CIGAM (Universal binary)
    if (magic == 0xCAFEBABEu || magic == 0xBEBAFECA) {
        bool swap = (magic == 0xBEBAFECA);
        uint32_t nfat = 0;
        f.read(reinterpret_cast<char*>(&nfat), sizeof(nfat));
        if (swap) nfat = bswap32(nfat);
        if (nfat > 16) return BinaryArch::Unknown;

        bool has_x64 = false;
        bool has_arm64 = false;
        for (uint32_t i = 0; i < nfat; ++i) {
            uint32_t arch_hdr[5] = {};
            f.read(reinterpret_cast<char*>(arch_hdr), sizeof(arch_hdr));
            if (!f) break;
            uint32_t cputype = swap ? bswap32(arch_hdr[0]) : arch_hdr[0];
            if (cputype == CPU_TYPE_X86_64) has_x64 = true;
            if (cputype == CPU_TYPE_ARM64)  has_arm64 = true;
        }
        if (has_x64 && has_arm64) return BinaryArch::Universal;
        if (has_x64) return BinaryArch::X86_64;
        if (has_arm64) return BinaryArch::Arm64;
    }
    return BinaryArch::Unknown;
}

std::string arch_to_string(BinaryArch a) {
    switch (a) {
        case BinaryArch::X86_64:    return "x86_64";
        case BinaryArch::Arm64:     return "arm64";
        case BinaryArch::Universal: return "universal (x86_64+arm64)";
        default:                    return "unknown";
    }
}

bool inspect_macos_app(const std::string& path, AppBundleInfo& out, std::string& err) {
    namespace fs = std::filesystem;
    if (!fs::exists(path)) {
        err = "Path does not exist: " + path;
        return false;
    }

    out = AppBundleInfo{};
    out.bundle_path = fs::weakly_canonical(path).string();

    if (fs::is_directory(path)) {
        fs::path plist = fs::path(path) / "Contents" / "Info.plist";
        if (!fs::exists(plist)) {
            err = "Not a valid .app bundle (missing Contents/Info.plist)";
            return false;
        }
        std::ifstream pf(plist, std::ios::binary);
        std::ostringstream ss;
        ss << pf.rdbuf();
        std::string xml = ss.str();

        out.id = extract_plist_string(xml, "CFBundleIdentifier");
        out.name = extract_plist_string(xml, "CFBundleDisplayName");
        if (out.name.empty()) out.name = extract_plist_string(xml, "CFBundleName");
        if (out.name.empty()) out.name = fs::path(path).stem().string();
        if (out.id.empty()) out.id = "local.wsm." + out.name;

        out.version = extract_plist_string(xml, "CFBundleShortVersionString");
        out.min_macos = extract_plist_string(xml, "LSMinimumSystemVersion");

        std::string exec_name = extract_plist_string(xml, "CFBundleExecutable");
        if (!exec_name.empty()) {
            fs::path exec_p = fs::path(path) / "Contents" / "MacOS" / exec_name;
            out.executable_path = exec_p.string();
            out.arch = inspect_macho_architecture(out.executable_path);
        }

        // Fallback for binary Info.plist (bplist00, used by Safari & Apple system apps):
        // scan Contents/MacOS/* directly for the primary Mach-O executable and Contents/Resources/*.icns for icon
        if (out.executable_path.empty() || out.arch == BinaryArch::Unknown) {
            std::error_code ec;
            fs::path macos_dir = fs::path(path) / "Contents" / "MacOS";
            if (fs::is_directory(macos_dir, ec)) {
                for (const auto& entry : fs::directory_iterator(macos_dir, ec)) {
                    if (!entry.is_regular_file(ec)) continue;
                    BinaryArch a = inspect_macho_architecture(entry.path().string());
                    if (a != BinaryArch::Unknown) {
                        out.executable_path = entry.path().string();
                        out.arch = a;
                        break;
                    }
                }
            }
        }

        std::string icon_name = extract_plist_string(xml, "CFBundleIconFile");
        if (!icon_name.empty()) {
            if (icon_name.find('.') == std::string::npos) icon_name += ".icns";
            fs::path icon_p = fs::path(path) / "Contents" / "Resources" / icon_name;
            if (fs::exists(icon_p)) out.icon_path = icon_p.string();
        }
        if (out.icon_path.empty()) {
            std::error_code ec;
            fs::path res_dir = fs::path(path) / "Contents" / "Resources";
            if (fs::is_directory(res_dir, ec)) {
                for (const auto& entry : fs::directory_iterator(res_dir, ec)) {
                    if (entry.is_regular_file(ec) && entry.path().extension() == ".icns") {
                        out.icon_path = entry.path().string();
                        break;
                    }
                }
            }
        }
    } else {
        out.name = fs::path(path).filename().string();
        out.id = "local.macho." + out.name;
        out.executable_path = out.bundle_path;
        out.arch = inspect_macho_architecture(out.executable_path);
        if (out.arch == BinaryArch::Unknown) {
            err = "File is not a recognized Mach-O executable or .app bundle.";
            return false;
        }
    }

    out.requires_arm64_translation = (out.arch == BinaryArch::Arm64);
    return true;
}

AppRegistry::AppRegistry(std::string storage_file) : storage_file_(std::move(storage_file)) {}

bool AppRegistry::load() {
    apps_.clear();
    std::ifstream f(storage_file_);
    if (!f) return true;
    // Simple line-oriented reload for our structured JSON entries
    std::string line;
    AppBundleInfo cur{};
    bool in_obj = false;
    auto extract_val = [](const std::string& l) -> std::string {
        auto colon = l.find(':');
        if (colon == std::string::npos) return {};
        auto q1 = l.find('"', colon + 1);
        if (q1 == std::string::npos) return {};
        std::string value;
        for (size_t i = q1 + 1; i < l.size(); ++i) {
            char c = l[i];
            if (c == '"') return value;
            if (c == '\\' && i + 1 < l.size()) {
                c = l[++i];
                if (c == 'n') c = '\n';
                else if (c == 'r') c = '\r';
                else if (c == 't') c = '\t';
            }
            value += c;
        }
        return {};
    };
    while (std::getline(f, line)) {
        const auto start = line.find_first_not_of(" \t\r\n");
        if (start != std::string::npos && line[start] == '{') { cur = AppBundleInfo{}; in_obj = true; }
        else if (start != std::string::npos && line[start] == '}' && in_obj) {
            if (!cur.id.empty()) apps_.push_back(cur);
            in_obj = false;
        } else if (in_obj) {
            if (line.find("\"id\"") != std::string::npos) cur.id = extract_val(line);
            else if (line.find("\"name\"") != std::string::npos) cur.name = extract_val(line);
            else if (line.find("\"version\"") != std::string::npos) cur.version = extract_val(line);
            else if (line.find("\"min_macos\"") != std::string::npos) cur.min_macos = extract_val(line);
            else if (line.find("\"bundle_path\"") != std::string::npos) cur.bundle_path = extract_val(line);
            else if (line.find("\"executable_path\"") != std::string::npos) cur.executable_path = extract_val(line);
            else if (line.find("\"arch\"") != std::string::npos) {
                std::string a = extract_val(line);
                if (a == "x86_64") cur.arch = BinaryArch::X86_64;
                else if (a == "arm64") cur.arch = BinaryArch::Arm64;
                else if (a.find("universal") != std::string::npos) cur.arch = BinaryArch::Universal;
                cur.requires_arm64_translation = (cur.arch == BinaryArch::Arm64);
            }
        }
    }
    return true;
}

bool AppRegistry::save() const {
    std::filesystem::create_directories(std::filesystem::path(storage_file_).parent_path());
    std::ofstream f(storage_file_, std::ios::trunc);
    if (!f) return false;
    f << to_json();
    return true;
}

bool AppRegistry::register_app(const std::string& raw_path, AppBundleInfo& out, std::string& err) {
    namespace fs = std::filesystem;
    // Trim whitespace and optional surrounding quotes from pasted Windows Explorer paths
    std::string path = raw_path;
    while (!path.empty() && (path.front() == ' ' || path.front() == '"' || path.front() == '\r' || path.front() == '\n')) path.erase(path.begin());
    while (!path.empty() && (path.back() == ' ' || path.back() == '"' || path.back() == '\r' || path.back() == '\n')) path.pop_back();

    if (!fs::exists(path)) {
        err = "File or directory does not exist: " + path;
        return false;
    }

    std::string target_path = path;

#ifdef _WIN32
    auto run_7z = [](const std::string& archive, const fs::path& out_dir) -> int {
        std::error_code ec;
        fs::create_directories(out_dir, ec);
        // Use CreateProcessA directly (never std::system / cmd.exe quote mangling!)
        std::string cmd = "\"C:\\Program Files\\7-Zip\\7z.exe\" x -y -o\"" + out_dir.string() + "\" \"" + archive + "\"";
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessA("C:\\Program Files\\7-Zip\\7z.exe", cmd.data(),
                            nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            return 99;
        }
        WaitForSingleObject(pi.hProcess, 120000);
        DWORD exit_code = 0;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return static_cast<int>(exit_code);
    };
#else
    std::string extract_error;
    auto run_7z = [&extract_error](const std::string& archive, const fs::path& out_dir) -> int {
        return extract_archive(archive, out_dir, extract_error);   // linux/archive_extract.cpp
    };
#endif

    // Finds a genuine top-level .app bundle (valid Info.plist + MacOS executable, ignoring nested Frameworks/*.app helpers and __MACOSX)
    auto find_best_app_bundle = [](const fs::path& root, std::string& found_path) -> bool {
        std::error_code ec;
        size_t best_depth = 9999;
        bool found = false;
        for (const auto& entry : fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec)) {
            if (!entry.is_directory(ec)) continue;
            if (entry.path().extension() != ".app") continue;
            std::string s = entry.path().string();
            if (s.find("__MACOSX") != std::string::npos) continue;
            if (s.find(wsm::core::np("\\Contents\\Frameworks\\")) != std::string::npos) continue;
            if (s.find(wsm::core::np("\\Contents\\Library\\")) != std::string::npos) continue;
            if (!fs::exists(entry.path() / "Contents" / "Info.plist", ec)) continue;
            if (!fs::exists(entry.path() / "Contents" / "MacOS", ec)) continue;

            // Prefer shallowest genuine .app bundle
            size_t depth = std::distance(entry.path().begin(), entry.path().end());
            if (depth < best_depth) {
                best_depth = depth;
                found_path = s;
                found = true;
            }
        }
        return found;
    };

    // Content-based + extension-based detection of extractable containers
    auto is_nested_container = [](const fs::path& p) -> bool {
        std::string name = p.filename().string();
        std::string ext = p.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (name == "Payload" || name == "Payload~") return true;
        if (ext == ".apfs" || ext == ".hfs" || ext == ".hfsx" || ext == ".dmg" ||
            ext == ".pkg" || ext == ".mpkg" || ext == ".xar" || ext == ".cpio" ||
            ext == ".zip" || ext == ".tar" || ext == ".gz" || ext == ".tgz" ||
            ext == ".xz" || ext == ".bz2" || ext == ".img" || ext == ".iso") {
            return true;
        }
        // Sniff magic bytes for extensionless containers (e.g. XAR, GZIP, ZIP, APFS/HFS)
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        uint8_t mag[8] = {};
        f.read(reinterpret_cast<char*>(mag), sizeof(mag));
        if (f.gcount() >= 4) {
            if (std::memcmp(mag, "xar!", 4) == 0) return true;
            if (mag[0] == 0x1F && mag[1] == 0x8B) return true; // gzip
            if (mag[0] == 'P' && mag[1] == 'K' && mag[2] == 0x03 && mag[3] == 0x04) return true; // zip
            if (std::memcmp(mag, "070701", 6) == 0 || std::memcmp(mag, "070707", 6) == 0) return true; // cpio
        }
        return false;
    };

    if (fs::is_regular_file(path)) {
        // Also stage original package into W:\Applications (F:\WSM\fs\Applications) for native guest-side installation
        std::error_code copy_ec;
        fs::create_directories(wsm::core::resolve_wsm_root() + wsm::core::np("\\fs\\Applications"), copy_ec);
        fs::copy_file(path, fs::path(wsm::core::resolve_wsm_root() + wsm::core::np("\\fs\\Applications")) / fs::path(path).filename(),
                      fs::copy_options::overwrite_existing, copy_ec);

        if (is_nested_container(path)) {
            std::string stem = fs::path(path).stem().string();
            if (stem.empty() || stem == "." || stem == "..") stem = "package";   // "...dmg": remove_all below took runtime/apps
            fs::path extract_dir = fs::path(wsm::core::resolve_wsm_root() + wsm::core::np("\\runtime\\apps\\extracted")) / stem;
            std::error_code ec;
            fs::remove_all(extract_dir, ec);

            // Stage 0: outer container (.dmg, .pkg, .zip, .tar.gz, etc.)
            // Note: 7-Zip on Windows returns code 2 if macOS symlinks inside APFS/HFS cannot be created without Developer Mode,
            // even though all regular files and Info.plist/Mach-O binaries extracted cleanly.
            int rc = run_7z(path, extract_dir);
            if (rc == 99) {
#ifdef _WIN32
                err = "7-Zip executable not found at C:\\Program Files\\7-Zip\\7z.exe";
#else
                err = extract_error;
#endif
                return false;
            }
            if (rc >= 2 && fs::is_empty(extract_dir, ec)) {
#ifdef _WIN32
                err = "Failed to extract archive with 7-Zip (code " + std::to_string(rc) + ")";
#else
                err = extract_error;
#endif
                return false;
            }

            bool found_app = find_best_app_bundle(extract_dir, target_path);

            // Multi-stage recursive unpacking (handles UDIF DMG -> 4.apfs / HFS+ -> .app,
            // DMG -> .pkg -> Payload -> gzip -> cpio -> .app, and .tar.gz -> .tar -> .app)
            std::vector<fs::path> processed;
            for (int depth = 0; depth < 4 && !found_app; ++depth) {
                std::vector<fs::path> next_containers;
                for (const auto& entry : fs::recursive_directory_iterator(extract_dir, fs::directory_options::skip_permission_denied, ec)) {
                    if (!entry.is_regular_file(ec)) continue;
                    if (std::find(processed.begin(), processed.end(), entry.path()) != processed.end()) continue;
                    if (is_nested_container(entry.path())) {
                        next_containers.push_back(entry.path());
                    }
                }
                if (next_containers.empty()) break;

                for (size_t i = 0; i < next_containers.size() && !found_app; ++i) {
                    processed.push_back(next_containers[i]);
                    fs::path stage_dir = extract_dir / ("_stage_" + std::to_string(depth) + "_" + std::to_string(i));
                    run_7z(next_containers[i].string(), stage_dir);
                    if (find_best_app_bundle(stage_dir, target_path)) {
                        found_app = true;
                        break;
                    }
                }
            }

            if (!found_app) {
#ifdef _WIN32
                err = "No valid macOS .app bundle found inside extracted package (staged original in W:\\Applications for native macOS installation).";
#else
                err = "No macOS .app bundle was found inside " + fs::path(path).filename().string() + ".";
#endif
                return false;
            }
        }
    }

    if (!inspect_macos_app(target_path, out, err)) return false;
#ifdef _WIN32
    if (!safe_bundle_id(out.id)) { err = "This app's bundle identifier has characters Windows can't use in a file name."; return false; }
#else
    if (!safe_bundle_id(out.id)) { err = "This app's bundle identifier has characters that can't be used in a file name."; return false; }
    if (fs::is_directory(target_path)) {   // its .desktop file offers the documents it opens
        std::ifstream plist(fs::path(target_path) / "Contents" / "Info.plist", std::ios::binary);
        record_document_types(out.id, std::string(std::istreambuf_iterator<char>(plist), {}));
    }
#endif
    apps_.erase(std::remove_if(apps_.begin(), apps_.end(),
                               [&](const AppBundleInfo& a) { return a.id == out.id; }),
                apps_.end());
    apps_.push_back(out);
    return save();
}

bool AppRegistry::remove_app(const std::string& id) {
    auto prev = apps_.size();
    apps_.erase(std::remove_if(apps_.begin(), apps_.end(),
                               [&](const AppBundleInfo& a) { return a.id == id; }),
                apps_.end());
    if (apps_.size() == prev) return false;
#ifndef _WIN32
    record_document_types(id, "");
#endif
    return save();
}

std::vector<AppBundleInfo> AppRegistry::list() const { return apps_; }

bool AppRegistry::find(const std::string& id, AppBundleInfo& out) const {
    for (const auto& a : apps_) {
        if (a.id == id) { out = a; return true; }
    }
    return false;
}

std::string AppRegistry::to_json() const {
    std::ostringstream oss;
    oss << "[\n";
    for (size_t i = 0; i < apps_.size(); ++i) {
        const auto& a = apps_[i];
        oss << "  {\n"
            << "    \"id\": \"" << json_escape(a.id) << "\",\n"
            << "    \"name\": \"" << json_escape(a.name) << "\",\n"
            << "    \"version\": \"" << json_escape(a.version) << "\",\n"
            << "    \"min_macos\": \"" << json_escape(a.min_macos) << "\",\n"
            << "    \"bundle_path\": \"" << json_escape(a.bundle_path) << "\",\n"
            << "    \"executable_path\": \"" << json_escape(a.executable_path) << "\",\n"
            << "    \"arch\": \"" << arch_to_string(a.arch) << "\",\n"
            << "    \"requires_arm64_translation\": " << (a.requires_arm64_translation ? "true" : "false") << "\n"
            << "  }" << (i + 1 < apps_.size() ? "," : "") << "\n";
    }
    oss << "]\n";
    return oss.str();
}

} // namespace wsm::runtime

namespace wsm::runtime {

void AppRegistry::upsert(const AppBundleInfo& info) {
    if (!safe_bundle_id(info.id)) return;
    for (auto& a : apps_) {
        if (a.id == info.id) { a = info; return; }
    }
    apps_.push_back(info);
}

} // namespace wsm::runtime
