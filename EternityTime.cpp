#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
namespace fs = std::filesystem;

constexpr wchar_t title[] = L"영겁의 시간";
constexpr wchar_t windowClass[] = L"EternityTimeWindow";
constexpr WORD iconResource = 1;
constexpr int reconnectId = 1;
constexpr int quitId = 2;
constexpr UINT trayMessage = WM_APP + 1;
constexpr UINT resultMessage = WM_APP + 2;
constexpr std::streamoff logLimit = 4 * 1024 * 1024;

class Handle {
public:
    explicit Handle(HANDLE value) : value_(value) {}
    ~Handle() {
        if (valid()) {
            CloseHandle(value_);
        }
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    bool valid() const { return value_ && value_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const { return value_; }

private:
    HANDLE value_;
};

struct Game {
    std::vector<DWORD> pids;
    fs::path logDirectory;
};

Game findGame() {
    Game game;
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);

    if (!snapshot.valid() || !Process32FirstW(snapshot.get(), &entry)) {
        return game;
    }
    do {
        if (lstrcmpiW(entry.szExeFile, L"Hearthstone.exe") != 0) {
            continue;
        }
        game.pids.push_back(entry.th32ProcessID);
        if (game.logDirectory.empty()) {
            Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                       entry.th32ProcessID));
            wchar_t path[32768];
            DWORD length = static_cast<DWORD>(std::size(path));
            if (process.valid() &&
                QueryFullProcessImageNameW(process.get(), 0, path, &length)) {
                game.logDirectory = fs::path(path, path + length).parent_path() / L"Logs";
            }
        }
    } while (Process32NextW(snapshot.get(), &entry));
    return game;
}

fs::path latestNetworkLog(const fs::path& directory) {
    if (directory.empty()) {
        return {};
    }

    std::error_code error;
    fs::path latest;
    fs::file_time_type modified{};
    for (fs::directory_iterator it(directory, error), end;
         !error && it != end; it.increment(error)) {
        if (!it->path().filename().native().starts_with(L"Hearthstone_")) {
            continue;
        }

        const auto candidate = it->path() / L"GameNetLogger.log";
        std::error_code fileError;
        if (!fs::is_regular_file(candidate, fileError)) {
            continue;
        }
        const auto time = fs::last_write_time(candidate, fileError);
        if (!fileError && (latest.empty() || time > modified)) {
            latest = candidate;
            modified = time;
        }
    }

    const auto fallback = directory / L"GameNetLogger.log";
    if (latest.empty() && fs::is_regular_file(fallback, error)) {
        return fallback;
    }
    return latest;
}

struct Endpoint {
    IN_ADDR address;
    unsigned short port;
};

std::optional<Endpoint> readEndpoint(const fs::path& path) {
    std::ifstream log(path, std::ios::binary | std::ios::ate);
    if (!log || log.tellg() <= 0) {
        return std::nullopt;
    }

    const auto size = std::min<std::streamoff>(log.tellg(), logLimit);
    std::string tail(static_cast<std::size_t>(size), '\0');
    log.seekg(-size, std::ios::end);
    log.read(tail.data(), size);
    tail.resize(static_cast<std::size_t>(log.gcount()));

    constexpr std::string_view marker = "Network.GotoGameServe() - address=";
    const auto start = tail.rfind(marker);
    if (start == std::string::npos) {
        return std::nullopt;
    }

    std::string_view value(tail);
    value.remove_prefix(start + marker.size());
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
        return std::nullopt;
    }
    value.remove_prefix(first);
    value = value.substr(0, value.find_first_of(" \t\r\n,"));
    const auto colon = value.find(':');
    if (colon == std::string::npos) {
        return std::nullopt;
    }

    Endpoint endpoint{};
    const std::string address(value.substr(0, colon));
    const auto port = value.substr(colon + 1);
    unsigned int number{};
    const auto parsed = std::from_chars(port.data(), port.data() + port.size(), number);
    if (InetPtonA(AF_INET, address.c_str(), &endpoint.address) != 1 ||
        parsed.ec != std::errc{} || parsed.ptr != port.data() + port.size() ||
        number == 0 || number > 65535 || number == 80 || number == 443) {
        return std::nullopt;
    }
    endpoint.port = htons(static_cast<unsigned short>(number));
    return endpoint;
}

template <typename Table, typename Row>
std::optional<std::vector<Row>> tcpRows(ULONG family) {
    DWORD size = 0;
    if (GetExtendedTcpTable(nullptr, &size, FALSE, family, TCP_TABLE_OWNER_PID_ALL, 0)
        != ERROR_INSUFFICIENT_BUFFER) {
        return std::nullopt;
    }

    for (int attempt = 0; attempt < 3; ++attempt) {
        std::vector<unsigned char> buffer(size);
        const DWORD result = GetExtendedTcpTable(buffer.data(), &size, FALSE, family,
                                                 TCP_TABLE_OWNER_PID_ALL, 0);
        if (result == ERROR_INSUFFICIENT_BUFFER) {
            continue;
        }
        constexpr std::size_t offset = offsetof(Table, table);
        if (result != NO_ERROR || buffer.size() < offset) {
            break;
        }
        DWORD count{};
        std::memcpy(&count, buffer.data(), sizeof(count));
        if (count > (buffer.size() - offset) / sizeof(Row)) {
            break;
        }
        std::vector<Row> rows(count);
        if (count != 0) {
            std::memcpy(rows.data(), buffer.data() + offset, count * sizeof(Row));
        }
        return rows;
    }
    return std::nullopt;
}

enum class Result : WPARAM {
    Success, GameNotRunning, LogMissing, EndpointMissing, TcpError,
    NoConnection, Ambiguous, Ipv6, ResetFailed, Error
};

Result reconnect() {
    const auto game = findGame();
    if (game.pids.empty()) {
        return Result::GameNotRunning;
    }
    const auto log = latestNetworkLog(game.logDirectory);
    if (log.empty()) {
        return Result::LogMissing;
    }
    const auto endpoint = readEndpoint(log);
    if (!endpoint) {
        return Result::EndpointMissing;
    }

    const auto ownedByGame = [&game](DWORD pid) {
        return std::find(game.pids.begin(), game.pids.end(), pid) != game.pids.end();
    };

    const auto ipv4 = tcpRows<MIB_TCPTABLE_OWNER_PID, MIB_TCPROW_OWNER_PID>(AF_INET);
    if (!ipv4) {
        return Result::TcpError;
    }

    std::optional<MIB_TCPROW> connection;
    for (const auto& row : *ipv4) {
        if (row.dwState != MIB_TCP_STATE_ESTAB ||
            row.dwRemoteAddr != endpoint->address.s_addr ||
            static_cast<unsigned short>(row.dwRemotePort) != endpoint->port ||
            !ownedByGame(row.dwOwningPid)) {
            continue;
        }
        if (connection) {
            return Result::Ambiguous;
        }
        connection = MIB_TCPROW{MIB_TCP_STATE_DELETE_TCB, row.dwLocalAddr,
                                row.dwLocalPort, row.dwRemoteAddr, row.dwRemotePort};
    }
    if (connection) {
        return SetTcpEntry(&*connection) == NO_ERROR ? Result::Success : Result::ResetFailed;
    }

    const auto ipv6 = tcpRows<MIB_TCP6TABLE_OWNER_PID, MIB_TCP6ROW_OWNER_PID>(AF_INET6);
    if (ipv6) {
        constexpr unsigned char mappedPrefix[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        for (const auto& row : *ipv6) {
            if (row.dwState == MIB_TCP_STATE_ESTAB &&
                static_cast<unsigned short>(row.dwRemotePort) == endpoint->port &&
                ownedByGame(row.dwOwningPid) &&
                std::memcmp(row.ucRemoteAddr, mappedPrefix, sizeof(mappedPrefix)) == 0 &&
                std::memcmp(row.ucRemoteAddr + sizeof(mappedPrefix),
                            &endpoint->address, sizeof(endpoint->address)) == 0) {
                return Result::Ipv6;
            }
        }
    }
    return Result::NoConnection;
}

constexpr const wchar_t* messages[] = {
    L"재접속 요청 성공",
    L"하스스톤 미실행",
    L"게임 로그 파일 탐지 실패",
    L"서버 주소 추출 실패",
    L"TCP 연결 목록 조회 실패",
    L"활성 게임 탐지 실패",
    L"동일 서버 중복 연결 탐지",
    L"IPv6 서버 연결 감지",
    L"재접속 요청 실패",
    L"작업 처리 실패",
};

constexpr const wchar_t* successMessages[] = {
    L"시간 안에선 모든 것이 가능하다.",
    L"중요한 것은 지금 이 순간이다.",
    L"시간은 복잡한 거미줄 같은 것. 실오라기 하나하나에 집착하지 말라.",
    L"시간은... 일직선이라고 생각하느냐?",
    L"모든 시간을 보는 것은 나의 운명이자... 저주다.",
    L"우리의 마지막 만남일까, 첫 만남일까?",
    L"너 역시 맡은 역할이 있노라.",
    L"마음을 활짝 열고 다가오는 미래를 맞이해라.",
    L"시간의 모래는 풍요롭지만 귀중하지.",
    L"가장 중요한 것은 지금 이 순간이다.",
    L"진정한 시간의 길은 단 하나뿐.",
    L"1분은 충분한 시간이지. 1분이면 뒤집힐 결정과 번복을 하기에.",
    L"다른 때에 또 보자꾸나.",
    L"하나의 길은 반드시 지켜져야 한다.",
    L"현재에 집중하거라.",
    L"실타래를 당길 때는 잘 생각해야 한다.",
    L"피할 수 없는 사건들도 있지.",
    L"미래는 본래 의도된 대로 펼쳐질 것이다.",
    L"운명 사이에 서 있구나.",
};

constexpr const wchar_t* failureMessages[] = {
    L"너의 시간은… 끝났다!",
    L"시간 낭비다.",
    L"나는 무궁하지만, 네 시간은 끝났다.",
    L"아직 때가 되지 않았다.",
    L"시간의 흐름이 뒤틀렸다.",
    L"시간선을 찾을 수 없다.",
};

fs::path logPath(const wchar_t* variable) {
    const DWORD capacity = GetEnvironmentVariableW(variable, nullptr, 0);
    if (capacity == 0) {
        return {};
    }
    std::wstring directory(capacity, L'\0');
    const DWORD length = GetEnvironmentVariableW(variable, directory.data(), capacity);
    if (length == 0 || length >= capacity) {
        return {};
    }
    directory.resize(length);
    return fs::path(directory) / L"EternityTime.log";
}

class App {
public:
    App() {
        log_.open(logPath(L"LOCALAPPDATA"), std::ios::app);
        if (!log_) {
            log_.open(logPath(L"TEMP"), std::ios::app);
        }
        log_ << "EternityTime started" << std::endl;
    }

    ~App() {
        if (worker_.joinable()) {
            worker_.join();
        }
        log_ << "Application exited" << std::endl;
    }

    LRESULT message(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        if (message == taskbarCreated_) {
            Shell_NotifyIconW(NIM_ADD, &icon_);
            return 0;
        }

        switch (message) {
        case WM_CREATE: {
            if (!RegisterHotKey(window, reconnectId, MOD_NOREPEAT, VK_F8)) {
                MessageBoxW(window, L"F8 단축키 등록 실패.", title, MB_ICONERROR);
                return -1;
            }
            icon_.cbSize = sizeof(icon_);
            icon_.hWnd = window;
            icon_.uID = 1;
            icon_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
            icon_.uCallbackMessage = trayMessage;
            const auto instance = reinterpret_cast<HINSTANCE>(
                GetWindowLongPtrW(window, GWLP_HINSTANCE));
            icon_.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(iconResource),
                                                       IMAGE_ICON, 32, 32, LR_SHARED));
            icon_.hBalloonIcon = static_cast<HICON>(LoadImageW(
                instance, MAKEINTRESOURCEW(iconResource), IMAGE_ICON, 256, 256, LR_SHARED));
            if (!icon_.hBalloonIcon) {
                icon_.hBalloonIcon = icon_.hIcon;
            }
            lstrcpynW(icon_.szTip, title, static_cast<int>(std::size(icon_.szTip)));
            if (!Shell_NotifyIconW(NIM_ADD, &icon_)) {
                UnregisterHotKey(window, reconnectId);
                MessageBoxW(window, L"트레이 아이콘을 표시할 수 없습니다.", title, MB_ICONERROR);
                return -1;
            }
            notify(L"프로그램 실행 및 초기화 완료", successMessages[0]);
            return 0;
        }
        case WM_HOTKEY:
            if (wparam == reconnectId) {
                requestReconnect(window);
            }
            return 0;
        case trayMessage:
            if (lparam == WM_RBUTTONUP || lparam == WM_CONTEXTMENU) {
                showMenu(window);
            }
            return 0;
        case resultMessage:
            if (worker_.joinable() && wparam < std::size(messages)) {
                worker_.join();
                log_ << GetTickCount64() << " ms: Job status=" << wparam << std::endl;
                showResult(static_cast<Result>(wparam));
            }
            return 0;
        case WM_DESTROY:
            UnregisterHotKey(window, reconnectId);
            Shell_NotifyIconW(NIM_DELETE, &icon_);
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(window, message, wparam, lparam);
        }
    }

private:
    template <std::size_t size>
    const wchar_t* choose(const wchar_t* const (&lines)[size]) {
        return lines[std::uniform_int_distribution<std::size_t>(0, size - 1)(random_)];
    }

    void showResult(Result result) {
        const wchar_t* detail;
        switch (result) {
        case Result::Success:
            detail = choose(successMessages);
            break;
        case Result::GameNotRunning:
            detail = L"하스스톤을 먼저 실행해야 한다.";
            break;
        default:
            detail = choose(failureMessages);
            break;
        }
        notify(messages[static_cast<WPARAM>(result)], detail);
    }

    void requestReconnect(HWND window) {
        if (worker_.joinable()) {
            notify(L"너무 빠름", L"과거의 네 부모가 만나지 못하게 해 줄까?");
            return;
        }
        log_ << GetTickCount64() << " ms: F8 or menu requested" << std::endl;
        try {
            worker_ = std::thread([window] {
                Result result = Result::Error;
                try {
                    result = reconnect();
                } catch (const std::exception&) {
                }
                PostMessageW(window, resultMessage, static_cast<WPARAM>(result), 0);
            });
        } catch (const std::system_error&) {
            notify(L"작업 스레드 생성 실패", choose(failureMessages));
        }
    }

    void showMenu(HWND window) {
        HMENU menu = CreatePopupMenu();
        if (!menu) {
            return;
        }
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, title);
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        const UINT reconnectFlags = worker_.joinable() ? MF_GRAYED : MF_ENABLED;
        AppendMenuW(menu, MF_STRING | reconnectFlags, reconnectId, L"재접속 실행 (F8)");
        AppendMenuW(menu, MF_STRING, quitId, L"종료");
        POINT cursor{};
        GetCursorPos(&cursor);
        SetForegroundWindow(window);
        const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY,
                                            cursor.x, cursor.y, 0, window, nullptr);
        DestroyMenu(menu);
        PostMessageW(window, WM_NULL, 0, 0);
        if (command == reconnectId) {
            requestReconnect(window);
        } else if (command == quitId) {
            DestroyWindow(window);
        }
    }

    void notify(const wchar_t* status, const wchar_t* detail) const {
        NOTIFYICONDATAW notification = icon_;
        notification.uFlags = NIF_INFO;
        notification.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON;
        lstrcpynW(notification.szInfoTitle, status,
                  static_cast<int>(std::size(notification.szInfoTitle)));
        lstrcpynW(notification.szInfo, detail,
                  static_cast<int>(std::size(notification.szInfo)));
        Shell_NotifyIconW(NIM_MODIFY, &notification);
    }

    const UINT taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
    NOTIFYICONDATAW icon_{};
    std::ofstream log_;
    std::thread worker_;
    std::mt19937 random_{static_cast<std::mt19937::result_type>(GetTickCount64())};
};

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
        const auto* creation = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(window, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(creation->lpCreateParams));
    }
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    return app ? app->message(window, message, wparam, lparam)
               : DefWindowProcW(window, message, wparam, lparam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    Handle mutex(CreateMutexW(nullptr, FALSE, L"EternityTime_HS_2026"));
    const DWORD mutexStatus = GetLastError();
    if (!mutex.valid()) {
        return 1;
    }
    if (mutexStatus == ERROR_ALREADY_EXISTS) {
        return 0;
    }

    App app;
    WNDCLASSW window{};
    window.lpfnWndProc = windowProc;
    window.hInstance = instance;
    window.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(iconResource));
    window.lpszClassName = windowClass;
    if (!RegisterClassW(&window) ||
        !CreateWindowExW(0, windowClass, title, WS_OVERLAPPED, 0, 0, 0, 0,
                         nullptr, nullptr, instance, &app)) {
        return 1;
    }

    MSG message{};
    BOOL result;
    while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return result < 0 ? 1 : 0;
}
