#pragma once
// HTTPS downloads through libcurl, and SHA-256.
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace wsm::platform {

struct HttpResult {
    bool ok = false;        // a complete 200 answer
    long status = 0;        // 0 when no server answered
    std::string body;       // when no file was asked for
    std::string error;      // libcurl's words
    bool too_large = false;
};
// Follows redirects, to https addresses only.
HttpResult https_get(const std::string& url, const std::vector<std::string>& headers = {},
                     const std::filesystem::path& to_file = {}, uint64_t max_bytes = 64ull << 20);
bool sha256_file(const std::filesystem::path& file, std::string& hex);   // lower case

} // namespace wsm::platform
