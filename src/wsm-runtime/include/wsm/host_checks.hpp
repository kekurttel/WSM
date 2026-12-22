#pragma once
// Linux: what macOS needs of this PC, for `wsm doctor` and the Setup page. Looks only; the commands
// that fix something are for the user to run.
#include <string>
#include <vector>

namespace wsm::runtime {

struct HostCheck {
    enum class State { Good, Note, Bad };   // Note: works, with something missing. Bad: macOS can't run
    State state = State::Good;
    std::string name, text;
    std::string fix;                        // one shell command, "" when there is none
};

std::vector<HostCheck> host_checks(const std::string& root);
// [{"name","state":"ok"|"note"|"fail","text","fix"}]
std::string host_checks_json(const std::vector<HostCheck>& checks);

// A word for a POSIX shell, quoted when it has to be.
std::string shell_word(const std::string& text);
// The command that makes the installer image of the macOS release WSM sets up in this WSM folder,
// where setup finds it. Run again, it goes on where it stopped. "" while its program is missing.
std::string installer_command(const std::string& root);

} // namespace wsm::runtime
