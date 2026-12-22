#pragma once
// Copying a disk image on a Linux host without writing out its holes. Linux only.
#include <cerrno>
#include <filesystem>
#include <vector>

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace wsm::runtime {

// `to` becomes a whole copy of `from`, on disk when this returns true. It shares the data where the
// file system can (btrfs, XFS); otherwise only what isn't a hole is written.
inline bool copy_file_sparse(const std::filesystem::path& from, const std::filesystem::path& to) {
    const int in = ::open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return false;
    struct stat st{};
    const int out = ::fstat(in, &st) == 0 && S_ISREG(st.st_mode)
                        ? ::open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, (st.st_mode & 0777) | 0600) : -1;
    if (out < 0) { ::close(in); return false; }
    bool ok = ::ioctl(out, FICLONE, in) == 0;
    if (!ok) {
        ok = ::ftruncate(out, 0) == 0 && ::ftruncate(out, st.st_size) == 0;
        std::vector<char> buffer;
        for (off_t at = 0; ok && at < st.st_size;) {
            off_t data = ::lseek(in, at, SEEK_DATA);
            if (data < 0 && errno == ENXIO) break;               // only a hole is left
            off_t end = data < 0 ? -1 : ::lseek(in, data, SEEK_HOLE);
            if (data < 0 || end < 0) { data = at; end = st.st_size; }   // a file system without holes
            while (ok && data < end) {
                off_t source = data, target = data;
                ssize_t n = ::copy_file_range(in, &source, out, &target, static_cast<size_t>(end - data), 0);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) {   // between two file systems: by hand
                    buffer.resize(1u << 20);
                    const size_t want = static_cast<size_t>(end - data) < buffer.size() ? static_cast<size_t>(end - data) : buffer.size();
                    n = ::pread(in, buffer.data(), want, data);
                    if (n < 0 && errno == EINTR) continue;
                    ssize_t done = 0;
                    while (n > 0 && done < n) {
                        const ssize_t w = ::pwrite(out, buffer.data() + done, static_cast<size_t>(n - done), data + done);
                        if (w < 0 && errno == EINTR) continue;
                        if (w <= 0) break;
                        done += w;
                    }
                    if (n <= 0 || done < n) { ok = false; break; }
                }
                data += n;
            }
            at = end;
        }
    }
    ok = ok && ::fsync(out) == 0;
    ok = ::close(out) == 0 && ok;
    ::close(in);
    return ok;
}

} // namespace wsm::runtime
