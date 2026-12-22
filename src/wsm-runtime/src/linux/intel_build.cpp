#include "wsm/intel_build.hpp"

#include "wsm/platform/http.hpp"

#include <algorithm>
#include <cctype>

namespace wsm::runtime {
namespace fs = std::filesystem;

namespace {

// The text of a JSON string that starts at `quote`; its escapes undone as far as addresses need.
std::string string_at(const std::string& s, size_t quote) {
    std::string out;
    for (size_t i = quote + 1; i < s.size() && s[i] != '"'; ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) ++i;
        out += s[i];
    }
    return out;
}

// The end of the object or array that starts at `open`.
size_t end_of(const std::string& s, size_t open) {
    int depth = 0;
    bool text = false;
    for (size_t i = open; i < s.size(); ++i) {
        const char c = s[i];
        if (text) {
            if (c == '\\') ++i;
            else if (c == '"') text = false;
        } else if (c == '"') text = true;
        else if (c == '{' || c == '[') ++depth;
        else if ((c == '}' || c == ']') && --depth == 0) return i;
    }
    return std::string::npos;
}

// The value of `key` directly in the object at `open`: where it starts, or npos.
size_t member(const std::string& s, size_t open, const std::string& key) {
    int depth = 0;
    for (size_t i = open; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '{' || c == '[') { ++depth; continue; }
        if (c == '}' || c == ']') { if (--depth == 0) return std::string::npos; continue; }
        if (c != '"') continue;
        const std::string name = string_at(s, i);
        for (++i; i < s.size() && s[i] != '"'; ++i) if (s[i] == '\\') ++i;
        size_t j = i + 1;
        while (j < s.size() && std::isspace(static_cast<unsigned char>(s[j]))) ++j;
        if (depth != 1 || j >= s.size() || s[j] != ':') continue;
        for (++j; j < s.size() && std::isspace(static_cast<unsigned char>(s[j])); ++j) {}
        if (name == key) return j;
        i = j - 1;
    }
    return std::string::npos;
}

std::string text_member(const std::string& s, size_t open, const std::string& key) {
    const size_t at = member(s, open, key);
    return at != std::string::npos && at < s.size() && s[at] == '"' ? string_at(s, at) : std::string();
}

bool is_sha256(const std::string& s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
}

} // namespace

std::string cask_token(const std::string& app_name) {
    std::string token;
    for (unsigned char c : app_name) {
        if (std::isalnum(c)) token += static_cast<char>(std::tolower(c));
        else if (c == '+') token += "-plus";
        else if ((c == ' ' || c == '-' || c == '_' || c == '.') && !token.empty() && token.back() != '-') token += '-';
    }
    while (!token.empty() && token.back() == '-') token.pop_back();
    return token;
}

IntelBuild intel_build_of_cask(const std::string& json, const std::string& app_name) {
    IntelBuild b;
    b.error = "no Intel version of it was found";
    const size_t top = json.find('{');
    if (top == std::string::npos) return b;
    // Another app can have the same short name: the entry must install this very app.
    const size_t artifacts = member(json, top, "artifacts");
    const size_t artifacts_end = artifacts == std::string::npos ? artifacts : end_of(json, artifacts);
    if (artifacts_end == std::string::npos ||
        json.substr(artifacts, artifacts_end - artifacts).find("\"" + app_name + ".app\"") == std::string::npos) return b;
    std::string sha;
    // Where the two processors have a file each, the entry's own is Apple silicon's and Intel's is
    // listed under the macOS release (WSM's macOS is Tahoe).
    if (const size_t v = member(json, top, "variations"); v != std::string::npos && v < json.size() && json[v] == '{')
        if (const size_t t = member(json, v, "tahoe"); t != std::string::npos && t < json.size() && json[t] == '{') {
            b.url = text_member(json, t, "url");
            sha = text_member(json, t, "sha256");
        }
    if (b.url.empty()) {
        const std::string own = text_member(json, top, "url");
        if (own.find("arm64") != std::string::npos || own.find("aarch64") != std::string::npos) return b;
        b.url = own;
        sha = text_member(json, top, "sha256");
    }
    if (b.url.rfind("https://", 0) != 0) { b.url.clear(); return b; }
    if (is_sha256(sha)) b.sha256 = sha;
    b.error.clear();
    return b;
}

IntelBuild intel_build_in_catalogue(const std::string& json, const std::string& app_name) {
    IntelBuild best;
    best.error = "no Intel version of it was found";
    const std::string file = "\"" + app_name + ".app\"";
    size_t hit = json.find(file), at = json.find('{');
    while (hit != std::string::npos && at != std::string::npos) {
        const size_t end = end_of(json, at);
        if (end == std::string::npos) break;
        if (hit < end) {
            if (hit > at) {
                const IntelBuild b = intel_build_of_cask(json.substr(at, end - at + 1), app_name);
                if (!b.url.empty()) return b;
            }
            hit = json.find(file, end);
        }
        at = json.find('{', end + 1);
    }
    return best;
}

IntelBuild find_intel_build(const std::string& app_name) {
    IntelBuild none;
    const std::string token = cask_token(app_name);
    if (!token.empty()) {
        const auto r = platform::https_get("https://formulae.brew.sh/api/cask/" + token + ".json", {}, {}, 4u << 20);
        if (r.ok)
            if (IntelBuild b = intel_build_of_cask(r.body, app_name); !b.url.empty()) return b;
    }
    const auto all = platform::https_get("https://formulae.brew.sh/api/cask.json", {}, {}, 128u << 20);   // 2 MB as sent
    if (all.ok) return intel_build_in_catalogue(all.body, app_name);
    none.error = "the search for an Intel version failed (check the internet connection)";
    return none;
}

fs::path download_intel_build(const IntelBuild& build, const fs::path& folder, std::string& error) {
    std::error_code ec;
    fs::create_directories(folder, ec);
    // The kind of file is all that is kept of the address.
    std::string path = build.url.substr(0, build.url.find_first_of("?#")), kind = ".dmg";
    for (const char* k : {".zip", ".pkg", ".dmg", ".tar.gz", ".tgz", ".tar.xz"})
        if (path.size() > std::string(k).size() && path.compare(path.size() - std::string(k).size(), std::string::npos, k) == 0) kind = k;
    const fs::path file = folder / ("intel-build" + kind);
    const auto r = platform::https_get(build.url, {}, file, 16ull << 30);
    if (!r.ok) { error = "its Intel version couldn't be downloaded (" + (r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error) + ")"; return {}; }
    std::string sha;
    if (!build.sha256.empty() && (!platform::sha256_file(file, sha) || sha != build.sha256)) {
        fs::remove(file, ec);
        error = "the downloaded Intel version isn't the file its catalogue names";
        return {};
    }
    return file;
}

} // namespace wsm::runtime
