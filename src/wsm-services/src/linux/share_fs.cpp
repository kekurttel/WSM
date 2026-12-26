#include "wsm/share_fs.hpp"

#include "wsm/platform/dirs.hpp"
#include "wsm/platform/system.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <utility>

#include <dirent.h>
#include <fcntl.h>
#include <glib.h>
#include <pwd.h>
#include <strings.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace wsm::services::share {
namespace fs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

class Fd {
public:
    Fd(int fd = -1) : fd_(fd) {}
    Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    Fd& operator=(Fd&& o) noexcept { std::swap(fd_, o.fd_); return *this; }
    ~Fd() { if (fd_ >= 0) ::close(fd_); }
    int get() const { return fd_; }
    int release() { return std::exchange(fd_, -1); }
    explicit operator bool() const { return fd_ >= 0; }
private:
    int fd_;
};

struct DirCloser { void operator()(DIR* d) const { ::closedir(d); } };
using Dir = std::unique_ptr<DIR, DirCloser>;

// Its own descriptor: reading a folder moves the position of the one it was made from.
Dir open_dir(int at, const char* name) {
    const int fd = ::openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    DIR* d = fd >= 0 ? ::fdopendir(fd) : nullptr;
    if (!d && fd >= 0) ::close(fd);
    return Dir(d);
}

template <class F> void each_name(DIR* d, F&& f) {   // f returns false to stop
    while (const dirent* e = ::readdir(d)) {
        const std::string n = e->d_name;
        if (n != "." && n != ".." && !f(n)) return;
    }
}

bool is_ascii(const std::string& s) {
    return std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
}

std::string glib_string(gchar* p) {
    std::string s = p ? p : "";
    g_free(p);
    return s;
}
std::string decomposed(const std::string& s) {
    return is_ascii(s) ? s : glib_string(g_utf8_normalize(s.c_str(), static_cast<gssize>(s.size()), G_NORMALIZE_NFD));
}
// Upper and lower case made equal.
std::string folded(const std::string& s) {
    return composed(glib_string(g_utf8_casefold(s.c_str(), static_cast<gssize>(s.size()))));
}

Names split(const std::string& path) {
    Names out;
    std::string cur;
    for (char c : path + "/") {
        if (c != '/') { cur += c; continue; }
        if (!cur.empty()) out.push_back(std::move(cur));
        cur.clear();
    }
    return out;
}

bool starts_with(const Names& path, const Names& base) {
    return path.size() >= base.size() && std::equal(base.begin(), base.end(), path.begin());
}
// `path` below `base`, or nullopt.
std::optional<Names> below(const Names& path, const Names& base) {
    if (!starts_with(path, base)) return std::nullopt;
    return Names(path.begin() + static_cast<std::ptrdiff_t>(base.size()), path.end());
}

// Folders with private keys, wherever they are: a backup on another drive holds the same keys.
bool is_key_folder(const std::string& name) {
    return strcasecmp(name.c_str(), ".ssh") == 0 || strcasecmp(name.c_str(), ".gnupg") == 0;
}

constexpr const char* kTemp = ".wsm-upload-";

// A drive's own bookkeeping, and WSM's half-written uploads.
bool is_drive_litter(const std::string& name) {
    for (const char* s : {"$RECYCLE.BIN", "System Volume Information", "lost+found", "pagefile.sys", "hiberfil.sys", "swapfile.sys"})
        if (strcasecmp(name.c_str(), s) == 0) return true;
    return name.rfind(kTemp, 0) == 0;
}

std::string temp_name() {
    std::random_device rd;
    char b[24];
    std::snprintf(b, sizeof(b), "%08x%08x", rd(), rd());
    return std::string(kTemp) + b;
}

using FileId = std::pair<dev_t, ino_t>;
FileId id_of(const struct stat& st) { return {st.st_dev, st.st_ino}; }

// What a path comes down to: a name in an open folder. Nothing between here and the call that uses
// it is looked up by path again.
struct Spot {
    Fd dir;
    std::string name;
    bool exists = false;
    bool root = false;      // the share itself
    struct stat st {};
    Names real;             // where it really is in the share
    bool is_dir() const { return exists && S_ISDIR(st.st_mode); }
    bool visible() const { return exists && (S_ISDIR(st.st_mode) || S_ISREG(st.st_mode)); }
    const char* at() const { return root ? "." : name.c_str(); }
};

enum class Last { follow, keep };        // a symlink at the end: what it points at, or itself
enum class Case { exact, any };          // for the last name; folders on the way are found in any case

class Walker {
public:
    explicit Walker(const Share& s) : share_(s), root_(::open(s.real_root.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC)) {
        if (!root_) return;
        struct stat st {};
        for (const auto& h : s.hidden) {
            std::string p;
            for (const auto& n : h) p += (p.empty() ? "" : "/") + n;
            if (::fstatat(root_.get(), p.c_str(), &st, 0) == 0) hidden_ids_.insert(id_of(st));
        }
    }

    // Nullopt: a folder on the way is missing, or the path is hidden or leaves the share.
    std::optional<Spot> find(const Names& path, Last last, Case letters) const {
        if (!root_) return std::nullopt;
        struct Level { Fd fd; std::string name; };
        std::vector<Level> levels;   // the folders walked into, below the share
        std::deque<std::string> todo(path.begin(), path.end());
        int links = 0;
        auto here = [&] { return levels.empty() ? root_.get() : levels.back().fd.get(); };
        auto names = [&] { Names n; for (const auto& l : levels) n.push_back(l.name); return n; };
        while (!todo.empty()) {
            const std::string want = std::move(todo.front());
            todo.pop_front();
            if (want == ".") continue;
            if (want == "..") {   // only a symlink's text has these
                if (levels.empty()) return std::nullopt;
                levels.pop_back();
                continue;
            }
            const bool end = todo.empty();
            Spot s;
            s.exists = look(here(), want, end ? letters : Case::any, s.name, s.st);
            if (!s.exists && !end) return std::nullopt;
            s.real = names();
            s.real.push_back(s.name);
            if (hidden(s)) return std::nullopt;
            if (s.exists && S_ISLNK(s.st.st_mode) && !(end && last == Last::keep)) {
                char buf[4096];
                const ssize_t n = ::readlinkat(here(), s.name.c_str(), buf, sizeof(buf));
                if (n <= 0 || n == static_cast<ssize_t>(sizeof(buf)) || ++links > 40) return std::nullopt;
                Names to = split(std::string(buf, static_cast<size_t>(n)));
                if (buf[0] == '/') {
                    auto rest = below(to, split(share_.root.string()));
                    if (!rest) rest = below(to, split(share_.real_root.string()));
                    if (!rest) return std::nullopt;
                    to = std::move(*rest);
                    levels.clear();
                }
                todo.insert(todo.begin(), to.begin(), to.end());
                continue;
            }
            if (end) {
                s.dir = Fd(::fcntl(here(), F_DUPFD_CLOEXEC, 3));
                return s.dir ? std::optional<Spot>(std::move(s)) : std::nullopt;
            }
            Fd next(::openat(here(), s.name.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            struct stat now {};
            if (!next || ::fstat(next.get(), &now) != 0 || hidden_ids_.count(id_of(now))) return std::nullopt;
            levels.push_back({std::move(next), s.name});
        }
        // The share itself, or a symlink to "." or "..".
        Spot s;
        s.exists = true;
        s.real = names();
        s.root = levels.empty();
        if (::fstat(here(), &s.st) != 0) return std::nullopt;
        const int parent = levels.size() > 1 ? levels[levels.size() - 2].fd.get() : root_.get();
        s.dir = Fd(::fcntl(parent, F_DUPFD_CLOEXEC, 3));
        if (!s.root) s.name = levels.back().name;
        return s.dir ? std::optional<Spot>(std::move(s)) : std::nullopt;
    }

    bool hidden(const Spot& s) const {
        return is_key_folder(s.name) || std::find(share_.hidden.begin(), share_.hidden.end(), s.real) != share_.hidden.end() ||
               (s.exists && hidden_ids_.count(id_of(s.st)));
    }

    // A folder may go (or move) only when that takes nothing along that macOS never saw there.
    bool can_take_away(const Spot& s) const {
        if (!s.exists || s.root) return false;
        if (!s.is_dir()) return true;
        for (const auto& h : share_.hidden) {
            if (h.size() <= s.real.size() || !starts_with(h, s.real)) continue;
            std::string p;
            for (const auto& n : h) p += (p.empty() ? "" : "/") + n;
            struct stat st {};
            if (::fstatat(root_.get(), p.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) return false;
        }
        Names full = split(share_.real_root.string());
        full.insert(full.end(), s.real.begin(), s.real.end());
        std::istringstream mounts(platform::read_text("/proc/self/mountinfo"));
        for (std::string line; std::getline(mounts, line);)
            if (starts_with(split(mount_point(line)), full)) return false;
        return true;
    }

    static std::string mount_point(const std::string& line) {   // the fifth field, with \040 for a space
        std::istringstream in(line);
        std::string f;
        for (int i = 0; i < 5; ++i) in >> f;
        return unescape(f);
    }
    static std::string unescape(const std::string& f) {
        std::string o;
        for (size_t i = 0; i < f.size(); ++i) {
            if (f[i] == '\\' && i + 3 < f.size() && f[i + 1] >= '0' && f[i + 1] <= '3') {
                o += static_cast<char>((f[i + 1] - '0') * 64 + (f[i + 2] - '0') * 8 + (f[i + 3] - '0'));
                i += 3;
            } else o += f[i];
        }
        return o;
    }

private:
    // The name on disk for `want`. When there is none, the name a new file gets.
    static bool look(int dir, const std::string& want, Case letters, std::string& name, struct stat& st) {
        const std::string nfc = composed(want);
        for (const auto& n : {want, nfc, decomposed(want)})
            if (!n.empty() && ::fstatat(dir, n.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) { name = n; return true; }
        name = nfc.empty() ? want : nfc;
        const bool ascii = is_ascii(want);
        if (ascii && letters == Case::exact) return false;
        // Accents in a mixed form, or the one name in another case.
        const std::string low = letters == Case::any && !ascii ? folded(nfc) : std::string();
        std::string other;
        int others = 0;
        bool found = false;
        if (const Dir d = open_dir(dir, "."))
            each_name(d.get(), [&](const std::string& n) {
                if (ascii) {
                    if (strcasecmp(n.c_str(), want.c_str()) == 0) { other = n; ++others; }
                    return true;
                }
                if (is_ascii(n) || !can_show(n)) return true;
                const std::string c = composed(n);
                if (c == nfc) { other = n; found = true; return false; }
                if (letters == Case::any && folded(c) == low) { other = n; ++others; }
                return true;
            });
        if ((!found && others != 1) || ::fstatat(dir, other.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) return false;
        name = other;
        return true;
    }

    const Share& share_;
    Fd root_;
    std::set<FileId> hidden_ids_;   // the same folders reached another way (a bind mount, after a move)
};

std::optional<Spot> find(const Place& p, Last last, Case letters) {
    return p.share ? Walker(*p.share).find(p.path, last, letters) : std::nullopt;
}

Entry entry_of(const std::string& name, const struct stat& st) {
    const bool dir = S_ISDIR(st.st_mode);
    return {name, true, dir, dir ? 0 : static_cast<uint64_t>(st.st_size), st.st_mtim.tv_sec};
}

bool remove_tree(int dir, const std::string& name) {
    if (::unlinkat(dir, name.c_str(), 0) == 0) return true;
    if (errno != EISDIR && errno != EPERM) return false;
    {
        const Dir d = open_dir(dir, name.c_str());
        if (!d) return false;
        // Collected first: removing while reading may skip names on some file systems.
        Names all;
        each_name(d.get(), [&](const std::string& n) { all.push_back(n); return true; });
        for (const auto& n : all)
            if (!remove_tree(::dirfd(d.get()), n)) return false;
    }
    return ::unlinkat(dir, name.c_str(), AT_REMOVEDIR) == 0;
}

bool write_all(int fd, const char* p, size_t n) {
    while (n) {
        const ssize_t k = ::write(fd, p, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}

bool copy_file(int from_dir, const std::string& from, int to_dir, const std::string& to, const struct stat& st) {
    const Fd in(::openat(from_dir, from.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    const Fd out(in ? ::openat(to_dir, to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600) : -1);
    if (!out) return false;
    for (bool plain = false;;) {
        ssize_t n;
        if (!plain) {   // inside the kernel; on btrfs and XFS it only shares the blocks
            n = ::copy_file_range(in.get(), nullptr, out.get(), nullptr, 1u << 30, 0);
            // Some file systems report an error or nothing here; the position is unchanged then.
            if (n <= 0 && !(n < 0 && (errno == EINTR || errno == ENOSPC || errno == EDQUOT || errno == EIO))) { plain = true; continue; }
        } else {
            char buf[65536];
            n = ::read(in.get(), buf, sizeof(buf));
            if (n > 0 && !write_all(out.get(), buf, static_cast<size_t>(n))) return false;
            if (n == 0) break;
        }
        if (n < 0 && errno != EINTR) return false;
    }
    const timespec times[2] = {st.st_atim, st.st_mtim};
    ::futimens(out.get(), times);
    return ::fchmod(out.get(), st.st_mode & 0777) == 0;
}

// `all` becomes false when something was left out.
bool copy_tree(const Walker& w, const Spot& s, int to_dir, const std::string& to, bool& all) {
    if (S_ISREG(s.st.st_mode)) return copy_file(s.dir.get(), s.name, to_dir, to, s.st);
    if (S_ISLNK(s.st.st_mode)) {
        char buf[4096];
        const ssize_t n = ::readlinkat(s.dir.get(), s.name.c_str(), buf, sizeof(buf) - 1);
        if (n <= 0) return false;
        buf[n] = '\0';
        return ::symlinkat(buf, to_dir, to.c_str()) == 0;
    }
    if (!S_ISDIR(s.st.st_mode)) { all = false; return true; }
    if (::mkdirat(to_dir, to.c_str(), 0700) != 0) return false;
    const Dir from = open_dir(s.dir.get(), s.name.c_str());
    const Fd into(::openat(to_dir, to.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!from || !into) return false;
    bool ok = true;
    each_name(from.get(), [&](const std::string& n) {
        Spot child;
        child.dir = Fd(::fcntl(::dirfd(from.get()), F_DUPFD_CLOEXEC, 3));
        child.name = n;
        child.real = s.real;
        child.real.push_back(n);
        child.exists = child.dir && ::fstatat(child.dir.get(), n.c_str(), &child.st, AT_SYMLINK_NOFOLLOW) == 0;
        if (!child.exists) ok = false;
        else if (w.hidden(child)) all = false;
        else ok = copy_tree(w, child, into.get(), n, all);
        return ok;
    });
    return ok && ::fchmod(into.get(), s.st.st_mode & 0777) == 0;
}

// Puts `name` (in `dir`) at `to`, over what is there. EXDEV in errno: not on the same drive.
bool rename_over(int dir, const std::string& name, const struct stat& st, const Walker& w, const Spot& to) {
    if (!to.exists) return ::renameat(dir, name.c_str(), to.dir.get(), to.name.c_str()) == 0;
    if (!w.can_take_away(to)) { errno = EPERM; return false; }
    // A file over a file is one step.
    if (!S_ISDIR(st.st_mode) && !to.is_dir() && id_of(st) != id_of(to.st))
        return ::renameat(dir, name.c_str(), to.dir.get(), to.name.c_str()) == 0;
    // A folder has to go first, and so does another name of the same file, which rename() would
    // leave alone. It goes only when the new one is in its place.
    const std::string old = temp_name();
    if (::renameat(to.dir.get(), to.name.c_str(), to.dir.get(), old.c_str()) != 0) return false;
    if (::renameat(dir, name.c_str(), to.dir.get(), to.name.c_str()) != 0) {
        const int why = errno;
        ::renameat(to.dir.get(), old.c_str(), to.dir.get(), to.name.c_str());
        errno = why;
        return false;
    }
    remove_tree(to.dir.get(), old);
    return true;
}

// A copy next to `to` first, so that one that fails has not cost the old file. `complete`: fail
// also when something had to be left out (a hidden folder, a socket).
bool copy_over(const Walker& from_walker, const Spot& from, const Walker& to_walker, const Spot& to, bool complete) {
    const std::string temp = temp_name();
    bool all = true;
    if (copy_tree(from_walker, from, to.dir.get(), temp, all) && (all || !complete) &&
        rename_over(to.dir.get(), temp, from.st, to_walker, to)) return true;
    remove_tree(to.dir.get(), temp);
    return false;
}

// One inside the other: replacing the target would delete the source, or never end.
bool nested(const Place& a, const Spot& x, const Place& b, const Spot& y) {
    return a.share->real_root == b.share->real_root && (starts_with(x.real, y.real) || starts_with(y.real, x.real));
}

fs::path resolved(const fs::path& p) {
    std::error_code ec;
    fs::path c = fs::weakly_canonical(p, ec);
    return ec ? p : c;
}

} // namespace

std::string composed(const std::string& s) {
    return is_ascii(s) ? s : glib_string(g_utf8_normalize(s.c_str(), static_cast<gssize>(s.size()), G_NORMALIZE_NFC));
}

bool can_show(const std::string& name) {
    return !name.empty() && std::none_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; }) &&
           g_utf8_validate(name.c_str(), static_cast<gssize>(name.size()), nullptr);
}

std::vector<fs::path> data_volumes(const std::string& mountinfo, const std::string& user, const fs::path& home) {
    struct Mount { std::string device, type; Names root, point; };
    std::vector<Mount> mounts;
    std::istringstream in(mountinfo);
    for (std::string line; std::getline(in, line);) {
        std::istringstream f(line);
        std::string id, parent, device, root, point, word, type;
        f >> id >> parent >> device >> root >> point;
        while (f >> word && word != "-") {}
        f >> type;
        if (!type.empty()) mounts.push_back({device, type, split(Walker::unescape(root)), split(Walker::unescape(point))});
    }
    // The mounts the running system and the home folder are on.
    std::vector<const Mount*> own;
    for (const std::string& path : {std::string("/"), std::string("/usr"), std::string("/etc"), std::string("/var"),
                                    std::string("/boot"), home.string()}) {
        const Mount* best = nullptr;
        for (const auto& m : mounts)
            if (starts_with(split(path), m.point) && (!best || m.point.size() >= best->point.size())) best = &m;
        if (best) own.push_back(best);
    }
    static const std::set<std::string> skip = {
        "autofs", "tmpfs", "devtmpfs", "proc", "sysfs", "cgroup2", "overlay", "squashfs", "ramfs", "nsfs", "fuse.portal",
        // As on Windows, drives on the network aren't shared: one that is gone would hang Finder.
        "nfs", "nfs4", "cifs", "smb3", "smbfs", "9p", "ceph", "afs", "davfs", "fuse.sshfs", "fuse.rclone", "fuse.gvfsd-fuse",
        "fuse.davfs2", "fuse.glusterfs", "fuse.s3fs"};
    std::map<Names, bool> points;   // the last mount on a folder is the one that shows
    for (const auto& m : mounts) {
        const Names& p = m.point;
        const bool place = (p.size() == 4 && p[0] == "run" && p[1] == "media" && p[2] == user) ||
                           (p.size() == 2 && (p[0] == "media" || p[0] == "mnt") && p[1] != user) ||
                           (p.size() == 3 && p[0] == "media" && p[1] == user) || (p.size() == 2 && p[0] == "mnt");
        if (!place) continue;
        bool ok = !skip.count(m.type);
        for (const Mount* o : own)
            if (o->device == m.device && (starts_with(o->root, m.root) || starts_with(m.root, o->root))) ok = false;
        points[p] = ok;
    }
    std::vector<fs::path> out;
    for (const auto& [names, ok] : points) {
        if (!ok) continue;
        fs::path p = "/";
        for (const auto& n : names) p /= n;
        out.push_back(p);
    }
    return out;
}

std::vector<fs::path> chosen_folders(const std::string& text, const fs::path& home) {
    std::vector<fs::path> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
        line.erase(0, std::min(line.find_first_not_of(" \t"), line.size()));
        if (line.empty() || line[0] == '#') continue;
        if (line == "~") line = home.string();
        else if (line.rfind("~/", 0) == 0) line = (home / line.substr(2)).string();
        if (line[0] == '/') out.push_back(fs::path(line).lexically_normal());
    }
    return out;
}

std::shared_ptr<const Shares> current(const std::vector<fs::path>& keep_out, const std::optional<std::vector<fs::path>>& only) {
    using Clock = std::chrono::steady_clock;
    static std::mutex mu;
    static std::shared_ptr<const Shares> last;
    static std::vector<fs::path> last_key;
    static std::optional<std::vector<fs::path>> last_only;
    static Clock::time_point made;
    const fs::path home = platform::home_dir().lexically_normal();
    std::vector<fs::path> key = keep_out;
    key.push_back(home);
    key.push_back(platform::data_home());
    std::lock_guard<std::mutex> lk(mu);
    if (last && key == last_key && only == last_only && Clock::now() - made < std::chrono::seconds(2)) return last;

    // Keys and passwords. A Mac app has the home folder's documents, never these.
    std::vector<fs::path> hidden = keep_out;
    for (const char* p : {".ssh", ".gnupg", ".pki", ".password-store", ".local/share/keyrings", ".local/share/kwalletd", ".gnome2/keyrings"})
        hidden.push_back(home / p);
    for (const char* p : {"keyrings", "kwalletd"}) hidden.push_back(platform::data_home() / p);

    auto shares = std::make_shared<Shares>();
    std::set<std::string> used;
    auto add = [&](std::string name, const fs::path& root) {
        std::error_code ec;
        Share s{name, root, fs::canonical(root, ec), {}};
        if (ec || !can_show(name) || !fs::is_directory(s.real_root, ec)) return;
        for (int i = 2; !used.insert(folded(s.name)).second; ++i) s.name = name + " " + std::to_string(i);
        for (const auto& h : hidden)
            for (const auto& p : {h.lexically_normal(), resolved(h)})
                for (const auto& r : {s.root, s.real_root})
                    if (auto rel = below(split(p.string()), split(r.string())); rel && !rel->empty()) s.hidden.push_back(std::move(*rel));
        shares->push_back(std::move(s));
    };
    if (only) {
        // The folders the user listed, and nothing else.
        for (const auto& folder : *only)
            if (folder != folder.root_path()) add((folder.has_filename() ? folder : folder.parent_path()).filename().string(), folder);
        last = shares;
        last_key = std::move(key);
        last_only = only;
        made = Clock::now();
        return last;
    }
    // A home folder that is "/" or a system one (a service account's) is not shared.
    const Names h = split(resolved(home).string());
    const bool system_home = h.empty() || (h.size() == 1 && h[0] != "root") || h[0] == "usr" || h[0] == "etc" || h[0] == "proc" ||
                             h[0] == "sys" || h[0] == "dev" || h[0] == "boot";
    if (!system_home) add("Home", home);
    const passwd* pw = ::getpwuid(::getuid());
    const std::string user = pw && pw->pw_name ? pw->pw_name : platform::env("USER");
    for (const auto& v : data_volumes(platform::read_text("/proc/self/mountinfo"), user, resolved(home))) {
        // Another Linux system's own drive.
        std::error_code ec;
        if (fs::exists(v / "etc/os-release", ec) || fs::exists(v / "usr/lib/os-release", ec)) continue;
        add(v.filename().string(), v);
    }
    last = shares;
    last_key = std::move(key);
    last_only = only;
    made = Clock::now();
    return last;
}

Entry stat(const Place& p, bool any_case) {
    const auto s = find(p, Last::follow, any_case ? Case::any : Case::exact);
    return s && s->visible() ? entry_of(s->name, s->st) : Entry{};
}

bool taken(const Place& p) {
    const auto s = find(p, Last::keep, Case::exact);
    return s && s->exists;
}

bool parent_is_dir(const Place& p) {
    if (p.path.empty()) return false;
    Place up = p;
    up.path.pop_back();
    const auto s = find(up, Last::follow, Case::any);
    return s && s->is_dir();
}

Space space(const Place& p) {
    struct statvfs v {};
    if (!p.share || ::statvfs(p.share->real_root.c_str(), &v) != 0) return {};
    const uint64_t unit = v.f_frsize;
    return {v.f_bavail * unit, (v.f_blocks - v.f_bfree) * unit};
}

void list(const Place& p, const std::function<bool(const Entry&)>& each) {
    if (!p.share) return;
    const Walker w(*p.share);
    const auto s = w.find(p.path, Last::follow, Case::any);
    if (!s || !s->is_dir()) return;
    const Dir d = open_dir(s->dir.get(), s->at());
    if (!d) return;
    each_name(d.get(), [&](const std::string& n) {
        if (!can_show(n) || is_drive_litter(n)) return true;
        Spot e;
        e.name = n;
        e.real = s->real;
        e.real.push_back(n);
        e.exists = ::fstatat(::dirfd(d.get()), n.c_str(), &e.st, AT_SYMLINK_NOFOLLOW) == 0;
        if (!e.exists || w.hidden(e)) return true;
        if (S_ISLNK(e.st.st_mode)) {
            const auto to = w.find(e.real, Last::follow, Case::exact);
            // Nor one that leads back to a folder it is in: macOS sees no links here, and a search
            // would go round in it for ever.
            if (!to || !to->visible() || (to->is_dir() && starts_with(s->real, to->real))) return true;
            return each(entry_of(n, to->st));
        }
        return !e.visible() || each(entry_of(n, e.st));
    });
}

bool make_dir(const Place& p) {
    const auto s = find(p, Last::keep, Case::exact);
    return s && !s->exists && ::mkdirat(s->dir.get(), s->name.c_str(), 0777) == 0;
}

bool create_empty(const Place& p) {
    const auto s = find(p, Last::follow, Case::exact);
    if (!s || s->exists) return false;
    return static_cast<bool>(Fd(::openat(s->dir.get(), s->name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666)));
}

bool remove(const Place& p) {
    if (!p.share) return false;
    const Walker w(*p.share);
    const auto s = w.find(p.path, Last::keep, Case::exact);
    return s && w.can_take_away(*s) && remove_tree(s->dir.get(), s->name);
}

bool same_file(const Place& a, const Place& b) {
    const auto x = find(a, Last::keep, Case::exact), y = find(b, Last::keep, Case::exact);
    if (!x || !y || !x->exists || !y->exists || id_of(x->st) != id_of(y->st)) return false;
    struct stat dx {}, dy {};
    if (::fstat(x->dir.get(), &dx) != 0 || ::fstat(y->dir.get(), &dy) != 0 || id_of(dx) != id_of(dy)) return false;
    // Two names in one folder are one file on a drive that ignores case, or two hard links.
    return x->name == y->name || S_ISDIR(x->st.st_mode) || x->st.st_nlink == 1;
}

bool move(const Place& from, const Place& to) {
    if (!from.share || !to.share || to.path.empty()) return false;
    const Walker fw(*from.share), tw(*to.share);
    const auto x = fw.find(from.path, Last::keep, Case::exact);
    const auto y = tw.find(to.path, Last::keep, Case::exact);
    if (!x || !y || !x->exists || x->root || y->root || !fw.can_take_away(*x)) return false;
    // A link to somewhere macOS may not look isn't there for it either.
    if (S_ISLNK(x->st.st_mode) && !fw.find(from.path, Last::follow, Case::exact)) return false;
    if (same_file(from, to))   // only the name's case or accents change
        return ::renameat(x->dir.get(), x->name.c_str(), y->dir.get(), composed(to.path.back()).c_str()) == 0;
    if (nested(from, *x, to, *y)) return false;
    if (rename_over(x->dir.get(), x->name, x->st, tw, *y)) return true;
    if (errno != EXDEV) return false;
    // To another drive: a copy, and the original goes only when all of it arrived.
    return copy_over(fw, *x, tw, *y, true) && remove_tree(x->dir.get(), x->name);
}

bool copy(const Place& from, const Place& to) {
    if (!from.share || !to.share || to.path.empty()) return false;
    const Walker fw(*from.share), tw(*to.share);
    const auto x = fw.find(from.path, Last::follow, Case::exact);
    const auto y = tw.find(to.path, Last::keep, Case::exact);
    if (!x || !y || !x->visible() || x->root || y->root || nested(from, *x, to, *y)) return false;
    return copy_over(fw, *x, tw, *y, false);
}

Reader::Reader(const Place& p) {
    const auto s = find(p, Last::follow, Case::any);
    if (!s || !s->exists || !S_ISREG(s->st.st_mode)) return;
    Fd fd(::openat(s->dir.get(), s->name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    struct stat st {};
    if (!fd || ::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) return;
    size_ = static_cast<uint64_t>(st.st_size);
    mtime_ = st.st_mtim.tv_sec;
    fd_ = fd.release();
}
Reader::~Reader() { if (fd_ >= 0) ::close(fd_); }

bool Reader::send(int socket, uint64_t from, uint64_t length) {
    // sendfile() to a closed connection raises SIGPIPE, which would end WSM.
    sigset_t pipe;
    sigemptyset(&pipe);
    sigaddset(&pipe, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe, nullptr);
    off_t at = static_cast<off_t>(from);
    while (length) {
        ssize_t n = ::sendfile(socket, fd_, &at, static_cast<size_t>(std::min<uint64_t>(length, 1u << 30)));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EINVAL || errno == ENOSYS)) {   // a file system without it
            char buf[65536];
            n = ::pread(fd_, buf, static_cast<size_t>(std::min<uint64_t>(length, sizeof(buf))), at);
            for (ssize_t done = 0; done < n;) {
                const ssize_t k = ::send(socket, buf + done, static_cast<size_t>(n - done), MSG_NOSIGNAL);
                if (k < 0 && errno == EINTR) continue;
                if (k <= 0) return false;
                done += k;
            }
            if (n > 0) at += n;
        }
        if (n <= 0) return false;   // the file got shorter, or the Mac hung up
        length -= static_cast<uint64_t>(n);
    }
    return true;
}

Upload::Upload(const Place& p) {
    auto s = find(p, Last::follow, Case::exact);
    if (!s || s->root || (s->exists && !S_ISREG(s->st.st_mode)) || is_drive_litter(s->name)) { failed_ = true; return; }
    name_ = s->name;
    temp_ = temp_name();
    mode_ = s->exists ? s->st.st_mode & 0777 : 0;   // a private or executable file stays one
    dir_ = s->dir.release();
    fd_ = ::openat(dir_, temp_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, s->exists ? 0600 : 0666);
    if (fd_ >= 0) return;
    failed_ = true;
    full_ = errno == ENOSPC || errno == EDQUOT;
}

Upload::~Upload() {
    if (fd_ >= 0) { ::close(fd_); ::unlinkat(dir_, temp_.c_str(), 0); }
    if (dir_ >= 0) ::close(dir_);
}

bool Upload::write(const char* data, size_t size) {
    if (!failed_ && !write_all(fd_, data, size)) {
        failed_ = true;
        full_ = errno == ENOSPC || errno == EDQUOT;
    }
    return !failed_;
}

bool Upload::commit() {
    if (failed_ || fd_ < 0) return false;
    if (mode_ && ::fchmod(fd_, mode_) != 0) return false;
    // Network and FUSE drives report a full disk only here.
    const int fd = std::exchange(fd_, -1);
    if (::close(fd) != 0) full_ = errno == ENOSPC || errno == EDQUOT;
    else if (::renameat(dir_, temp_.c_str(), dir_, name_.c_str()) == 0) return true;
    ::unlinkat(dir_, temp_.c_str(), 0);
    return false;
}

std::string guest_path(const fs::path& host, const Shares& shares) {
    if (!host.is_absolute()) return {};
    for (const auto& p : {host.lexically_normal(), resolved(host)}) {
        for (const auto& s : shares)
            for (const auto& root : {s.root, s.real_root}) {
                const auto rel = below(split(p.string()), split(root.string()));
                if (!rel || !std::all_of(rel->begin(), rel->end(), can_show)) continue;
                const auto spot = Walker(s).find(*rel, Last::follow, Case::exact);
                if (!spot || !spot->visible()) continue;
                std::string out = "/" + s.name;
                for (const auto& n : *rel) out += "/" + n;
                return out;
            }
    }
    return {};
}

} // namespace wsm::services::share
