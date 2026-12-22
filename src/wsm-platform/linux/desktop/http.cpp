#include "wsm/platform/http.hpp"

#include <curl/curl.h>
#include <openssl/evp.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>

#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

namespace wsm::platform {
namespace fs = std::filesystem;

namespace {

struct Download {
    CURL* curl = nullptr;
    HttpResult* result = nullptr;
    int fd = -1;               // the file, or -1 for `body`
    uint64_t total = 0, max_bytes = 0;
    std::string write_error;
};

size_t receive(char* data, size_t, size_t size, void* to) {
    Download& d = *static_cast<Download*>(to);
    long status = 0;
    curl_easy_getinfo(d.curl, CURLINFO_RESPONSE_CODE, &status);
    // An error page (or a redirect's) never reaches the disk.
    if (status != 200 && d.fd >= 0) return size;
    if (size > d.max_bytes - d.total) { d.result->too_large = true; return 0; }
    d.total += size;
    if (d.fd < 0) {
        d.result->body.append(data, size);
        return size;
    }
    for (size_t at = 0; at < size;) {
        const ssize_t n = ::write(d.fd, data + at, size - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { d.write_error = std::strerror(errno); return 0; }
        at += static_cast<size_t>(n);
    }
    return size;
}

} // namespace

// With `ca_file`, only that certificate is trusted instead of the system's: for the tests' own
// server. The connection is checked in full either way.
HttpResult https_get_trusting(const std::string& url, const std::vector<std::string>& headers, const fs::path& to_file,
                              uint64_t max_bytes, const std::string& ca_file) {
    HttpResult r;
    if (::strncasecmp(url.c_str(), "https://", 8) != 0) { r.error = "not an https address"; return r; }
    static const CURLcode ready = curl_global_init(CURL_GLOBAL_DEFAULT);
    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(ready == CURLE_OK ? curl_easy_init() : nullptr, &curl_easy_cleanup);
    if (!curl) { r.error = "libcurl isn't available"; return r; }

    std::string part;
    Download d;
    d.curl = curl.get();
    d.result = &r;
    d.max_bytes = max_bytes;
    if (!to_file.empty()) {
        // Beside the file and under a new name, so a half download never carries the real one.
        part = to_file.string() + ".XXXXXX";
        d.fd = ::mkostemp(part.data(), O_CLOEXEC);
        if (d.fd < 0) { r.error = to_file.parent_path().string() + ": " + std::strerror(errno); return r; }
    }

    curl_slist* list = nullptr;
    for (const auto& h : headers)
        if (h.find_first_of("\r\n") == std::string::npos) list = curl_slist_append(list, h.c_str());
    char detail[CURL_ERROR_SIZE] = {};
    CURL* c = curl.get();
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "WSM");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    // Text comes compressed where the server can; a file is kept as it is, for its checksum.
    if (to_file.empty()) curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);     // a server that stops sending, not a slow line
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, detail);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &d);
    if (!ca_file.empty()) curl_easy_setopt(c, CURLOPT_CAINFO, ca_file.c_str());

    const CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);
    curl_slist_free_all(list);
    r.ok = rc == CURLE_OK && r.status == 200;
    if (r.too_large) r.error = "the answer is larger than expected";
    else if (!d.write_error.empty()) r.error = to_file.string() + ": " + d.write_error;
    else if (rc != CURLE_OK) r.error = *detail ? detail : curl_easy_strerror(rc);
    else if (!r.ok) r.error = "HTTP " + std::to_string(r.status);

    if (d.fd >= 0) {
        if (r.ok && (::fchmod(d.fd, 0644) != 0 || ::fsync(d.fd) != 0)) { r.ok = false; r.error = to_file.string() + ": " + std::strerror(errno); }
        if (::close(d.fd) != 0 && r.ok) { r.ok = false; r.error = to_file.string() + ": " + std::strerror(errno); }
        if (r.ok && ::rename(part.c_str(), to_file.c_str()) != 0) { r.ok = false; r.error = to_file.string() + ": " + std::strerror(errno); }
        if (!r.ok) ::unlink(part.c_str());
    } else if (!r.ok && r.status == 200) {
        r.body.clear();   // cut off; an error's own text stays ("API rate limit exceeded")
    }
    return r;
}

HttpResult https_get(const std::string& url, const std::vector<std::string>& headers, const fs::path& to_file, uint64_t max_bytes) {
    return https_get_trusting(url, headers, to_file, max_bytes, {});
}

bool sha256_file(const fs::path& file, std::string& hex) {
    hex.clear();
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) return false;
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> md(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!md || EVP_DigestInit_ex(md.get(), EVP_sha256(), nullptr) != 1) return false;
    std::vector<char> buf(1 << 20);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = in.gcount();
        if (n > 0 && EVP_DigestUpdate(md.get(), buf.data(), static_cast<size_t>(n)) != 1) return false;
    }
    if (in.bad()) return false;
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int size = 0;
    if (EVP_DigestFinal_ex(md.get(), digest, &size) != 1) return false;
    char byte[3];
    for (unsigned int i = 0; i < size; ++i) {
        std::snprintf(byte, sizeof(byte), "%02x", digest[i]);
        hex += byte;
    }
    return true;
}

} // namespace wsm::platform
