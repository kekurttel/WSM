#include "wsm/webdav_server.hpp"

#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"

#ifdef _WIN32
#include <cwctype>
#else
#include "wsm/paths.hpp"
#include "wsm/platform/dirs.hpp"
#include "wsm/share_fs.hpp"
#endif

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <vector>

namespace wsm::runtime {
namespace fs = std::filesystem;
namespace net = wsm::platform;

namespace {

// ---------------------------------------------------------------- text helpers

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string url_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            o.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        } else {
            o.push_back(s[i]);
        }
    }
    return o;
}

std::string url_encode_segment(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o.push_back(static_cast<char>(c));
        else { o.push_back('%'); o.push_back(hex[c >> 4]); o.push_back(hex[c & 15]); }
    }
    return o;
}

std::string xml_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            default: o.push_back(c);
        }
    }
    return o;
}

std::tm utc(std::time_t t) {
    std::tm g{};
#ifdef _WIN32
    gmtime_s(&g, &t);
#else
    gmtime_r(&t, &g);
#endif
    return g;
}

std::string http_date(std::time_t t) {
    const std::tm g = utc(t);
    char b[64];
    std::strftime(b, sizeof(b), "%a, %d %b %Y %H:%M:%S GMT", &g);
    return b;
}

std::string iso_date(std::time_t t) {
    const std::tm g = utc(t);
    char b[64];
    std::strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%SZ", &g);
    return b;
}

// macOS writes these next to every file on a network volume; they never reach the PC's disk.
bool is_mac_litter(const std::string& name) {
    return name.rfind("._", 0) == 0 || name == ".DS_Store" || name == ".localized" || name == ".metadata_never_index" ||
           name == ".Spotlight-V100" || name == ".Trashes" || name == ".fseventsd" || name == ".hidden";
}

// ---------------------------------------------------------------- socket helpers

bool send_all(net::Socket s, const std::string& d) { return net::send_all(s, d.data(), d.size()); }

struct Conn {
    net::Socket s;
    std::string buf;   // bytes received but not consumed yet
    bool fill() {
        char tmp[65536];
        const long k = net::recv_some(s, tmp, sizeof(tmp));
        if (k <= 0) return false;
        buf.append(tmp, static_cast<size_t>(k));
        return true;
    }
    bool read_line(std::string& line) {
        for (;;) {
            size_t nl = buf.find("\r\n");
            if (nl != std::string::npos) { line = buf.substr(0, nl); buf.erase(0, nl + 2); return true; }
            if (buf.size() > 65536 || !fill()) return false;
        }
    }
    // Calls sink(data, n) for exactly n bytes of body.
    template <class F> bool read_body(uint64_t n, F&& sink) {
        while (n) {
            if (buf.empty() && !fill()) return false;
            size_t k = static_cast<size_t>(std::min<uint64_t>(n, buf.size()));
            if (!sink(buf.data(), k)) return false;
            buf.erase(0, k);
            n -= k;
        }
        return true;
    }
    template <class F> bool read_chunked(F&& sink) {
        for (;;) {
            std::string line;
            if (!read_line(line)) return false;
            uint64_t n = std::strtoull(line.c_str(), nullptr, 16);
            if (n == 0) { std::string t; while (read_line(t) && !t.empty()) {} return true; }
            if (!read_body(n, sink)) return false;
            std::string crlf;
            if (!read_line(crlf)) return false;
        }
    }
};

struct Request {
    std::string method, path, version;
    std::map<std::string, std::string> h;   // lower-case names
    std::string header(const std::string& k) const { auto it = h.find(k); return it == h.end() ? std::string() : it->second; }
};

std::string response(int code, const char* reason, const std::string& body = {}, const std::string& type = {},
                     const std::string& extra = {}) {
    std::ostringstream o;
    o << "HTTP/1.1 " << code << " " << reason << "\r\n"
      << "Server: WSM\r\nDAV: 1,2\r\nMS-Author-Via: DAV\r\n"
      << "Content-Length: " << body.size() << "\r\n";
    if (!type.empty()) o << "Content-Type: " << type << "\r\n";
    o << extra << "\r\n" << body;
    return o.str();
}

// ---------------------------------------------------------------- the PC's files
// `files` is what the requests below work with: a Place is where a path leads, and each call is one
// step on the disk. Linux's is wsm/share_fs.hpp.

#ifdef _WIN32
namespace files {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::time_t to_time_t(fs::file_time_type ft) {
    using namespace std::chrono;
    auto sys = time_point_cast<system_clock::duration>(ft - fs::file_time_type::clock::now() + system_clock::now());
    return system_clock::to_time_t(sys);
}

// Windows files nobody can open, or that only confuse a Mac app.
bool is_windows_system(const std::wstring& name) {
    static const wchar_t* skip[] = {L"$recycle.bin", L"system volume information", L"pagefile.sys", L"hiberfil.sys",
                                    L"swapfile.sys", L"dumpstack.log.tmp", L"dumpstack.log", L"$winreagent", L"config.msi",
                                    L"recovery", L"$windows.~ws", L"$windows.~bt", L"$sysreset"};
    std::wstring l = name;
    for (auto& c : l) c = static_cast<wchar_t>(std::towlower(c));
    for (auto* s : skip) if (l == s) return true;
    return false;
}

std::vector<std::string> share_names() {
    std::vector<std::string> d;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', 0};
        UINT type = GetDriveTypeW(root);
        if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE) d.push_back(std::string(1, static_cast<char>('A' + i)));
    }
    return d;
}

struct Place { fs::path path; };   // C:\Users\x

struct Entry {
    std::string name;
    bool exists = false;
    bool dir = false;
    uint64_t size = 0;
    std::time_t mtime = 0;
};
struct Space { uint64_t free = 0, used = 0; };

// "C", "Users", "x" -> C:\Users\x
bool locate(const std::vector<std::string>& segs, Place& place) {
    for (auto& s : segs)
        for (unsigned char c : s) if (c < 0x20 || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return false;
    if (segs[0].size() != 1 || !std::isalpha(static_cast<unsigned char>(segs[0][0]))) return false;
    std::wstring p = widen(std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(segs[0][0])))) + ":\\");
    for (size_t i = 1; i < segs.size(); ++i) {
        p += widen(segs[i]);
        if (i + 1 < segs.size()) p += L"\\";
    }
    place.path = fs::path(p);
    return true;
}
std::string litter_key(const Place& p, const std::vector<std::string>&) { return lower(narrow(p.path.wstring())); }

Entry stat(const Place& p, bool = true) {
    std::error_code ec;
    Entry e;
    e.exists = fs::exists(p.path, ec);
    if (!e.exists) return e;
    e.dir = fs::is_directory(p.path, ec);
    e.size = e.dir ? 0 : fs::file_size(p.path, ec);
    e.mtime = to_time_t(fs::last_write_time(p.path, ec));
    return e;
}
bool taken(const Place& p) { std::error_code ec; return fs::exists(p.path, ec); }
bool parent_is_dir(const Place& p) { std::error_code ec; return fs::is_directory(p.path.parent_path(), ec); }
Space space(const Place& p) {
    ULARGE_INTEGER fr{}, tot{};
    GetDiskFreeSpaceExW(p.path.wstring().c_str(), &fr, &tot, nullptr);
    return {fr.QuadPart, tot.QuadPart - fr.QuadPart};
}
void list(const Place& p, const std::function<bool(const Entry&)>& each) {
    std::error_code ec;
    for (auto it = fs::directory_iterator(p.path, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::wstring wn = it->path().filename().wstring();
        if (is_windows_system(wn)) continue;
        std::error_code e2;
        bool d = it->is_directory(e2);
        if (e2) continue;
        uint64_t fsz = d ? 0 : it->file_size(e2);
        if (e2) continue;
        if (!each({narrow(wn), true, d, fsz, to_time_t(it->last_write_time(e2))})) return;
    }
}
bool make_dir(const Place& p) { std::error_code ec; return fs::create_directory(p.path, ec); }
void create_empty(const Place& p) { std::ofstream(p.path, std::ios::binary | std::ios::app); }
bool remove(const Place& p) { std::error_code ec; fs::remove_all(p.path, ec); return !ec; }
bool same_file(const Place& a, const Place& b) { std::error_code ec; return fs::equivalent(a.path, b.path, ec); }
// Both replace what is at `to`.
bool move(const Place& from, const Place& to) {
    std::error_code ec;
    if (!same_file(from, to)) fs::remove_all(to.path, ec);   // else a case-only rename, or nothing
    ec.clear();
    fs::rename(from.path, to.path, ec);
    return !ec;
}
bool copy(const Place& from, const Place& to) {
    std::error_code ec;
    fs::remove_all(to.path, ec);
    ec.clear();
    fs::copy(from.path, to.path, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    return !ec;
}

class Reader {
public:
    explicit Reader(const Place& p) : path_(p.path), e_(stat(p)) {}
    bool ok() const { return true; }
    uint64_t size() const { return e_.size; }
    std::time_t mtime() const { return e_.mtime; }
    bool send(net::Socket s, uint64_t from, uint64_t left) {
        std::ifstream f(path_, std::ios::binary);
        f.seekg(static_cast<std::streamoff>(from));
        std::vector<char> b(1 << 20);
        while (left && f) {
            f.read(b.data(), static_cast<std::streamsize>(std::min<uint64_t>(left, b.size())));
            std::streamsize got = f.gcount();
            if (got <= 0) break;
            if (!net::send_all(s, b.data(), static_cast<size_t>(got))) return false;
            left -= static_cast<uint64_t>(got);
        }
        return left == 0;
    }
private:
    fs::path path_;
    Entry e_;
};

class Upload {
public:
    explicit Upload(const Place& p) : path_(p.path), part_(p.path) {
        part_ += L".wsm-upload";
        f_.open(part_, std::ios::binary | std::ios::trunc);
    }
    ~Upload() { std::error_code ec; if (!done_) { f_.close(); fs::remove(part_, ec); } }
    bool write(const char* p, size_t n) { f_.write(p, static_cast<std::streamsize>(n)); return static_cast<bool>(f_); }
    bool commit() {
        std::error_code ec;
        const bool wrote = static_cast<bool>(f_);
        f_.close();
        if (wrote) fs::rename(part_, path_, ec);   // replaces an existing file
        done_ = wrote && !ec;
        return done_;
    }
    bool disk_full() const { return false; }
private:
    fs::path path_, part_;
    std::ofstream f_;
    bool done_ = false;
};

} // namespace files

#else

namespace files {
using namespace wsm::services::share;

std::shared_ptr<const Shares> shares() {
    // WSM's runtime folder holds the Mac's disk, the share's token and the runtime's passwords.
    const fs::path runtime = fs::path(wsm::core::resolve_wsm_root()) / "runtime";
    // Which folders macOS sees, when the user chose them. An empty or unreadable list shares nothing.
    const fs::path list = runtime / "config" / "share-folders.txt";
    std::error_code ec;
    const auto kind = fs::symlink_status(list, ec).type();
    if (kind == fs::file_type::not_found) return current({runtime});
    return current({runtime}, chosen_folders(wsm::platform::read_text(list.string()), wsm::platform::home_dir()));
}
std::vector<std::string> share_names() {
    std::vector<std::string> n;
    for (const auto& s : *shares()) n.push_back(s.name);
    return n;
}
// "Home", "Documents", "x" -> that path in the share "Home"
bool locate(const std::vector<std::string>& segs, Place& place) {
    if (!std::all_of(segs.begin(), segs.end(), can_show)) return false;
    place.shares = shares();
    for (const auto& s : *place.shares)
        if (composed(s.name) == composed(segs[0])) place.share = &s;
    place.path.assign(segs.begin() + 1, segs.end());
    return place.share != nullptr;
}
std::string litter_key(const Place&, const std::vector<std::string>& segs) {
    std::string k;
    for (const auto& s : segs) k += "/" + composed(s);
    return k;
}
} // namespace files
#endif

// ---------------------------------------------------------------- path mapping

// "/C/Users/x" (decoded, after the token) -> C:\Users\x; "/Home/x" -> ~/x. Empty path = the list
// of drives (on Linux: the home folder and the data volumes).
struct Target {
    bool root = false;            // the list of drives
    bool litter = false;          // a macOS AppleDouble/.DS_Store name: accepted, never stored
    files::Place place;           // otherwise the file or folder
    std::vector<std::string> segs;
};

bool map_path(const std::string& rel, Target& t) {
    std::vector<std::string> segs;
    std::string cur;
    for (char c : rel + "/") {
        if (c == '/') { if (!cur.empty()) segs.push_back(cur); cur.clear(); }
        else cur.push_back(c);
    }
    for (auto& s : segs) if (s == "." || s == "..") return false;
    t.segs = segs;
    if (segs.empty()) { t.root = true; return true; }
    if (!files::locate(segs, t.place)) return false;
    t.litter = segs.size() > 1 && is_mac_litter(segs.back());
    return true;
}

std::string mime_of(const std::string& name) {
    const size_t dot = name.rfind('.');
    const std::string e = dot == std::string::npos || dot == 0 ? std::string() : lower(name.substr(dot));
    static const std::map<std::string, std::string> m = {
        {".txt", "text/plain"}, {".html", "text/html"}, {".htm", "text/html"}, {".css", "text/css"},
        {".js", "text/javascript"}, {".json", "application/json"}, {".png", "image/png"}, {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"}, {".gif", "image/gif"}, {".pdf", "application/pdf"}, {".mp4", "video/mp4"},
        {".mov", "video/quicktime"}, {".mp3", "audio/mpeg"}, {".zip", "application/zip"}, {".svg", "image/svg+xml"}};
    auto it = m.find(e);
    return it == m.end() ? "application/octet-stream" : it->second;
}

// One <D:response> of a PROPFIND.
std::string prop_entry(const std::string& href, const std::string& name, bool dir, uint64_t size, std::time_t mtime,
                       uint64_t quota_free = 0, uint64_t quota_used = 0, bool quota = false, const std::string& type = {}) {
    std::ostringstream o;
    o << "<D:response><D:href>" << xml_escape(href) << "</D:href><D:propstat><D:prop>"
      << "<D:displayname>" << xml_escape(name) << "</D:displayname>"
      << (dir ? "<D:resourcetype><D:collection/></D:resourcetype>" : "<D:resourcetype/>")
      << "<D:getlastmodified>" << http_date(mtime) << "</D:getlastmodified>"
      << "<D:creationdate>" << iso_date(mtime) << "</D:creationdate>";
    if (!dir) {
        o << "<D:getcontentlength>" << size << "</D:getcontentlength>"
          << "<D:getcontenttype>" << type << "</D:getcontenttype>"
          << "<D:getetag>\"" << std::hex << (static_cast<uint64_t>(mtime) ^ (size << 20)) << std::dec << "\"</D:getetag>";
    }
    if (quota) o << "<D:quota-available-bytes>" << quota_free << "</D:quota-available-bytes><D:quota-used-bytes>" << quota_used << "</D:quota-used-bytes>";
    o << "<D:supportedlock><D:lockentry><D:lockscope><D:exclusive/></D:lockscope><D:locktype><D:write/></D:locktype></D:lockentry></D:supportedlock>"
      << "<D:lockdiscovery/></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>";
    return o.str();
}

// AppleDouble / Finder files, by path (one server per process).
std::map<std::string, std::string>& litter_store() { static std::map<std::string, std::string> m; return m; }
std::mutex& litter_mu() { static std::mutex m; return m; }

// The reply to a listing, sent while the folder is read: one with 50,000 files neither waits for
// the last of them nor is held in memory.
class ListingReply {
public:
    ListingReply(net::Socket s, bool chunked) : s_(s), chunked_(chunked) {
        buf_ = std::string("HTTP/1.1 207 Multi-Status\r\nServer: WSM\r\nDAV: 1,2\r\nMS-Author-Via: DAV\r\n") +
               "Content-Type: application/xml; charset=utf-8\r\n" +
               (chunked ? "Transfer-Encoding: chunked\r\n\r\n" : "Connection: close\r\n\r\n");
        ok_ = send_all(s_, buf_);
        buf_.clear();
    }
    bool add(const std::string& text) {
        buf_ += text;
        if (buf_.size() >= 65536) flush();
        return ok_;
    }
    bool end() {
        flush();
        if (ok_ && chunked_) ok_ = send_all(s_, "0\r\n\r\n");
        return ok_;
    }
private:
    void flush() {
        if (buf_.empty() || !ok_) return;
        if (chunked_) {
            char n[24];
            std::snprintf(n, sizeof(n), "%zx\r\n", buf_.size());
            buf_ = n + buf_ + "\r\n";
        }
        ok_ = send_all(s_, buf_);
        buf_.clear();
    }
    net::Socket s_;
    bool chunked_, ok_ = true;
    std::string buf_;
};

#ifdef _WIN32
constexpr const char* kRootName = "Windows";
constexpr const char* kRootPage = "<html><body>WSM: Windows drives for macOS.</body></html>";
#else
constexpr const char* kRootName = "Linux";
constexpr const char* kRootPage = "<html><body>WSM: this PC's files for macOS.</body></html>";
#endif

void log_request(const Request& r, const std::string& path, const std::string& code) {
    if (const char* lg = std::getenv("WSM_SHARE_LOG"))   // diagnostics: one line per request
        std::ofstream(lg, std::ios::app) << r.method << " " << path << " -> " << code << " depth=" << r.header("depth") << "\n";
}

bool dest_target(const Request& r, const std::string& token, Target& t) {
    std::string d = r.header("destination");
    size_t scheme = d.find("://");
    if (scheme != std::string::npos) {
        size_t slash = d.find('/', scheme + 3);
        d = slash == std::string::npos ? "/" : d.substr(slash);
    }
    d = url_decode(d);
    const std::string pre = "/" + token;
    if (d.rfind(pre, 0) != 0) return false;
    return map_path(d.substr(pre.size()), t);
}

} // namespace

WebDavServer::WebDavServer(uint16_t port, std::string token) : port_(port), token_(std::move(token)) {}
WebDavServer::~WebDavServer() { stop(); }

bool WebDavServer::start(std::string& err) {
    if (running_.load()) return true;
    const net::Socket s = net::listen_loopback(port_, 16);   // only this PC (and the runtime through QEMU)
    if (s == net::kInvalidSocket) {
        err = "port " + std::to_string(port_) + " is in use";
        return false;
    }
    listen_ = static_cast<uintptr_t>(s);
    running_.store(true);
    acceptor_ = std::thread(&WebDavServer::accept_loop, this);
    return true;
}

void WebDavServer::stop() {
    if (!running_.exchange(false)) return;
    const net::Socket l = static_cast<net::Socket>(listen_);
#ifdef _WIN32
    net::close_socket(l);
    if (acceptor_.joinable()) acceptor_.join();
#else
    // Closing it would not wake accept() here.
    net::shutdown_socket(l);
    if (acceptor_.joinable()) acceptor_.join();
    net::close_socket(l);
#endif
    std::unique_lock<std::mutex> lk(conns_mu_);
    for (auto c : conns_) net::shutdown_socket(static_cast<net::Socket>(c));
    conns_done_.wait(lk, [&] { return conns_.empty(); });
}

void WebDavServer::accept_loop() {
    while (running_.load()) {
        const net::Socket c = net::accept_socket(static_cast<net::Socket>(listen_));
        if (c == net::kInvalidSocket) { if (!running_.load()) break; net::sleep_ms(50); continue; }
        const uintptr_t id = static_cast<uintptr_t>(c);
        {
            std::lock_guard<std::mutex> lk(conns_mu_);
            if (conns_.size() >= 32) { net::close_socket(c); continue; }
            conns_.insert(id);
        }
        std::thread([this, c, id] {
            serve(id);
            std::lock_guard<std::mutex> lk(conns_mu_);
            conns_.erase(id);
            net::close_socket(c);
            conns_done_.notify_all();
        }).detach();
    }
}

void WebDavServer::serve(uintptr_t sock) {
    const net::Socket s = static_cast<net::Socket>(sock);
    net::set_recv_timeout(s, 120000);
    Conn c{s, {}};
    const std::string pre = "/" + token_;

    for (;;) {
        // ---- request line and headers
        Request r;
        std::string line;
        if (!c.read_line(line)) break;
        if (line.empty()) continue;
        {
            std::istringstream rl(line);
            rl >> r.method >> r.path >> r.version;
        }
        bool bad = false;
        while (c.read_line(line) && !line.empty()) {
            size_t colon = line.find(':');
            if (colon == std::string::npos) { bad = true; continue; }
            std::string v = line.substr(colon + 1);
            while (!v.empty() && v.front() == ' ') v.erase(0, 1);
            r.h[lower(line.substr(0, colon))] = v;
        }
        if (bad || r.method.empty()) break;
        const bool close_after = lower(r.header("connection")) == "close";
        const bool chunked = lower(r.header("transfer-encoding")).find("chunked") != std::string::npos;
        const uint64_t clen = std::strtoull(r.header("content-length").c_str(), nullptr, 10);

        // Reads (or skips) the body before answering, so the connection stays in step.
        std::string small_body;
        auto collect = [&](const char* p, size_t n) { if (small_body.size() < (1 << 20)) small_body.append(p, n); return true; };
        auto drain = [&] { return chunked ? c.read_chunked(collect) : c.read_body(clen, collect); };

        std::string path = r.path;
        size_t q = path.find('?');
        if (q != std::string::npos) path.erase(q);
        path = url_decode(path);
        Target t;
        bool ok_path = path.rfind(pre, 0) == 0 && (path.size() == pre.size() || path[pre.size()] == '/') &&
                       map_path(path.substr(pre.size()), t);
        std::string out;

        if (!enabled_.load() || !ok_path) {
            drain();
            out = response(!enabled_.load() ? 403 : 404, !enabled_.load() ? "Forbidden" : "Not Found");
            send_all(s, out);
            break;
        }
        // href of the target, as the client should see it.
        std::string href = pre + "/";
        for (size_t i = 0; i < t.segs.size(); ++i) href += url_encode_segment(t.segs[i]) + (i + 1 < t.segs.size() ? "/" : "");

        // macOS's AppleDouble ("._name") and Finder files: kept in memory, never on the PC's
        // drive. macOS writes one next to a file before opening it and reads it back; when that
        // read failed it reported the file itself as "no permission".
        if (t.litter) {
            const std::string key = files::litter_key(t.place, t.segs);
            auto& store = litter_store();
            std::unique_lock<std::mutex> lk(litter_mu());
            auto it = store.find(key);
            if (r.method == "PUT") {
                std::string data;
                lk.unlock();
                auto keep = [&](const char* p, size_t n) { if (data.size() < (1u << 20)) data.append(p, n); return true; };
                if (!(chunked ? c.read_chunked(keep) : c.read_body(clen, keep))) break;
                lk.lock();
                bool existed = store.count(key) != 0;
                if (store.size() < 20000) store[key] = std::move(data);
                out = existed ? response(204, "No Content") : response(201, "Created");
            } else {
                drain();
                if (r.method == "DELETE") { if (it != store.end()) store.erase(it); out = response(204, "No Content"); }
                else if (r.method == "LOCK" || r.method == "UNLOCK" || r.method == "PROPPATCH" || r.method == "OPTIONS")
                    out = r.method == "UNLOCK" ? response(204, "No Content") : response(200, "OK", {}, {},
                          r.method == "LOCK" ? "Lock-Token: <opaquelocktoken:wsm-litter>\r\n" : "");
                else if (it == store.end()) out = response(404, "Not Found");
                else if (r.method == "PROPFIND")
                    out = response(207, "Multi-Status", "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">" +
                                   prop_entry(href, t.segs.back(), false, it->second.size(), std::time(nullptr), 0, 0, false,
                                              "application/octet-stream") + "</D:multistatus>", "application/xml; charset=utf-8");
                else if (r.method == "GET" || r.method == "HEAD")
                    out = response(200, "OK", r.method == "GET" ? it->second : std::string(), "application/octet-stream");
                else if (r.method == "MOVE" || r.method == "COPY") {
                    Target d;
                    if (dest_target(r, token_, d) && d.litter) {
                        std::string v = it->second;
                        if (r.method == "MOVE") store.erase(it);
                        store[files::litter_key(d.place, d.segs)] = std::move(v);
                    }
                    out = response(201, "Created");
                } else out = response(405, "Method Not Allowed");
            }
            if (!send_all(s, out) || close_after) break;
            continue;
        }

        const bool changes = r.method == "PUT" || r.method == "DELETE" || r.method == "MKCOL" || r.method == "MOVE" || r.method == "COPY";
        const files::Entry target = t.root ? files::Entry{} : files::stat(t.place, !changes);
        const bool exists = t.root || target.exists;
        const bool is_dir = t.root || target.dir;

        if (r.method == "OPTIONS") {
            drain();
            out = response(200, "OK", {}, {}, "Allow: OPTIONS, GET, HEAD, PUT, DELETE, MKCOL, COPY, MOVE, PROPFIND, PROPPATCH, LOCK, UNLOCK\r\n");
        } else if (r.method == "PROPFIND") {
            drain();
            if (!exists) {
                out = response(404, "Not Found");
            } else {
                std::string depth = r.header("depth");
                bool children = is_dir && depth != "0";
                std::string body = "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">";
                if (t.root) {
                    body += prop_entry(pre + "/", kRootName, true, 0, std::time(nullptr));
                    if (children)
                        for (auto& d : files::share_names()) {
                            files::Place p;
                            if (!files::locate({d}, p)) continue;
                            const auto sp = files::space(p);
                            body += prop_entry(pre + "/" + url_encode_segment(d) + "/", d, true, 0, std::time(nullptr), sp.free, sp.used, true);
                        }
                } else {
                    std::string self_href = href + (is_dir ? "/" : "");
                    if (t.segs.size() == 1) {
                        const auto sp = files::space(t.place);
                        body += prop_entry(self_href, t.segs[0], true, 0, target.mtime, sp.free, sp.used, true);
                    } else {
                        body += prop_entry(self_href, t.segs.back(), is_dir, target.size, target.mtime, 0, 0, false, mime_of(t.segs.back()));
                    }
                }
                if (children && !t.root) {
                    const bool chunked_reply = r.version == "HTTP/1.1";
                    ListingReply reply(s, chunked_reply);
                    reply.add(body);
                    files::list(t.place, [&](const files::Entry& e) {
                        if (is_mac_litter(e.name)) return true;
                        return reply.add(prop_entry(href + "/" + url_encode_segment(e.name) + (e.dir ? "/" : ""), e.name, e.dir, e.size,
                                                    e.mtime, 0, 0, false, e.dir ? std::string() : mime_of(e.name)));
                    });
                    reply.add("</D:multistatus>");
                    const bool sent = reply.end();
                    log_request(r, path.substr(pre.size()), "207");
                    if (!sent || !chunked_reply || close_after) break;
                    continue;
                }
                body += "</D:multistatus>";
                out = response(207, "Multi-Status", body, "application/xml; charset=utf-8");
            }
        } else if (r.method == "GET" || r.method == "HEAD") {
            drain();
            if (!exists) {
                out = response(404, "Not Found");
            } else if (is_dir) {
                out = response(200, "OK", kRootPage, "text/html");
            } else if (files::Reader file(t.place); !file.ok()) {
                out = response(403, "Forbidden");
            } else {
                uint64_t size = file.size();
                uint64_t from = 0, to_ = size ? size - 1 : 0;
                bool ranged = false;
                std::string range = r.header("range");
                if (range.rfind("bytes=", 0) == 0 && size) {
                    std::string spec = range.substr(6);
                    size_t dash = spec.find('-');
                    if (dash != std::string::npos) {
                        std::string a = spec.substr(0, dash), b = spec.substr(dash + 1);
                        if (a.empty()) { uint64_t n = std::strtoull(b.c_str(), nullptr, 10); from = n >= size ? 0 : size - n; }
                        else { from = std::strtoull(a.c_str(), nullptr, 10); if (!b.empty()) to_ = std::min<uint64_t>(std::strtoull(b.c_str(), nullptr, 10), size - 1); }
                        ranged = from <= to_ && from < size;
                    }
                }
                if (!ranged && from >= size && size) {
                    // Starts past the end: 416. Sending the file instead put a wrapped-around
                    // Content-Length (to_ - from + 1 with from > to_) in the reply.
                    std::ostringstream nr;
                    nr << "HTTP/1.1 416 Range Not Satisfiable\r\nServer: WSM\r\nContent-Range: bytes */" << size
                       << "\r\nContent-Length: 0\r\n\r\n";
                    if (!send_all(s, nr.str()) || close_after) break;
                    continue;
                }
                if (!ranged) { from = 0; to_ = size ? size - 1 : 0; }   // a reversed range is ignored
                uint64_t len = size ? (to_ - from + 1) : 0;
                std::ostringstream hd;
                hd << "HTTP/1.1 " << (ranged ? "206 Partial Content" : "200 OK") << "\r\nServer: WSM\r\nAccept-Ranges: bytes\r\n"
                   << "Content-Type: " << mime_of(t.segs.back()) << "\r\nContent-Length: " << len << "\r\n"
                   << "Last-Modified: " << http_date(file.mtime()) << "\r\n";
                if (ranged) hd << "Content-Range: bytes " << from << "-" << to_ << "/" << size << "\r\n";
                hd << "\r\n";
                if (!send_all(s, hd.str())) break;
                // Not all of it: the client can't trust this connection any more.
                if (r.method == "GET" && len && !file.send(s, from, len)) break;
                if (close_after) break;
                continue;
            }
        } else if (r.method == "PUT") {
            if (t.root || t.segs.size() < 2) {
                drain(); out = response(403, "Forbidden");
            } else if (t.litter) {
                if (!(chunked ? c.read_chunked([](const char*, size_t) { return true; })
                              : c.read_body(clen, [](const char*, size_t) { return true; }))) break;
                out = response(201, "Created");
            } else if (!files::parent_is_dir(t.place)) {
                drain(); out = response(409, "Conflict");
            } else {
                const bool existed = exists;
                // Into a file next to it first: an upload that stops (the Mac sleeps, the connection
                // drops) must leave the PC's file as it was, not emptied or half written.
                files::Upload file(t.place);
                auto write = [&](const char* p, size_t n) { file.write(p, n); return true; };
                if (!(chunked ? c.read_chunked(write) : c.read_body(clen, write))) break;
                if (file.commit()) out = existed ? response(204, "No Content") : response(201, "Created");
                else out = file.disk_full() ? response(507, "Insufficient Storage") : response(403, "Forbidden");
            }
        } else if (r.method == "DELETE") {
            drain();
            if (t.root || t.segs.size() < 2) out = response(403, "Forbidden");
            else if (t.litter) out = response(204, "No Content");
            else if (!exists) out = response(404, "Not Found");
            else out = files::remove(t.place) ? response(204, "No Content") : response(403, "Forbidden");
        } else if (r.method == "MKCOL") {
            drain();
            if (t.root || t.segs.size() < 2 || t.litter) out = response(403, "Forbidden");
            else if (exists) out = response(405, "Method Not Allowed");
            else if (!files::parent_is_dir(t.place)) out = response(409, "Conflict");
            else out = files::make_dir(t.place) ? response(201, "Created") : response(403, "Forbidden");
        } else if (r.method == "MOVE" || r.method == "COPY") {
            drain();
            Target d;
            bool overwrite = lower(r.header("overwrite")) != "f";
            if (t.root || t.segs.size() < 2 || !dest_target(r, token_, d) || d.root || d.segs.size() < 2) {
                out = response(403, "Forbidden");
            } else if (t.litter || d.litter) {
                out = response(201, "Created");
            } else if (!exists) {
                out = response(404, "Not Found");
            } else {
                // NTFS ignores case: renaming "photos" to "Photos" names the source itself, which the
                // overwrite below would delete before the rename.
                const bool same = files::same_file(t.place, d.place);
                const bool dest_existed = !same && files::taken(d.place);
                if (!same && dest_existed && !overwrite) {
                    out = response(412, "Precondition Failed");
                } else {
                    const bool done = r.method == "MOVE" ? files::move(t.place, d.place)   // same: a case-only rename, or nothing
                                                         : same || files::copy(t.place, d.place);
                    out = !done ? response(409, "Conflict") : same || dest_existed ? response(204, "No Content") : response(201, "Created");
                }
            }
        } else if (r.method == "PROPPATCH") {
            drain();
            std::string body = "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\"><D:response><D:href>" +
                               xml_escape(href) + "</D:href><D:propstat><D:prop/><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>";
            out = response(207, "Multi-Status", body, "application/xml; charset=utf-8");
        } else if (r.method == "LOCK") {
            drain();
            // Locks are advisory only (one user, one Mac); macOS needs class 2 to mount read-write.
            char tok[64];
            snprintf(tok, sizeof(tok), "opaquelocktoken:wsm-%08lx-%08lx", static_cast<unsigned long>(net::tick_ms() & 0xffffffff),
                     static_cast<unsigned long>(reinterpret_cast<uintptr_t>(&c) & 0xffffffff));
            std::string body = std::string("<?xml version=\"1.0\" encoding=\"utf-8\"?><D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>") +
                               "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope><D:depth>0</D:depth>" +
                               "<D:timeout>Second-3600</D:timeout><D:locktoken><D:href>" + tok + "</D:href></D:locktoken>" +
                               "</D:activelock></D:lockdiscovery></D:prop>";
            if (!exists && !t.root && !t.litter && t.segs.size() >= 2 && files::parent_is_dir(t.place))
                files::create_empty(t.place);   // LOCK on a new name creates it
            out = response(200, "OK", body, "application/xml; charset=utf-8", std::string("Lock-Token: <") + tok + ">\r\n");
        } else if (r.method == "UNLOCK") {
            drain();
            out = response(204, "No Content");
        } else {
            drain();
            out = response(405, "Method Not Allowed");
        }
        log_request(r, path.substr(pre.size()), out.substr(9, 3));
        if (!send_all(s, out) || close_after) break;
    }
}

std::string webdav_guest_path(const fs::path& host) {
#ifdef _WIN32
    // Empty for paths the share doesn't cover (\\server\share, \\?\ forms).
    const std::wstring w = host.wstring();
    if (w.size() < 3 || w[1] != L':' || (w[2] != L'\\' && w[2] != L'/')) return {};
    const wchar_t drive = static_cast<wchar_t>(std::towupper(w[0]));
    if (drive < L'A' || drive > L'Z') return {};
    std::string rest = files::narrow(w.substr(3));
    for (auto& c : rest) if (c == '\\') c = '/';
    while (!rest.empty() && rest.back() == '/') rest.pop_back();
    return "/" + std::string(1, static_cast<char>(drive)) + (rest.empty() ? "" : "/" + rest);
#else
    return files::guest_path(host, *files::shares());
#endif
}

} // namespace wsm::runtime
