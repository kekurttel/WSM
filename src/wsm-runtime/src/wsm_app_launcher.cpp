// wsmlaunch.exe — the target of every Mac app's Start menu and Desktop shortcut.
//
// A GUI-subsystem executable, so clicking a shortcut never flashes a console. It makes sure the
// WSM service is running, asks it to open the app (the service wakes the macOS runtime when it
// is asleep), and returns. If something goes wrong it says so in a normal Windows dialog.
//
//   wsmlaunch.exe <bundle-id>          open an installed Mac app
//   wsmlaunch.exe --install <file>     install a .dmg/.pkg/.zip/.app (Explorer double-click)
//   wsmlaunch.exe --background         start WSM's service at sign-in (warms the runtime)
#ifdef _WIN32   // the Linux host's is linux/wsm_app_launcher_main.cpp
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>

#include "wsm/service_port.hpp"

#include <filesystem>
#include <string>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

std::wstring exe_dir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path().wstring();
}

SOCKET connect_wsmd() {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(17421);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { closesocket(s); return INVALID_SOCKET; }
    return s;
}

bool ensure_service() {
    if (wsm::runtime::service_listening()) return true;
    std::wstring path = exe_dir() + L"\\wsmd.exe";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(path.c_str(), nullptr, nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS,
                        nullptr, exe_dir().c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread);
    bool up = false, exited = false;
    for (int i = 0; i < 100 && !up && !exited; ++i) {
        exited = WaitForSingleObject(pi.hProcess, 100) == WAIT_OBJECT_0;
        up = wsm::runtime::service_listening();
    }
    CloseHandle(pi.hProcess);
    return up;
}

// Why the service isn't there: another program on its port (#258), else `fallback`.
std::wstring service_error(const wchar_t* fallback) {
    const std::wstring conflict = wsm::runtime::port_conflict_message();
    return conflict.empty() ? fallback : conflict;
}

std::string post(const std::string& path, const std::string& body) {
    SOCKET s = connect_wsmd();
    if (s == INVALID_SOCKET) return {};
    DWORD to = 60000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    std::string req = "POST " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: text/plain\r\nContent-Length: " +
                      std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    send(s, req.data(), static_cast<int>(req.size()), 0);
    std::string resp; char buf[4096]; int n;
    while ((n = recv(s, buf, sizeof(buf), 0)) > 0) resp.append(buf, n);
    closesocket(s);
    auto p = resp.find("\r\n\r\n");
    return p == std::string::npos ? resp : resp.substr(p + 4);
}

std::string json_field(const std::string& json, const std::string& key) {
    auto k = json.find("\"" + key + "\":\"");
    if (k == std::string::npos) return {};
    k += key.size() + 4;
    auto e = json.find('"', k);
    return e == std::string::npos ? std::string{} : json.substr(k, e - k);
}

void error_box(const std::wstring& msg) {
    MessageBoxW(nullptr, msg.c_str(), L"WSM", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
}

std::wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

} // namespace

std::string get(const std::string& path) {
    SOCKET s = connect_wsmd();
    if (s == INVALID_SOCKET) return {};
    DWORD to = 10000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    std::string req = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    send(s, req.data(), static_cast<int>(req.size()), 0);
    std::string resp; char buf[4096]; int n;
    while ((n = recv(s, buf, sizeof(buf), 0)) > 0) resp.append(buf, n);
    closesocket(s);
    auto p = resp.find("\r\n\r\n");
    return p == std::string::npos ? resp : resp.substr(p + 4);
}

int json_int(const std::string& json, const std::string& key) {
    auto k = json.find("\"" + key + "\":");
    return k == std::string::npos ? 0 : std::atoi(json.c_str() + k + key.size() + 3);
}

std::string utf8(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

// Progress dialog for an install started from Explorer. The service does the work; this
// polls its status and closes when the app is installed (the app then opens by itself).
struct InstallUi { std::string result; std::wstring title; };

HRESULT CALLBACK install_cb(HWND h, UINT msg, WPARAM, LPARAM, LONG_PTR ref) {
    auto* ui = reinterpret_cast<InstallUi*>(ref);
    if (msg == TDN_CREATED) {
        SendMessageW(h, TDM_SET_PROGRESS_BAR_RANGE, 0, MAKELPARAM(0, 100));
    } else if (msg == TDN_TIMER) {
        std::string st = get("/api/apps/install/status");
        if (st.empty()) return S_OK;
        SendMessageW(h, TDM_SET_PROGRESS_BAR_POS, json_int(st, "percent"), 0);
        std::wstring stage = widen(json_field(st, "stage"));
        SendMessageW(h, TDM_SET_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(stage.c_str()));
        if (st.find("\"done\":true") != std::string::npos) {
            ui->result = st;
            SendMessageW(h, TDM_CLICK_BUTTON, IDOK, 0);
        }
    }
    return S_OK;
}

int install(const std::wstring& file) {
    std::wstring name = std::filesystem::path(file).filename().wstring();
    std::string r = post("/api/apps/install", utf8(file));
    if (r.empty()) { error_box(L"WSM's service didn't respond."); return 1; }
    if (r.find("\"ok\":false") != std::string::npos) { error_box(widen(json_field(r, "error"))); return 1; }

    InstallUi ui;
    TASKDIALOGCONFIG c{};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_SHOW_PROGRESS_BAR | TDF_CALLBACK_TIMER | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    c.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    c.pszWindowTitle = L"WSM";
    std::wstring head = L"Installing " + name;
    c.pszMainInstruction = head.c_str();
    c.pszContent = L"Getting ready";
    c.pszFooter = L"You can close this window. The app opens when it's ready.";
    c.pfCallback = install_cb;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&ui);
    using TdiFn = HRESULT(WINAPI*)(const TASKDIALOGCONFIG*, int*, int*, BOOL*);
    HMODULE cc = LoadLibraryW(L"comctl32.dll");
    auto tdi = cc ? reinterpret_cast<TdiFn>(GetProcAddress(cc, "TaskDialogIndirect")) : nullptr;
    if (tdi) {
        tdi(&c, nullptr, nullptr, nullptr);
    } else {
        for (int i = 0; i < 3600 && ui.result.empty(); ++i) {
            Sleep(1000);
            std::string st = get("/api/apps/install/status");
            if (st.find("\"done\":true") != std::string::npos) ui.result = st;
        }
    }
    if (!ui.result.empty() && ui.result.find("\"ok\":false") != std::string::npos) {
        error_box(widen(json_field(ui.result, "error")));
        return 1;
    }
    return 0;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc < 2) { error_box(L"This shortcut doesn't name an app. Remove it and add the app again in WSM."); return 2; }
    if (std::wstring(argv[1]) == L"--background") {
        WSADATA w{}; WSAStartup(MAKEWORD(2, 2), &w);
        ensure_service();
        return 0;
    }
    if (std::wstring(argv[1]) == L"--install" || std::wstring(argv[1]) == L"open") {
        if (argc < 3) return 2;
        WSADATA w{}; WSAStartup(MAKEWORD(2, 2), &w);
        if (!ensure_service()) { error_box(service_error(L"WSM's service couldn't start.")); return 1; }
        AllowSetForegroundWindow(ASFW_ANY);
        return install(argv[2]);
    }
    std::wstring wid = argv[1];
    std::string id(wid.begin(), wid.end());

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    if (!ensure_service()) { error_box(service_error(L"The macOS runtime couldn't start. Open WSM to see what's wrong.")); return 1; }

    // Let the service bring the app's window to the front (the user just clicked its shortcut).
    AllowSetForegroundWindow(ASFW_ANY);
    std::string r = post("/api/apps/launch", id);
    WSACleanup();
    if (r.empty()) { error_box(L"The macOS runtime didn't respond. Open WSM to see what's wrong."); return 1; }
    if (r.find("\"ok\":false") != std::string::npos) {
        std::string e = json_field(r, "error");
        error_box(e.empty() ? L"The app couldn't be opened." : widen(e));
        return 1;
    }
    return 0;
}
#endif
