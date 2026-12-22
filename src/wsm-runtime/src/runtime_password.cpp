#include "wsm/child_processes.hpp"
#include "wsm/runtime_password.hpp"
#include "wsm/guest_app_path.hpp"
#include "wsm/ssh_private_key.hpp"
#include "wsm/ssh_tools.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/platform/path.hpp"
#include "wsm/platform/system.hpp"
#ifdef _WIN32
#include <windows.h>
#else
#include "wsm/platform/secrets.hpp"
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace wsm::runtime {
using wsm::platform::np;
using wsm::platform::sleep_ms;
namespace {
#ifndef _WIN32
// Which WSM folder a password in the keyring belongs to.
std::string keyring_account(const std::string& root) {
    std::error_code ec;
    const auto real = std::filesystem::weakly_canonical(root, ec);
    return ec ? root : real.string();
}
// The saved password goes to the user's keyring as well, where it survives a lost WSM folder. The
// file stays the one WSM goes by, so a PC without a keyring (or a locked one) loses nothing.
void mirror_password(const std::string& root) {
    std::string password, ignored;
    if (!read_runtime_password(root, password, ignored)) return;
    const std::string account = keyring_account(root);
    // An older password left there would be offered as the current one.
    if (!wsm::platform::secret_store(account, "WSM: macOS runtime account", password)) wsm::platform::secret_remove(account);
}
#endif
// The password file, replaced in one step and on disk afterwards.
bool put_in_place(const std::string& from, const std::string& to) {
#ifdef _WIN32
    return MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
#else
    if (::rename(from.c_str(), to.c_str()) != 0) return false;
    const int dir = ::open(std::filesystem::path(to).parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir >= 0) { ::fsync(dir); ::close(dir); }
    return true;
#endif
}
// A new file with `text`, on disk when this returns true. `taken`: it was there already.
bool create_exclusive(const std::string& path, const std::string& text, bool& taken) {
#ifdef _WIN32
    HANDLE file = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    taken = file == INVALID_HANDLE_VALUE;
    if (taken) return false;
    DWORD written = 0;
    const bool saved = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
                       written == text.size() && FlushFileBuffers(file);
    CloseHandle(file);
    if (!saved) DeleteFileA(path.c_str());
    return saved;
#else
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    taken = file < 0 && errno == EEXIST;
    if (file < 0) return false;
    size_t written = 0;
    while (written < text.size()) {
        const ssize_t n = ::write(file, text.data() + written, text.size() - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        written += static_cast<size_t>(n);
    }
    bool saved = written == text.size() && ::fsync(file) == 0;
    saved = ::close(file) == 0 && saved;
    if (!saved) ::unlink(path.c_str());
    return saved;
#endif
}
std::string path_for(const std::string& root, const char* name) {
    return root + np("\\runtime\\config\\guest\\") + name;
}

// macOS auto-login expects this obfuscated, padded representation in /etc/kcpassword.
std::string kc_password(const std::string& password) {
    static const unsigned char key[] = {0x7D,0x89,0x52,0x23,0xD2,0xBC,0xDD,0xEA,0xA3,0xB9,0x1F};
    std::string bytes = password; bytes.push_back('\0');
    while (bytes.size() % 12) bytes.push_back('\0');
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] ^= key[i % sizeof(key)];
    return bytes;
}

// The script and secret are delivered on stdin, not in a command line or the local HTTP API.
#ifndef _WIN32
int run_guest_script(const std::string& root, const std::string& script) {
    const std::string key = ssh_private_key_path(root);
    if (key.empty()) return -1;
    const auto r = wsm::platform::run_line(ssh_tool_command("ssh") + " -T -i " + command_argument(key) +
        " -p " + std::to_string(runtime_ssh_port(root)) + " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no"
        " -o UserKnownHostsFile=" + wsm::platform::kNullDevice +
        " -o LogLevel=ERROR -o ConnectTimeout=8 wsm@127.0.0.1 /bin/sh -s", 60000, script);
    return !r.started ? -1 : r.timed_out ? 255 : r.code;
}
#else
int run_guest_script(const std::string& root, const std::string& script) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read_pipe = nullptr, write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) return -1;
    SetHandleInformation(write_pipe, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, nullptr);
    if (nul == INVALID_HANDLE_VALUE) { CloseHandle(read_pipe); CloseHandle(write_pipe); return -1; }
    std::string key = ssh_private_key_path(root);
    if (key.empty()) { CloseHandle(read_pipe); CloseHandle(write_pipe); CloseHandle(nul); return -1; }
    std::string cmd = ssh_tool_command("ssh") + " -T -i \"" + key +
        "\" -p " + std::to_string(runtime_ssh_port(root)) + " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL"
        " -o LogLevel=ERROR -o ConnectTimeout=8 wsm@127.0.0.1 /bin/sh -s";
    STARTUPINFOA si{}; si.cb = sizeof(si); si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE; si.hStdInput = read_pipe; si.hStdOutput = nul; si.hStdError = nul;
    PROCESS_INFORMATION pi{};
    std::vector<char> line(cmd.begin(), cmd.end()); line.push_back(0);
    BOOL started = wsm::runtime::create_owned_process_a(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                  nullptr, nullptr, &si, &pi);
    CloseHandle(read_pipe); CloseHandle(nul);
    if (!started) { CloseHandle(write_pipe); return -1; }
    DWORD written = 0;
    const bool sent = WriteFile(write_pipe, script.data(), static_cast<DWORD>(script.size()), &written, nullptr)
                      && written == script.size();
    CloseHandle(write_pipe);
    DWORD wait = WaitForSingleObject(pi.hProcess, 60000), code = 255;
    if (wait == WAIT_TIMEOUT) { TerminateProcess(pi.hProcess, 255); WaitForSingleObject(pi.hProcess, 2000); }
    else GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return sent ? static_cast<int>(code) : -1;
}
#endif
} // namespace

bool read_runtime_password(const std::string& root, std::string& password, std::string& error) {
    // An unfinished change leaves password.pending; the saved password stays readable meanwhile
    // (reconcile_runtime_password decides which of the two macOS accepts).
    std::ifstream in(path_for(root, "password"), std::ios::binary);
#ifndef _WIN32
    if (!in) {
        std::error_code ec;
        if (std::filesystem::exists(path_for(root, "password"), ec) || ec) { error = "WSM can't read the saved runtime password."; return false; }
        if (auto kept = wsm::platform::secret_load(keyring_account(root)); kept && !kept->empty() && kept->size() <= 128) {
            password = *kept;
            return true;
        }
    }
#endif
    if (!in) { error = "The runtime password is not available on this PC."; return false; }
    password.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    while (!password.empty() && (password.back() == '\r' || password.back() == '\n')) password.pop_back();
    if (password.empty() || password.size() > 128) { error = "The saved runtime password is invalid."; return false; }
    return true;
}

bool runtime_password_pending(const std::string& root) {
    std::error_code ec;
    return std::filesystem::exists(path_for(root, "password.pending"), ec);
}

namespace {
bool read_file_trimmed(const std::string& path, std::string& value) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    value.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n')) value.pop_back();
    return !value.empty() && value.size() <= 128;
}

// The macOS runtime may still be waking from an idle pause or finishing its boot: the first SSH
// connection can fail although the next one, seconds later, succeeds. Users got "not responding"
// with the runtime visibly running.
bool runtime_reachable(const std::string& root, int (*runner)(const std::string&, const std::string&)) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (runner(root, "exit 0\n") == 0) return true;
        if (attempt < 2) sleep_ms(2000);
    }
    return false;
}
} // namespace

bool reconcile_runtime_password_with_runner(const std::string& root, std::string& error,
                                            int (*runner)(const std::string&, const std::string&)) {
    const std::string pending = path_for(root, "password.pending");
    if (!runtime_password_pending(root)) return true;
    std::string proposed;
    if (!read_file_trimmed(pending, proposed)) {
        std::error_code ec; std::filesystem::remove(pending, ec);   // empty/corrupt: nothing to keep
        return true;
    }
    // Exit 0: macOS accepts the pending password (the change went through); 1: it doesn't.
    const std::string script =
        "# wsm-reconcile\nset -u\npw=$(printf %s '" + guest_command_base64(proposed) + "' | /usr/bin/base64 -D)\n"
        "/usr/bin/dscl . -authonly wsm \"$pw\" >/dev/null 2>&1 && exit 0\nexit 1\n";
    const int rc = runner(root, script);
    std::error_code ec;
    if (rc == 0) {
        if (!put_in_place(pending, path_for(root, "password"))) {
            error = "WSM couldn't save the runtime password. Check that the WSM folder is writable."; return false;
        }
        return true;
    }
    if (rc == 1) { std::filesystem::remove(pending, ec); return true; }
    error = "The macOS runtime is not responding. Start it, then try again.";
    return false;
}

bool change_runtime_password_with_runner(const std::string& root, const std::string& password, std::string& error,
                                         int (*runner)(const std::string&, const std::string&)) {
    if (password.size() < 8 || password.size() > 128) { error = "Use 8 to 128 characters."; return false; }
    for (unsigned char c : password) if (c < 32 || c > 126) {
        error = "Use standard printable characters without line breaks."; return false;
    }
    // Do not create a pending transaction until an SSH session is actually reachable.
    if (!runtime_reachable(root, runner)) { error = "The macOS runtime is not responding. Start it, then try again."; return false; }
    // Finish an earlier interrupted change first, instead of refusing every change forever.
    if (!reconcile_runtime_password_with_runner(root, error, runner)) return false;
    // The saved password is only needed to keep the login keychain in step. The account itself
    // is reset with WSM's passwordless sudo, so a saved password that no longer matches macOS
    // (the "shown password doesn't work" reports) can always be replaced.
    std::string old, ignored;
    if (!read_runtime_password(root, old, ignored)) old.clear();
    const std::string pending = path_for(root, "password.pending");
    // Exclusive creation prevents two manager windows from changing the account concurrently.
    bool taken = false;
    if (!create_exclusive(pending, password, taken)) {
        error = taken ? "Another password change is in progress. Try again in a moment." : "Could not save the pending password.";
        return false;
    }
    const std::string script =
        "set -u\nold=$(printf %s '" + guest_command_base64(old) + "' | /usr/bin/base64 -D)\n"
        "new=$(printf %s '" + guest_command_base64(password) + "' | /usr/bin/base64 -D)\n"
        "sudo -n /usr/bin/true >/dev/null 2>&1 || exit 12\n"
        "old_ok=0; [ -n \"$old\" ] && /usr/bin/dscl . -authonly wsm \"$old\" >/dev/null 2>&1 && old_ok=1\n"
        "tmp=$(/usr/bin/mktemp /tmp/wsm-password.XXXXXX) || exit 13\n"
        "dest=/private/etc/.wsm-kcpassword-$$\n"
        "trap 'rm -f \"$tmp\"; sudo -n rm -f \"$dest\"' EXIT\n"
        "printf %s '" + guest_command_base64(kc_password(password)) + "' | /usr/bin/base64 -D > \"$tmp\" || exit 13\n"
        "sudo -n /bin/cp \"$tmp\" \"$dest\" && sudo -n /bin/chmod 600 \"$dest\" && "
        "sudo -n /usr/sbin/chown root:wheel \"$dest\" || exit 13\n"
        // With the old password, change it as the account itself: an account holding a Secure
        // Token (the first one made in Setup Assistant) refuses root's reset without it, which
        // read as "the connection was interrupted" (#198). Without it, root resets the account.
        "changed=0\n"
        "if [ \"$old_ok\" = 1 ]; then /usr/bin/dscl . -passwd /Users/wsm \"$old\" \"$new\" >/dev/null 2>&1 && changed=1; fi\n"
        "if [ \"$changed\" = 0 ]; then\n"
        "  if [ \"$old_ok\" = 1 ]; then sudo -n /usr/sbin/sysadminctl -resetPasswordFor wsm -newPassword \"$new\" "
        "-adminUser wsm -adminPassword \"$old\" >/dev/null 2>&1 && changed=1; fi\n"
        "  [ \"$changed\" = 0 ] && sudo -n /usr/bin/dscl . -passwd /Users/wsm \"$new\" >/dev/null 2>&1 && changed=1\n"
        "fi\n"
        // Nothing changed: macOS still has the old password (16, not an interruption).
        "[ \"$changed\" = 1 ] || exit 16\n"
        "/usr/bin/dscl . -authonly wsm \"$new\" >/dev/null 2>&1 || exit 16\n"
        "if ! sudo -n /bin/mv -f \"$dest\" /private/etc/kcpassword; then\n"
        "  [ \"$old_ok\" = 1 ] && sudo -n /usr/bin/dscl . -passwd /Users/wsm \"$old\" && exit 14\n"
        "  exit 15\nfi\n"
        // Keep the login keychain unlockable with the new password (no prompt for the old one).
        "if [ \"$old_ok\" = 1 ]; then /usr/bin/security set-keychain-password -o \"$old\" -p \"$new\" "
        "\"$HOME/Library/Keychains/login.keychain-db\" >/dev/null 2>&1 || true; fi\n"
        "exit 0\n";
    const int rc = runner(root, script);
    if (rc != 0) {
        if ((rc >= 11 && rc <= 14) || rc == 16) {
            std::error_code ec; std::filesystem::remove(pending, ec);
            error = rc == 12 ? "The runtime account can't make changes right now. Restart the runtime and try again."
                  : rc == 16 ? "macOS refused the new password and kept the current one. Try a longer password, with letters and numbers."
                             : "The password could not be changed. Start the runtime and try again.";
        } else {
            error = "The connection to the runtime was interrupted. WSM will check which password macOS accepted the next time you open or change it.";
        }
        return false;
    }
    if (!put_in_place(pending, path_for(root, "password"))) {
        error = "macOS accepted the new password, but WSM could not save it. It will be saved the next time you open Settings.";
        return false;
    }
    return true;
}

bool change_runtime_password(const std::string& root, const std::string& password, std::string& error) {
    if (!change_runtime_password_with_runner(root, password, error, run_guest_script)) return false;
#ifndef _WIN32
    mirror_password(root);
#endif
    return true;
}

bool reconcile_runtime_password(const std::string& root, std::string& error) {
#ifndef _WIN32
    const bool was_pending = runtime_password_pending(root);
    if (!reconcile_runtime_password_with_runner(root, error, run_guest_script)) return false;
    if (was_pending) mirror_password(root);
    return true;
#else
    return reconcile_runtime_password_with_runner(root, error, run_guest_script);
#endif
}
} // namespace wsm::runtime
