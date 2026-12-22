// Updates on a Linux host: reading a release, checking and replacing an AppImage, and the HTTPS
// client against a server of the test's own (python3 and openssl; without them that part is skipped).
#include "wsm/updater.hpp"
#include "wsm/version.hpp"

#include "wsm/platform/dirs.hpp"
#include "wsm/platform/http.hpp"
#include "wsm/platform/process.hpp"
#include "wsm/platform/system.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace wsm::runtime;
namespace platform = wsm::platform;

namespace wsm::platform {
HttpResult https_get_trusting(const std::string&, const std::vector<std::string>&, const std::filesystem::path&, uint64_t, const std::string&);
}

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::cerr << "Failed at line " << __LINE__ << ": " #x "\n"; ++failures; } } while (0)

static void write(const fs::path& p, const std::string& text) { std::ofstream(p, std::ios::binary) << text; }
static size_t files_in(const fs::path& dir) { return static_cast<size_t>(std::distance(fs::directory_iterator(dir), fs::directory_iterator())); }

// As api.github.com writes it: the uploader has a "url" of its own inside the asset.
static std::string asset(const std::string& name, uint64_t size, const std::string& digest) {
    return "{\"url\":\"https://api.github.com/repos/mxhm11cr/WSM/releases/assets/1\",\"id\":1,\"name\":\"" + name +
           "\",\"label\":\"\",\"uploader\":{\"login\":\"x\",\"url\":\"https://api.github.com/users/x\",\"html_url\":\"https://github.com/x\"},"
           "\"content_type\":\"application/octet-stream\",\"state\":\"uploaded\",\"size\":" + std::to_string(size) + ",\"digest\":" +
           (digest.empty() ? "null" : "\"sha256:" + digest + "\"") + ",\"download_count\":3,"
           "\"browser_download_url\":\"https://github.com/mxhm11cr/WSM/releases/download/v9.1.0/" + name + "\"}";
}
static std::string release(const std::string& tag, const std::string& assets) {
    return "{\"url\":\"https://api.github.com/repos/mxhm11cr/WSM/releases/5\",\"html_url\":\"https://github.com/mxhm11cr/WSM/releases/tag/" + tag +
           "\",\"id\":5,\"author\":{\"login\":\"x\",\"url\":\"https://api.github.com/users/x\"},\"tag_name\":\"" + tag + "\",\"name\":\"WSM\","
           "\"assets\":[" + assets + "],\"body\":\"notes \\\"quoted\\\"\"}";
}

static void test_release_json() {
    const std::string sum(64, 'a'), other(64, 'b');
    const std::string json = release("v9.1.0", asset("WSM-Setup-9.1.0.exe", 111, other) + "," + asset("WSM-9.1.0-aarch64.AppImage", 5, other) + "," +
                                               asset("WSM-9.1.0-x86_64.AppImage", 222, sum) + "," + asset("WSM-9.1.0-x86_64.AppImage.zsync", 3, other));
    ReleaseAsset a = find_release_asset(json, "", "-x86_64.AppImage");
    CHECK(a.url == "https://github.com/mxhm11cr/WSM/releases/download/v9.1.0/WSM-9.1.0-x86_64.AppImage" && a.size == 222 && a.sha256 == sum);
    a = find_release_asset(json, "WSM-Setup-", ".exe");
    CHECK(a.size == 111 && a.sha256 == other);
    // One without a digest doesn't take its neighbour's.
    a = find_release_asset(release("v1", asset("A-x86_64.AppImage", 7, "") + "," + asset("B.exe", 8, other)), "", "-x86_64.AppImage");
    CHECK(a.size == 7 && a.sha256.empty());
    a = find_release_asset(release("v1", asset("B.exe", 8, other) + "," + asset("A-x86_64.AppImage", 7, "")), "", "-x86_64.AppImage");
    CHECK(a.size == 7 && a.sha256.empty());
    CHECK(find_release_asset(release("v1", ""), "", "-x86_64.AppImage").url.empty());
    CHECK(find_release_asset("", "", ".exe").url.empty());
    CHECK(find_release_asset("{\"browser_download_url\":\"http://github.com/x/A-x86_64.AppImage\"}", "", "-x86_64.AppImage").url.empty());
    CHECK(find_release_asset("{\"browser_download_url\":\"https://github.com.evil.example/A-x86_64.AppImage\"}", "", "-x86_64.AppImage").url.empty());
    CHECK(compare_versions("v0.10.1", "0.9.9") == 1 && compare_versions("0.2.9", "0.2.9") == 0 && compare_versions("0.2.9", "0.2.10") == -1);
}

static void test_updater(const fs::path& tmp) {
    const fs::path root = tmp / "root";
    fs::create_directories(root / "runtime/config");
    ::unsetenv("APPIMAGE");
    ::unsetenv("APPDIR");
    const std::string newer = release("v9.1.0", asset("WSM-9.1.0-x86_64.AppImage", 222, std::string(64, 'a')));
    {
        // A distribution's package: WSM says what is out and where, and changes nothing.
        Updater u(root.string());
        CHECK(u.state().current == wsm::kWsmVersion && !u.state().available && u.state().checked_at == 0);
        u.finish_check(true, newer, "");
        const UpdateState s = u.state();
        CHECK(s.available && s.latest == "9.1.0" && !s.self_update && !s.checking && s.checked_at > 0 && !s.winget);
        CHECK(s.page == "https://github.com/mxhm11cr/WSM/releases/tag/v9.1.0");
        const std::string json = u.state_json();
        for (const char* part : {"\"current\":\"", "\"latest\":\"9.1.0\"", "\"available\":true", "\"checking\":false", "\"installing\":false",
                                 "\"automatic\":false", "\"winget\":false", "\"checked_at\":", "\"error\":\"\"", "\"self_update\":false",
                                 "\"page\":\"https://github.com/mxhm11cr/WSM/releases/tag/v9.1.0\"", "\"restart_needed\":false"})
            CHECK(json.find(part) != std::string::npos);
        std::string error;
        CHECK(!u.install(error) && error.find("package manager") != std::string::npos && error.find(s.page) != std::string::npos);
        CHECK(!u.state().installing);
        u.set_automatic(true);
        u.tick(true);                                   // nothing to install by itself, and checked just now
        CHECK(!u.state().installing && !u.state().checking && u.state().error.empty());
        u.finish_check(false, "", "GitHub answered with HTTP 403.");
        CHECK(u.state().error == "GitHub answered with HTTP 403." && u.state().available);
        u.finish_check(true, release(std::string("v") + wsm::kWsmVersion, ""), "");
        CHECK(!u.state().available && u.state().error.empty());
        CHECK(!u.install(error) && error == "WSM is up to date.");
        u.finish_check(true, release("v9.2.0", ""), "");   // released without any file for this PC
        CHECK(u.state().available && !u.state().self_update);
        // A page elsewhere is never passed on.
        u.finish_check(true, "{\"tag_name\":\"v9.3.0\",\"html_url\":\"https://evil.example/x\"}", "");
        CHECK(u.state().page == "https://github.com/mxhm11cr/WSM/releases/latest");
        u.finish_check(true, "not json", "");
        CHECK(!u.state().available && u.state().latest.empty());
    }
    {
        Updater again(root.string());                    // both survive a restart
        CHECK(again.state().automatic && again.state().checked_at > 0);
        again.set_automatic(false);
        CHECK(!fs::exists(root / "runtime/config/auto-update"));
    }

    // $APPIMAGE counts only for a program inside that AppImage's own mount.
    const fs::path image = tmp / "WSM.AppImage";
    write(image, std::string("\x7f" "ELF\x02\x01\x01\x00" "AI\x02", 11) + "old");
    ::setenv("APPIMAGE", image.c_str(), 1);
    CHECK(running_appimage().empty());
    ::setenv("APPDIR", (tmp / "elsewhere").c_str(), 1);
    CHECK(running_appimage().empty());
    ::setenv("APPDIR", "/", 1);
    CHECK(running_appimage().empty());
    ::setenv("APPDIR", platform::executable_path().parent_path().c_str(), 1);
    CHECK(running_appimage() == fs::canonical(image));
    {
        Updater u(root.string());
        u.finish_check(true, newer, "");
        CHECK(u.state().self_update);
        u.finish_check(true, release("v9.1.0", asset("WSM-9.1.0-x86_64.AppImage", 222, "")), "");
        CHECK(u.state().available && !u.state().self_update);   // no published checksum
    }
    write(tmp / "not-an-image", "#!/bin/sh\n");
    ::setenv("APPIMAGE", (tmp / "not-an-image").c_str(), 1);
    CHECK(running_appimage().empty());
    ::unsetenv("APPIMAGE");
    ::unsetenv("APPDIR");
}

static void test_replace(const fs::path& tmp) {
    const fs::path dir = tmp / "apps", target = dir / "WSM.AppImage", fresh = dir / ".WSM.AppImage.update";
    fs::create_directories(dir);
    const std::string magic("\x7f" "ELF\x02\x01\x01\x00" "AI\x02", 11), old_text = magic + "old", new_text = magic + "the new one";
    write(target, old_text);
    ::chmod(target.c_str(), 0750);
    std::string sum, error;
    write(tmp / "sum", new_text);
    CHECK(platform::sha256_file(tmp / "sum", sum) && sum.size() == 64);

    auto refused = [&](const std::string& content, uint64_t size, const std::string& digest, const char* why) {
        write(fresh, content);
        const bool ok = replace_appimage(target, fresh, size, digest, error);
        return !ok && error.find(why) != std::string::npos && platform::read_text(target.string()) == old_text && !fs::exists(fresh);
    };
    CHECK(refused(new_text, new_text.size() + 1, sum, "incomplete"));
    CHECK(refused(new_text + "x", 0, sum, "checksum"));
    CHECK(refused(new_text, new_text.size(), "", "no published checksum"));
    std::string script_sum;
    write(tmp / "script", "#!/bin/sh\necho no\n");
    CHECK(platform::sha256_file(tmp / "script", script_sum));
    CHECK(refused("#!/bin/sh\necho no\n", 0, script_sum, "isn't an AppImage"));
    CHECK(!replace_appimage(target, dir / "missing", 5, sum, error) && !error.empty());

    std::ifstream running(target, std::ios::binary);      // WSM itself still reads the old one
    write(fresh, new_text);
    std::string upper = sum;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    CHECK(replace_appimage(target, fresh, new_text.size(), upper, error) && error.empty());
    CHECK(platform::read_text(target.string()) == new_text && files_in(dir) == 1);
    struct stat st {};
    CHECK(::stat(target.c_str(), &st) == 0 && (st.st_mode & 0777) == 0750);
    CHECK(std::string(std::istreambuf_iterator<char>(running), {}) == old_text);
}

static void test_sha256(const fs::path& tmp) {
    std::string hex;
    write(tmp / "abc", "abc");
    CHECK(platform::sha256_file(tmp / "abc", hex) && hex == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    write(tmp / "empty", "");
    CHECK(platform::sha256_file(tmp / "empty", hex) && hex == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(!platform::sha256_file(tmp / "missing", hex) && hex.empty() && !platform::sha256_file(tmp, hex));
}

static const char* kServer = R"PY(
import http.server, ssl, sys
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def reply(self, code, body, headers=(), length=None):
        self.send_response(code)
        for k, v in headers: self.send_header(k, v)
        self.send_header("Content-Length", str(len(body) if length is None else length))
        self.end_headers()
        try: self.wfile.write(body)
        except OSError: pass
    def do_GET(self):
        p = self.path
        if p == "/ok": self.reply(200, b"hello")
        elif p == "/big": self.reply(200, b"x" * 3000000)
        elif p == "/headers": self.reply(200, (self.headers.get("User-Agent", "") + "|" + self.headers.get("Accept", "") + "|" + str(self.headers.get("Evil"))).encode())
        elif p == "/redirect": self.reply(302, b"moved", [("Location", "/ok")])
        elif p == "/to-http": self.reply(302, b"moved", [("Location", "http://127.0.0.1:%d/ok" % self.server.server_port)])
        elif p == "/to-file": self.reply(302, b"moved", [("Location", "file:///etc/hostname")])
        elif p == "/loop": self.reply(302, b"moved", [("Location", "/loop")])
        elif p == "/short": self.reply(200, b"cut", length=100)
        elif p == "/limit": self.reply(403, b"rate limit")
        else: self.reply(404, b"no such page")
s = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
c.load_cert_chain(sys.argv[1], sys.argv[2])
s.socket = c.wrap_socket(s.socket, server_side=True)
print(s.server_port, flush=True)
s.serve_forever()
)PY";

static void test_https(const fs::path& tmp) {
    for (const char* v : {"https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"}) ::unsetenv(v);
    // Never anything but https, before any connection is made.
    for (const char* url : {"http://127.0.0.1:1/x", "file:///etc/hostname", "ftp://x/", "", "HTTPS//x"}) {
        const auto r = platform::https_get(url);
        CHECK(!r.ok && r.status == 0 && !r.error.empty() && r.body.empty());
    }
    const auto refused = platform::https_get("https://127.0.0.1:1/x", {}, tmp / "refused");
    CHECK(!refused.ok && refused.status == 0 && !refused.error.empty() && !fs::exists(tmp / "refused"));

    const fs::path dir = tmp / "https";
    fs::create_directories(dir / "out");
    const std::string cert = (dir / "cert.pem").string(), key = (dir / "key.pem").string();
    platform::RunOptions make;
    make.spawn.argv = {"openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=127.0.0.1",
                       "-addext", "subjectAltName=IP:127.0.0.1", "-keyout", key, "-out", cert};
    make.timeout_ms = 60000;
    write(dir / "server.py", kServer);
    platform::SpawnOptions o;
    o.argv = {"python3", "-I", (dir / "server.py").string(), cert, key};
    o.out = platform::Stdio::Pipe;
    platform::Process server;
    if (platform::run(make).code == 0) server = platform::Process::spawn(o);
    char buf[32] = {};
    if (!server || server.read(buf, sizeof(buf) - 1, 20000) <= 0) {
        std::cout << "python3 or openssl isn't there: the HTTPS client was not tested against a server\n";
        return;
    }
    const std::string base = "https://127.0.0.1:" + std::to_string(std::atoi(buf));
    auto get = [&](const std::string& path, const fs::path& file = {}, uint64_t max = 1 << 20, const std::vector<std::string>& headers = {}) {
        return platform::https_get_trusting(base + path, headers, file, max, cert);
    };
    const fs::path out = dir / "out", file = out / "file";
    // Its certificate is nobody's the system knows.
    CHECK(!platform::https_get(base + "/ok").ok && platform::https_get(base + "/ok").status == 0);
    auto r = get("/ok");
    CHECK(r.ok && r.status == 200 && r.body == "hello" && r.error.empty());
    r = get("/headers", {}, 1000, {"Accept: application/x-test", "Evil: 1\r\nEvil: 2"});
    CHECK(r.body == "WSM|application/x-test|None");
    CHECK(get("/redirect").body == "hello");
    r = get("/ok", file);
    CHECK(r.ok && r.body.empty() && platform::read_text(file.string()) == "hello" && files_in(out) == 1);
    // Whatever goes wrong, the file that was there stays and nothing else is left.
    for (const char* bad : {"/missing", "/to-http", "/to-file", "/loop", "/short", "/limit", "/big"}) {
        r = get(bad, file, 100000);
        CHECK(!r.ok && !r.error.empty());
        CHECK(platform::read_text(file.string()) == "hello" && files_in(out) == 1);
    }
    CHECK(get("/missing", file).status == 404);
    r = get("/limit");
    CHECK(!r.ok && r.status == 403 && r.body == "rate limit");
    r = get("/big");
    CHECK(!r.ok && r.too_large && r.body.empty());
    r = get("/big", file, 3000000);                       // exactly as large as allowed
    CHECK(r.ok && fs::file_size(file) == 3000000);
    r = get("/short");
    CHECK(!r.ok && !r.too_large && r.body.empty());
    r = get("/ok", out / "no" / "folder" / "file");
    CHECK(!r.ok && !r.error.empty());
    server.kill();
    server.wait();
}

int main() {
    char pattern[] = "/tmp/wsm-updater-XXXXXX";
    const fs::path tmp = ::mkdtemp(pattern);
    ::setenv("HOME", tmp.c_str(), 1);
    test_release_json();
    test_updater(tmp);
    test_replace(tmp);
    test_sha256(tmp);
    test_https(tmp);
    std::error_code ec;
    fs::remove_all(tmp, ec);
    std::cout << (failures ? "FAILED\n" : "wsm_linux_updater_tests passed\n");
    return failures ? 1 : 0;
}
