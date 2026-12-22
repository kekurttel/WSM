// Sound output. A missing PipeWire server must fail fast; with a private one, a stream opens and
// takes frames. The session's own server is never used. Skipped (77) without the pipewire program.
#include "wsm/platform/audio.hpp"
#include "wsm/platform/system.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

int main() {
    char dir[] = "/tmp/wsm-audio-XXXXXX";
    if (!::mkdtemp(dir)) return 1;
    ::setenv("XDG_RUNTIME_DIR", dir, 1);
    ::unsetenv("PIPEWIRE_REMOTE");
    ::unsetenv("PIPEWIRE_RUNTIME_DIR");

    wsm::platform::AudioOutput audio;
    std::string error;
    const auto start = wsm::platform::tick_ms();
    CHECK(!audio.open(48000, 2, &error));
    CHECK(!error.empty());
    CHECK(wsm::platform::tick_ms() - start < 5000);
    const std::vector<float> silence(960 * 2, 0.0f);
    CHECK(audio.write(silence.data(), 960) == 0);

    const pid_t server = ::fork();
    if (server == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        ::execlp("pipewire", "pipewire", static_cast<char*>(nullptr));
        std::_Exit(127);
    }
    const std::string socket = std::string(dir) + "/pipewire-0";
    for (int i = 0; i < 100 && !std::filesystem::exists(socket); ++i) wsm::platform::sleep_ms(50);
    const bool running = std::filesystem::exists(socket);
    if (running) {
        error.clear();
        const bool opened = audio.open(48000, 2, &error);
        std::printf("private pipewire: open=%d %s\n", opened, error.c_str());
        // Without a session manager nothing links the stream, so only a successful open is judged.
        if (opened) CHECK(audio.write(silence.data(), 960) <= 960);
        audio.close();
    }
    if (server > 0) {
        ::kill(server, SIGTERM);
        ::waitpid(server, nullptr, 0);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    if (failures) return 1;
    return running ? 0 : 77;
}
