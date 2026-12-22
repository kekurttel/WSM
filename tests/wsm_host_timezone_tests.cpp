// The PC's time zone handed to macOS: Windows names to IANA names, and what may reach a guest shell.
#include "wsm/host_timezone.hpp"

#include <cstdio>
#ifndef _WIN32
#include "wsm/platform/system.hpp"
#include <filesystem>
#include <fstream>
#endif

using namespace wsm::runtime;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

int main() {
    CHECK(valid_timezone_name("Asia/Bangkok"));
    CHECK(valid_timezone_name("America/Argentina/Buenos_Aires"));
    CHECK(valid_timezone_name("Etc/GMT+12"));
    CHECK(!valid_timezone_name(""));
    CHECK(!valid_timezone_name("/etc/passwd"));
    CHECK(!valid_timezone_name("-x"));
    CHECK(!valid_timezone_name("../../etc"));
    CHECK(!valid_timezone_name("Asia/Bangkok; reboot"));
    CHECK(!valid_timezone_name("$(reboot)"));

#ifdef _WIN32
    // The country picks the city within a Windows zone.
    CHECK(iana_timezone(L"SE Asia Standard Time", "TH") == "Asia/Bangkok");
    CHECK(iana_timezone(L"SE Asia Standard Time", "") == "Asia/Bangkok");
    CHECK(iana_timezone(L"SE Asia Standard Time", "ID") == "Asia/Jakarta");
    CHECK(iana_timezone(L"Pacific Standard Time", "US") == "America/Los_Angeles");
    CHECK(iana_timezone(L"No Such Time", "TH").empty());
    CHECK(iana_timezone(L"", "TH").empty());
#else
    {   // $TZ, then /etc/localtime's link, then /etc/timezone.
        namespace fs = std::filesystem;
        const fs::path etc = fs::temp_directory_path() / ("wsm-timezone-test-" + std::to_string(wsm::platform::process_id()));
        fs::create_directories(etc);
        CHECK(linux_timezone("", etc) == "UTC");                                  // no file at all: localtime(5)
        CHECK(linux_timezone("Asia/Bangkok", etc) == "Asia/Bangkok");
        CHECK(linux_timezone(":America/New_York", etc) == "America/New_York");
        CHECK(linux_timezone(":/usr/share/zoneinfo/Europe/Paris", etc) == "Europe/Paris");
        { std::ofstream(etc / "timezone") << "Europe/Istanbul\n"; }
        { std::ofstream(etc / "localtime") << "TZif2"; }                          // a copied file has no name
        CHECK(linux_timezone("", etc) == "Europe/Istanbul");
        fs::remove(etc / "localtime");
        fs::create_symlink("../usr/share/zoneinfo/Asia/Tokyo", etc / "localtime");
        CHECK(linux_timezone("", etc) == "Asia/Tokyo");                           // the link is what the C library reads
        CHECK(linux_timezone("CET-1CEST,M3.5.0,M10.5.0/3", etc) == "Asia/Tokyo"); // a rule isn't a name
        fs::remove(etc / "localtime");
        fs::create_symlink("/usr/share/zoneinfo/posix/America/Argentina/Buenos_Aires", etc / "localtime");
        CHECK(linux_timezone("", etc) == "America/Argentina/Buenos_Aires");
        fs::remove(etc / "localtime");
        fs::create_symlink("/usr/share/zoneinfo/x; reboot", etc / "localtime");
        { std::ofstream(etc / "timezone") << "$(reboot)\n"; }
        CHECK(linux_timezone("", etc).empty());
        fs::remove_all(etc);
    }
#endif

    const std::string here = host_timezone();
    CHECK(here.empty() || valid_timezone_name(here));
    std::printf("this PC: %s\n", here.c_str());

    CHECK(guest_timezone_command("Asia/Bangkok").find("z=Asia/Bangkok;") != std::string::npos);
    CHECK(guest_timezone_command("a b").empty());
    CHECK(guest_timezone_command("").empty());

    if (!failures) std::printf("host timezone: all checks passed\n");
    return failures ? 1 : 0;
}
