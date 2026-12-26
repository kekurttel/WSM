#pragma once
// The host's files as macOS sees them through the WebDAV share, on Linux: which folders are
// shared, and file calls that can't leave them. Every path is walked one name at a time from the
// share's own descriptor, so neither ".." nor a symlink (also one changed meanwhile) leads out of
// it or into a folder that holds keys.
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace wsm::services::share {

struct Share {
    std::string name;                                 // "Home", or a volume's own name
    std::filesystem::path root;                       // as the system names it
    std::filesystem::path real_root;                  // without symlinks
    std::vector<std::vector<std::string>> hidden;     // paths in it that are never shown or touched
};
using Shares = std::vector<Share>;

// The home folder as "Home", then the mounted data volumes. `keep_out`: more folders never to
// share (WSM's runtime). With `only`, just those folders, each under its own name. Kept for two
// seconds, so each request may ask.
std::shared_ptr<const Shares> current(const std::vector<std::filesystem::path>& keep_out,
                                      const std::optional<std::vector<std::filesystem::path>>& only = std::nullopt);

// The folders of runtime/config/share-folders.txt: one a line, full or from "~/"; "#" starts a comment.
std::vector<std::filesystem::path> chosen_folders(const std::string& text, const std::filesystem::path& home);

// The mount points of data volumes in the text of /proc/self/mountinfo: /run/media/<user>/*,
// /media/*, /media/<user>/* and /mnt/*, without network drives and without the running system's own
// file system (a btrfs top level holds "/" itself).
std::vector<std::filesystem::path> data_volumes(const std::string& mountinfo, const std::string& user,
                                                const std::filesystem::path& home);

// A path in a share, as macOS spelled it. Names are found also when only their Unicode form
// differs (macOS sends decomposed accents, Linux programs write composed ones). Looking at a file
// also finds the only name that differs in upper and lower case, as on a Mac's or Windows' disk;
// writing never does, because on Linux that is another file.
struct Place {
    std::shared_ptr<const Shares> shares;   // keeps `share` alive
    const Share* share = nullptr;
    std::vector<std::string> path;
};

struct Entry {
    std::string name;
    bool exists = false;
    bool dir = false;
    uint64_t size = 0;
    std::time_t mtime = 0;
};
struct Space { uint64_t free = 0, used = 0; };

Entry stat(const Place& p, bool any_case = true);
bool taken(const Place& p);   // something has exactly this name, also when macOS can't see it
bool parent_is_dir(const Place& p);
Space space(const Place& p);
// Each visible entry of a folder, until `each` returns false.
void list(const Place& p, const std::function<bool(const Entry&)>& each);
bool make_dir(const Place& p);
bool create_empty(const Place& p);
// The folder with all it holds. Refused when it holds a hidden folder or a mounted drive.
bool remove(const Place& p);
bool same_file(const Place& a, const Place& b);
// Both replace what is at `to`.
bool move(const Place& from, const Place& to);
bool copy(const Place& from, const Place& to);

class Reader {
public:
    explicit Reader(const Place& p);
    ~Reader();
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    bool ok() const { return fd_ >= 0; }
    uint64_t size() const { return size_; }
    std::time_t mtime() const { return mtime_; }
    bool send(int socket, uint64_t from, uint64_t length);
private:
    int fd_ = -1;
    uint64_t size_ = 0;
    std::time_t mtime_ = 0;
};

// A file that takes its place only when it's complete.
class Upload {
public:
    explicit Upload(const Place& p);
    ~Upload();   // removes what wasn't committed
    Upload(const Upload&) = delete;
    Upload& operator=(const Upload&) = delete;
    bool write(const char* data, size_t size);
    bool commit();
    bool disk_full() const { return full_; }
private:
    int dir_ = -1, fd_ = -1;
    std::string temp_, name_;
    unsigned mode_ = 0;
    bool failed_ = false, full_ = false;
};

std::string composed(const std::string& name);   // Unicode NFC, the usual form on Linux
bool can_show(const std::string& name);          // false: macOS can't be told this name (not UTF-8, control characters)

// "/Home/Documents/x y.txt" for a file or folder that macOS can reach, else "".
std::string guest_path(const std::filesystem::path& host, const Shares& shares);

} // namespace wsm::services::share
