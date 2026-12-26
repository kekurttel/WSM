// WebDAV share (~/Windows in macOS): requests that must never lose the user's files, and on Linux
// never reach outside the shared folders.
#include "wsm/webdav_server.hpp"

#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"

#ifndef _WIN32
#include "wsm/share_fs.hpp"

#include <algorithm>
#include <chrono>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace net = wsm::platform;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

const uint16_t kPort = 17499;
const std::string kToken = "test-token";

#ifndef _WIN32
fs::path home;   // this test's own home folder, the share "Home"
#endif

// "/test-token/C/Users/..." for a Windows path ("/test-token/Home/..." on Linux), each segment
// percent-encoded.
std::string url_for(const fs::path& p) {
    const auto u8 = p.u8string();
    const std::string s(u8.begin(), u8.end());
#ifdef _WIN32
    std::string out = "/" + kToken + "/" + std::string(1, s[0]);
    size_t i = 2;
#else
    std::string out = "/" + kToken + "/Home";
    size_t i = home.string().size();
#endif
    for (; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == static_cast<unsigned char>(fs::path::preferred_separator)) out += '/';
        else if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += static_cast<char>(c);
        else { char hex[4]; std::snprintf(hex, sizeof(hex), "%%%02X", c); out += hex; }
    }
    return out;
}

// Sends raw bytes; with close_early the connection ends without reading an answer.
std::string send_request(const std::string& raw, bool close_early = false) {
    const net::Socket s = net::connect_loopback(kPort);
    if (s == net::kInvalidSocket) return {};
    net::send_all(s, raw.data(), raw.size());
    std::string reply;
    if (!close_early) {
        char buf[4096];
        const long n = net::recv_some(s, buf, sizeof(buf));
        if (n > 0) reply.assign(buf, static_cast<size_t>(n));
    }
    net::close_socket(s);
    return reply;
}

std::string read_all(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

#ifndef _WIN32
// The whole answer, until the server closes.
std::string ask(const std::string& method, const std::string& url, const std::string& headers = {}, const std::string& body = {}) {
    const net::Socket s = net::connect_loopback(kPort, 20000);
    if (s == net::kInvalidSocket) return {};
    std::string raw = method + " " + url + " HTTP/1.1\r\nHost: x\r\n" + headers;
    if (headers.find("Transfer-Encoding") == std::string::npos) raw += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    raw += "Connection: close\r\n\r\n";
    net::send_all(s, raw.data(), raw.size());
    net::send_all(s, body.data(), body.size());
    std::string reply;
    std::vector<char> buf(1 << 18);
    for (long n; (n = net::recv_some(s, buf.data(), buf.size())) > 0;) reply.append(buf.data(), static_cast<size_t>(n));
    net::close_socket(s);
    return reply;
}
int code(const std::string& reply) { return reply.size() > 12 ? std::atoi(reply.c_str() + 9) : 0; }
std::string body_of(const std::string& reply) {
    const size_t at = reply.find("\r\n\r\n");
    if (at == std::string::npos) return {};
    std::string b = reply.substr(at + 4);
    if (reply.find("Transfer-Encoding: chunked") > at) return b;
    std::string out;
    for (size_t i = 0; i < b.size();) {
        const size_t nl = b.find("\r\n", i);
        if (nl == std::string::npos) return "bad chunk";
        const size_t n = std::stoul(b.substr(i, nl - i), nullptr, 16);
        if (n == 0) return out;
        out += b.substr(nl + 2, n);
        i = nl + 2 + n + 2;
    }
    return "no last chunk";
}
std::string to(const std::string& url) { return "Destination: http://10.0.2.2:17422" + url + "\r\n"; }
void write(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}
bool lists(const std::string& listing, const std::string& name) {
    return listing.find("<D:displayname>" + name + "</D:displayname>") != std::string::npos;
}

void linux_tests(const fs::path& outside) {
    const std::string root = "/" + kToken + "/";
    const std::string h = root + "Home";
    const std::string d1 = "Depth: 1\r\n";

    // ---- what is shared
    check(lists(body_of(ask("PROPFIND", root, d1)), "Home"), "the share's top lists Home");
    check(code(ask("PROPFIND", root + "etc/", d1)) == 404, "a system folder is not a share");
    check(code(ask("GET", "/wrong-token/Home/a")) == 404, "a wrong token answers 404");
    write(home / "Documents" / "x y.txt", "doc");
    write(home / ".bashrc", "rc");
    const std::string secrets[] = {".ssh/id_ed25519", ".gnupg/private.key", ".local/share/keyrings/login.keyring",
                                   ".local/share/wsm/runtime/config/share-token"};
    for (const auto& s : secrets) write(home / s, "secret");
    write(home / "backup" / ".ssh" / "id_rsa", "secret");
    std::string l = body_of(ask("PROPFIND", h, d1));
    check(lists(l, "Documents") && lists(l, ".bashrc"), "Home lists its folders and files");
    check(!lists(l, ".ssh") && !lists(l, ".gnupg"), "Home's listing leaves key folders out");
    check(!lists(body_of(ask("PROPFIND", h + "/.local/share", d1)), "keyrings"), "the keyring folder isn't listed");
    check(!lists(body_of(ask("PROPFIND", h + "/.local/share/wsm", d1)), "runtime"), "WSM's runtime folder isn't listed");
    check(lists(body_of(ask("PROPFIND", h + "/Documents/", d1)), "x y.txt") &&
          ask("PROPFIND", h + "/Documents/", d1).find("/Home/Documents/x%20y.txt</D:href>") != std::string::npos,
          "a listing's links are percent-encoded");

    // ---- key folders can't be read, written, replaced, moved away or deleted
    for (const auto& s : secrets) {
        const std::string u = url_for(home / s);
        bool ok = code(ask("GET", u)) == 404 && code(ask("PROPFIND", u)) == 404 && code(ask("PUT", u, {}, "evil")) >= 400 &&
                  code(ask("DELETE", u)) >= 400 && code(ask("MOVE", u, to(h + "/stolen"))) >= 400 &&
                  code(ask("COPY", u, to(h + "/stolen"))) >= 400 && !fs::exists(home / "stolen");
        ok = ok && code(ask("MOVE", h + "/.bashrc", to(u))) >= 400;
        check(ok && read_all(home / s) == "secret", ("no way in: " + s).c_str());
    }
    check(code(ask("GET", h + "/.SSH/id_ed25519")) == 404, "a key folder in capitals isn't found either");
    check(code(ask("GET", h + "/backup/.ssh/id_rsa")) == 404, "a copy of a key folder is hidden too");
    check(code(ask("DELETE", h + "/.local")) == 403 && fs::exists(home / secrets[2]), "a folder above the keyrings can't be deleted");
    check(code(ask("MOVE", h + "/.local", to(h + "/seen"))) == 409 && fs::exists(home / secrets[2]), "nor moved to another name");
    check(code(ask("COPY", h + "/.local", to(h + "/copied"))) == 201 && fs::exists(home / "copied/share/wsm") &&
          !fs::exists(home / "copied/share/keyrings") && !fs::exists(home / "copied/share/wsm/runtime"),
          "a copy of it leaves the hidden folders out");
    fs::remove_all(home / ".gnupg");
    check(code(ask("MKCOL", h + "/.gnupg")) == 403 && !fs::exists(home / ".gnupg"), "a key folder can't be created");
    check(code(ask("DELETE", h)) == 403 && code(ask("DELETE", root)) == 403 && fs::exists(home), "a share can't be deleted");

    // ---- no path leads out of the share
    write(outside / "secret.txt", "outside");
    for (const char* p : {"/../outside/secret.txt", "/%2e%2e/outside/secret.txt", "/Documents/..%2f..%2foutside%2fsecret.txt",
                          "/Documents/%2e%2e/%2e%2e/outside/secret.txt", "/..%5coutside", "/x%00y"})
        check(code(ask("GET", h + p)) == 404, (std::string("traversal blocked: ") + p).c_str());
    check(code(ask("PUT", h + "/Documents/%2e%2e/%2e%2e/outside/new.txt", {}, "x")) >= 400 && !fs::exists(outside / "new.txt"),
          "no upload through ..");
    check(code(ask("MOVE", h + "/.bashrc", to(h + "/%2e%2e/outside/new.txt"))) == 403 && fs::exists(home / ".bashrc"), "no move through ..");
    fs::create_symlink("/etc/passwd", home / "abs-link");
    fs::create_symlink("../outside/secret.txt", home / "rel-link");
    fs::create_directory_symlink(outside, home / "dir-link");
    fs::create_directory_symlink(home / ".ssh", home / "ssh-link");
    fs::create_symlink("../outside/missing.txt", home / "dangling");
    l = body_of(ask("PROPFIND", h, d1));
    for (const char* n : {"abs-link", "rel-link", "dir-link", "ssh-link", "dangling"}) {
        check(!lists(l, n) && code(ask("GET", h + "/" + n)) == 404, (std::string("symlink out of the share: ") + n).c_str());
        check(code(ask("PUT", h + "/" + n, {}, "evil")) >= 400 && fs::is_symlink(home / n), "  and no upload through it");
    }
    check(code(ask("GET", h + "/dir-link/secret.txt")) == 404 && code(ask("PUT", h + "/dir-link/new.txt", {}, "x")) >= 400 &&
          code(ask("MKCOL", h + "/dir-link/new")) >= 400 && code(ask("DELETE", h + "/dir-link/secret.txt")) >= 400 &&
          code(ask("LOCK", h + "/dir-link/locked.txt")) == 200 && !fs::exists(outside / "locked.txt") &&
          read_all(outside / "secret.txt") == "outside" && !fs::exists(outside / "new.txt"),
          "nothing goes through a folder link out of the share");
    // Links that stay inside are ordinary files and folders to macOS.
    fs::create_symlink("Documents/x y.txt", home / "in-rel");
    fs::create_directory_symlink(home / "Documents", home / "in-abs");
    fs::create_directory_symlink("..", home / "Documents" / "loop");
    l = body_of(ask("PROPFIND", h, d1));
    check(lists(l, "in-rel") && lists(l, "in-abs"), "links inside the share are listed");
    check(body_of(ask("GET", h + "/in-rel")) == "doc" && body_of(ask("GET", h + "/in-abs/x%20y.txt")) == "doc", "and lead to their files");
    check(!lists(body_of(ask("PROPFIND", h + "/Documents", d1)), "loop"), "a link to a folder above it isn't listed");
    check(code(ask("PUT", h + "/in-rel", {}, "doc2")) == 204 && fs::is_symlink(home / "in-rel") &&
          read_all(home / "Documents" / "x y.txt") == "doc2", "an upload to a link changes the file it leads to");
    check(code(ask("DELETE", h + "/in-abs")) == 204 && fs::exists(home / "Documents" / "x y.txt"), "deleting a link keeps what it leads to");

    // ---- names
    const std::string nfc = "Caf\xC3\xA9.txt", nfd = "Cafe\xCC\x81.txt";
    write(home / nfc, "accent");
    check(body_of(ask("GET", url_for(home / nfd))) == "accent", "a decomposed name (macOS) finds the composed file (Linux)");
    check(code(ask("PUT", url_for(home / nfd), {}, "accent2")) == 204 && read_all(home / nfc) == "accent2" && !fs::exists(home / nfd),
          "an upload under the decomposed name replaces that file");
    const std::string ko_nfd = "\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB.txt", ko_nfc = "\xED\x95\x9C.txt";
    check(code(ask("PUT", url_for(home / ko_nfd), {}, "ko")) == 201 && fs::exists(home / ko_nfc), "a new file gets the composed name");
    write(home / ("on-disk-" + nfd), "nfd");
    check(body_of(ask("GET", url_for(home / ("on-disk-" + nfc)))) == "nfd", "a composed name finds a decomposed file");
    check(code(ask("DELETE", url_for(home / nfd))) == 204 && !fs::exists(home / nfc), "a delete finds it too");
    write(home / "README", "upper");
    check(body_of(ask("GET", h + "/readme")) == "upper", "reading finds the only name in another case");
    check(code(ask("LOCK", h + "/readme")) == 200 && !fs::exists(home / "readme"), "a lock on it makes no empty file");
    check(code(ask("DELETE", h + "/readme")) == 404 && fs::exists(home / "README"), "deleting needs the exact name");
    check(code(ask("PUT", h + "/readme", {}, "lower")) == 201 && read_all(home / "README") == "upper" && read_all(home / "readme") == "lower",
          "writing never replaces a file whose name differs in case");
    const std::string odd = "a:b*c?\\\"<>|&.txt";
    check(code(ask("PUT", url_for(home / odd), {}, "odd")) == 201 && body_of(ask("GET", url_for(home / odd))) == "odd",
          "names Windows forbids work on Linux");
    check(ask("PROPFIND", h, d1).find("&lt;&gt;|&amp;.txt") != std::string::npos, "and are escaped in a listing");
    write(home / "bad-\xFF-name", "x");
    write(home / "ctl-\n-name", "x");
    l = body_of(ask("PROPFIND", h, d1));
    check(l.find("bad-") == std::string::npos && l.find("ctl-") == std::string::npos, "names macOS can't be told are left out");
    check(code(ask("PUT", h + "/._x.txt", {}, "ad")) == 201 && code(ask("PUT", h + "/.DS_Store", {}, "ds")) == 201 &&
          !fs::exists(home / "._x.txt") && !fs::exists(home / ".DS_Store") && body_of(ask("GET", h + "/._x.txt")) == "ad",
          "macOS's own files stay in memory");

    // ---- files keep what they are
    write(home / "script.sh", "#!/bin/sh");
    ::chmod((home / "script.sh").c_str(), 0700);
    struct stat st {};
    check(code(ask("PUT", h + "/script.sh", {}, "new")) == 204 && ::stat((home / "script.sh").c_str(), &st) == 0 &&
          (st.st_mode & 0777) == 0700, "an upload keeps the file's permissions");
    ::mkfifo((home / "pipe").c_str(), 0600);
    check(code(ask("GET", h + "/pipe")) == 404 && !lists(body_of(ask("PROPFIND", h, d1)), "pipe"), "a named pipe isn't a file for macOS");
    check(code(ask("PUT", h + "/pipe", {}, "x")) == 403, "and isn't replaced by one");
    write(home / "one" / "f", "1");
    write(home / "two" / "g", "2");
    check(code(ask("MOVE", h + "/one", to(h + "/two") + "Overwrite: F\r\n")) == 412 && fs::exists(home / "two" / "g"), "Overwrite: F keeps the target");
    check(code(ask("MOVE", h + "/one", to(h + "/one/deeper"))) == 409 && fs::exists(home / "one" / "f"), "a folder can't move into itself");
    check(code(ask("MOVE", h + "/one/f", to(h + "/one"))) == 409 && fs::exists(home / "one" / "f"), "a file can't replace its own folder");
    check(code(ask("MOVE", h + "/one", to(h + "/two"))) == 204 && fs::exists(home / "two" / "f") && !fs::exists(home / "two" / "g"),
          "a folder replaces a folder");
    fs::create_hard_link(home / "two" / "f", home / "two" / "f2");
    check(code(ask("MOVE", h + "/two/f", to(h + "/two/f2"))) == 204 && !fs::exists(home / "two" / "f") && read_all(home / "two" / "f2") == "1",
          "a move over another name of the same file leaves one");
    check(code(ask("COPY", h + "/two", to(h + "/three"))) == 201 && read_all(home / "three" / "f2") == "1", "a folder copy");
    check(code(ask("DELETE", h + "/three")) == 204 && !fs::exists(home / "three"), "a folder delete");
    for (const auto& e : fs::directory_iterator(home))
        check(e.path().filename().string().rfind(".wsm-upload", 0) != 0, "no temporary file left");

    // ---- large files and folders
    std::string big(40u << 20, '\0');
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>((i * 2654435761u) >> 24);
    check(code(ask("PUT", h + "/big.bin", {}, big)) == 201 && read_all(home / "big.bin") == big, "a 40 MB upload");
    check(body_of(ask("GET", h + "/big.bin")) == big, "a 40 MB download");
    check(body_of(ask("GET", h + "/big.bin", "Range: bytes=33333333-33334332\r\n")) == big.substr(33333333, 1000), "a range of it");
    check(code(ask("PUT", h + "/chunked.txt", "Transfer-Encoding: chunked\r\n", "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n")) == 201 &&
          read_all(home / "chunked.txt") == "hello world", "a chunked upload");
    fs::create_directories(home / "many");
    for (int i = 0; i < 5000; ++i) std::ofstream(home / "many" / ("file " + std::to_string(i)));
    const auto t0 = std::chrono::steady_clock::now();
    const std::string many = ask("PROPFIND", h + "/many", d1);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    l = body_of(many);
    size_t n = 0;
    for (size_t at = 0; (at = l.find("<D:response>", at)) != std::string::npos; ++at) ++n;
    std::printf("     5000 entries in %lld ms\n", static_cast<long long>(ms));
    check(n == 5001 && l.size() > 16 && l.substr(l.size() - 16) == "</D:multistatus>", "a folder of 5000 files lists all");
    check(many.find("Transfer-Encoding: chunked") != std::string::npos, "its listing is sent in pieces");

    // ---- host path -> path in the share
    using wsm::runtime::webdav_guest_path;
    fs::create_directory_symlink(home / "Documents", outside / "way-in");
    check(webdav_guest_path(home / "Documents" / "x y.txt") == "/Home/Documents/x y.txt", "guest path of a file");
    check(webdav_guest_path(home / "Documents/") == "/Home/Documents" && webdav_guest_path(home) == "/Home", "guest path of a folder");
    check(webdav_guest_path(outside / "way-in" / "x y.txt") == "/Home/Documents/x y.txt", "guest path through a link into the share");
    check(webdav_guest_path("/etc/passwd").empty() && webdav_guest_path(outside / "secret.txt").empty() &&
          webdav_guest_path(home / "rel-link").empty() && webdav_guest_path(home / secrets[0]).empty() &&
          webdav_guest_path(home / "missing").empty() && webdav_guest_path("Documents").empty() && webdav_guest_path("").empty(),
          "no guest path for what isn't shared");
    fs::path near = home;
    near += "-other";
    write(near / "f", "x");
    check(webdav_guest_path(near / "f").empty(), "a folder whose name starts like the home folder's isn't in it");

    // ---- only the folders the user chose
    {
        using wsm::services::share::chosen_folders;
        const auto chosen = chosen_folders("# mine\n~/Documents\r\n\n  /srv/x/  \nrelative\n", home);
        check(chosen.size() == 2 && chosen[0] == home / "Documents" && chosen[1] == fs::path("/srv/x/"), "the list of chosen folders");
        const fs::path list = home / ".local/share/wsm/runtime/config/share-folders.txt";
        write(list, "~/Documents/\n");
        const std::string top = body_of(ask("PROPFIND", root, d1));
        check(lists(top, "Documents") && !lists(top, "Home"), "only the chosen folder is listed");
        check(code(ask("GET", root + "Documents/x%20y.txt")) == 200, "a file in a chosen folder");
        check(code(ask("GET", h + "/Documents/x%20y.txt")) == 404 && code(ask("GET", root + "Documents/../.ssh/id")) != 200,
              "nothing outside the chosen folders");
        check(webdav_guest_path(home / "Documents" / "x y.txt") == "/Documents/x y.txt" && webdav_guest_path(home).empty(),
              "guest path in a chosen folder");
        write(list, "");
        check(!lists(body_of(ask("PROPFIND", root, d1)), "Documents") && code(ask("GET", root + "Documents/x%20y.txt")) == 404,
              "an empty list shares nothing");
        fs::remove(list);
        check(lists(body_of(ask("PROPFIND", root, d1)), "Home"), "without a list the home folder is shared");
    }

    // ---- which drives are shared
    const std::string mounts =
        "30 1 0:27 /@ / rw - btrfs /dev/nvme0n1p5 rw\n"
        "31 30 0:27 /@home /home rw - btrfs /dev/nvme0n1p5 rw\n"
        "32 30 0:5 / /dev rw - devtmpfs dev rw\n"
        "33 30 259:1 / /boot rw - vfat /dev/nvme0n1p1 rw\n"
        "40 30 8:1 / /run/media/kim/My\\040Disk rw,nosuid shared:5 - exfat /dev/sda1 rw\n"
        "41 30 8:2 / /run/media/other/Theirs rw - ext4 /dev/sda2 rw\n"
        "42 30 8:3 / /mnt/data rw - ext4 /dev/sda3 rw\n"
        "43 30 0:27 / /mnt/btrfs-top rw - btrfs /dev/nvme0n1p5 rw\n"
        "44 30 0:27 /@games /mnt/games rw - btrfs /dev/nvme0n1p5 rw\n"
        "45 30 0:60 / /mnt/nas rw - nfs4 nas:/ rw\n"
        "46 30 0:61 / /mnt/tmp rw - tmpfs tmpfs rw\n"
        "47 30 8:4 / /media/kim/USB rw - vfat /dev/sdb1 rw\n"
        "48 30 8:5 / /mnt/data/deeper rw - ext4 /dev/sdb2 rw\n"
        "49 30 259:1 / /mnt/esp rw - vfat /dev/nvme0n1p1 rw\n";
    const auto v = wsm::services::share::data_volumes(mounts, "kim", "/home/kim");
    const std::vector<fs::path> want = {"/media/kim/USB", "/mnt/data", "/mnt/games", "/run/media/kim/My Disk"};
    check(v == want, "data volumes: removable and /mnt drives, never the system's, another user's or the network's");
}
#endif
} // namespace

int main() {
#ifdef _WIN32
    const fs::path dir = fs::temp_directory_path() / ("wsm-webdav-tests-" + std::to_string(GetCurrentProcessId()));
#else
    const fs::path base = fs::canonical(fs::temp_directory_path()) / ("wsm-webdav-tests-" + std::to_string(::getpid()));
    home = base / "home";
    ::setenv("HOME", home.c_str(), 1);
    for (const char* v : {"XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME"}) ::unsetenv(v);
    ::setenv("WSM_ROOT", (home / ".local/share/wsm").c_str(), 1);
    const fs::path dir = home / "dir";
#endif
    fs::remove_all(dir);
    fs::create_directories(dir);

    wsm::runtime::WebDavServer server(kPort, kToken);
    std::string err;
    if (!server.start(err)) { std::printf("FAIL server: %s\n", err.c_str()); return 1; }

    {   // Finder renames "photos" to "Photos": NTFS sees one folder, which must survive.
        fs::create_directories(dir / "photos");
        std::ofstream(dir / "photos" / "a.txt") << "keep me";
        std::string reply = send_request("MOVE " + url_for(dir / "photos") + " HTTP/1.1\r\nHost: x\r\n"
                                         "Destination: http://x" + url_for(dir / "Photos") + "\r\nConnection: close\r\n\r\n");
        check(read_all(dir / "Photos" / "a.txt") == "keep me", "case-only rename keeps the folder's files");
        bool renamed = false;
        for (const auto& e : fs::directory_iterator(dir)) renamed |= e.path().filename() == L"Photos";
        check(renamed, "case-only rename changes the name's case");
        check(reply.rfind("HTTP/1.1 2", 0) == 0, "case-only rename answers 2xx");
    }
    {   // A MOVE onto its own path changes nothing.
        std::ofstream(dir / "same.txt") << "same";
        send_request("MOVE " + url_for(dir / "same.txt") + " HTTP/1.1\r\nHost: x\r\n"
                     "Destination: http://x" + url_for(dir / "same.txt") + "\r\nConnection: close\r\n\r\n");
        check(read_all(dir / "same.txt") == "same", "MOVE onto itself keeps the file");
    }
    {   // An upload that stops halfway leaves the Windows file as it was.
        std::ofstream(dir / "doc.txt") << "original";
        send_request("PUT " + url_for(dir / "doc.txt") + " HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\npartial", true);
        for (int i = 0; i < 50 && read_all(dir / "doc.txt") != "original"; ++i) net::sleep_ms(100);
        net::sleep_ms(500);
        check(read_all(dir / "doc.txt") == "original", "interrupted PUT keeps the old file");
        size_t left = 0;
        for (const auto& e : fs::directory_iterator(dir)) left += e.path().filename() != L"doc.txt" &&
                                                                 e.path().filename().wstring().find(L"doc.txt") != std::wstring::npos;
        check(left == 0, "interrupted PUT leaves no partial file");
    }
    {   // A complete upload replaces the file.
        std::string reply = send_request("PUT " + url_for(dir / "doc.txt") + " HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n"
                                         "Connection: close\r\n\r\nnew");
        check(read_all(dir / "doc.txt") == "new", "complete PUT replaces the file");
        check(reply.rfind("HTTP/1.1 204", 0) == 0, "complete PUT over a file answers 204");
    }

    {   // A range that starts past the end: 416, never a Content-Length that wrapped around.
        std::ofstream(dir / "small.txt") << std::string(100, 'x');
        std::string reply = send_request("GET " + url_for(dir / "small.txt") + " HTTP/1.1\r\nHost: x\r\nRange: bytes=500-\r\n"
                                         "Connection: close\r\n\r\n");
        check(reply.rfind("HTTP/1.1 416", 0) == 0, "range past the end answers 416");
        check(reply.find("Content-Range: bytes */100") != std::string::npos, "416 names the file size");
        // A reversed range is ignored: the whole file, 200.
        reply = send_request("GET " + url_for(dir / "small.txt") + " HTTP/1.1\r\nHost: x\r\nRange: bytes=50-10\r\n"
                             "Connection: close\r\n\r\n");
        check(reply.rfind("HTTP/1.1 200", 0) == 0 && reply.find("Content-Length: 100\r\n") != std::string::npos,
              "reversed range sends the whole file");
        // A normal range still works.
        reply = send_request("GET " + url_for(dir / "small.txt") + " HTTP/1.1\r\nHost: x\r\nRange: bytes=10-19\r\n"
                             "Connection: close\r\n\r\n");
        check(reply.rfind("HTTP/1.1 206", 0) == 0 && reply.find("Content-Length: 10\r\n") != std::string::npos,
              "range inside the file answers 206 with its length");
    }

#ifndef _WIN32
    linux_tests(base / "outside");
    server.set_enabled(false);
    check(code(ask("GET", "/" + kToken + "/Home/Documents/x%20y.txt")) == 403, "a share that is off answers 403");
    const net::Socket idle = net::connect_loopback(kPort);
    net::sleep_ms(100);
    const uint64_t before = net::tick_ms();
    server.stop();
    check(net::tick_ms() - before < 5000, "stop() doesn't wait for an idle connection");
    net::close_socket(idle);
#endif
    server.stop();
    std::error_code ec;
    fs::remove_all(dir, ec);
#ifndef _WIN32
    fs::remove_all(base, ec);
#endif
    std::printf(failures ? "%d failed\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
