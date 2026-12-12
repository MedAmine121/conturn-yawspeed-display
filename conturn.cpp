#define _CRT_SECURE_NO_WARNINGS
#include <cwchar>
#include <cwctype>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <algorithm>
#include <utility>
#include <initializer_list>
#define NOMINMAX
// clang-format off
#include <windows.h>
// clang-format on
#include <pathcch.h>
#include <shlobj.h>
#include <shlwapi.h>

#ifdef _MSC_VER
#pragma comment(lib, "version.lib")
#pragma comment(lib, "pathcch.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "gdi32.lib")
#endif

namespace common {

namespace win32 {

const auto SHELL_TASKBAR_CREATED_MSG = RegisterWindowMessageW(L"TaskbarCreated");

HWND create_window(const wchar_t *class_name, const wchar_t *window_name, WNDPROC proc)
{
    auto instance = GetModuleHandle(nullptr);

    WNDCLASSEXW cls = {};
    cls.cbSize = sizeof(WNDCLASSEX);
    cls.lpfnWndProc = proc;
    cls.hInstance = instance;
    cls.lpszClassName = class_name;
    RegisterClassExW(&cls);

    return CreateWindowExW(0, class_name, window_name, 0, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
}

void open_folder_and_select(const wchar_t *path)
{
    PIDLIST_ABSOLUTE item;
    SFGAOF sfgaof;
    if (S_OK != SHParseDisplayName(path, nullptr, &item, 0, &sfgaof)) {
        return;
    }
    SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
    CoTaskMemFree(item);
}

}

}

using namespace common;

inline constexpr size_t CFG_MAX_COUNT = 8192;
inline constexpr size_t CON_LINE_MAX_COUNT = 8192;
inline constexpr size_t CON_VAR_MAX_COUNT = 256;

struct VersionInfo
{
    wchar_t name[128];
    wchar_t title[128];
    wchar_t version[128];
    wchar_t copyright[128];

    static VersionInfo load(const wchar_t *path)
    {
        VersionInfo info;

        DWORD handle;
        auto size = GetFileVersionInfoSizeW(path, &handle);

        auto buffer = std::malloc(size);

        GetFileVersionInfoW(path, handle, size, buffer);

        UINT count;
        wchar_t *s;

        VerQueryValueW(buffer, L"\\StringFileInfo\\040904E4\\InternalName", reinterpret_cast<void **>(&s), &count);
        std::swprintf(info.name, std::size(info.name), L"%s", s);

        VerQueryValueW(buffer, L"\\StringFileInfo\\040904E4\\ProductName", reinterpret_cast<void **>(&s), &count);
        std::swprintf(info.title, std::size(info.title), L"%s", s);

        VerQueryValueW(buffer, L"\\StringFileInfo\\040904E4\\ProductVersion", reinterpret_cast<void **>(&s), &count);
        std::swprintf(info.version, std::size(info.version), L"%s", s);

        VerQueryValueW(buffer, L"\\StringFileInfo\\040904E4\\LegalCopyright", reinterpret_cast<void **>(&s), &count);
        std::swprintf(info.copyright, std::size(info.copyright), L"%s", s);

        std::free(buffer);

        return info;
    }
};

struct ConLogPipe
{
    static std::optional<ConLogPipe> try_create(const wchar_t *path)
    {
        // https://stackoverflow.com/a/38413449

        SECURITY_DESCRIPTOR sd;
        InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
        SetSecurityDescriptorDacl(&sd, true, nullptr, false);

        SECURITY_ATTRIBUTES sa;
        sa.nLength = sizeof(SECURITY_ATTRIBUTES);
        sa.lpSecurityDescriptor = &sd;
        sa.bInheritHandle = false;

        auto pipe = CreateNamedPipeW(path, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, sizeof(buffer), sizeof(buffer), 0, &sa);
        if (pipe == INVALID_HANDLE_VALUE) {
            return std::nullopt;
        }

        auto event = CreateEventW(nullptr, true, true, nullptr);
        return ConLogPipe(pipe, event);
    }

    auto event()
    {
        return overlapped.hEvent;
    }

    auto connected()
    {
        return (state == State::READING);
    }

    auto client_pid()
    {
        return client_pid_;
    }

    bool get_next_line(char (&line)[CON_LINE_MAX_COUNT])
    {
    loop:
        if (pending) {
            DWORD transferred;
            auto success = GetOverlappedResult(pipe, &overlapped, &transferred, false);

            if (success) {
                switch (state) {
                case State::CONNECTING:
                    state = State::READING;
                    pending = false;
                    GetNamedPipeClientProcessId(pipe, &client_pid_);
                    goto loop;
                case State::READING:
                    buffer_count += transferred;
                    pending = false;
                    goto loop;
                }
            }

            switch (GetLastError()) {
            case ERROR_IO_INCOMPLETE:
                return false;
            }

            switch (state) {
            case State::CONNECTING:
                pending = false;
                goto loop;
            case State::READING:
                state = State::DISCONNECTING;
                pending = false;
                goto loop;
            }
        }

        switch (state) {
        case State::CONNECTING:
            ConnectNamedPipe(pipe, &overlapped);

            switch (GetLastError()) {
            case ERROR_IO_PENDING:
                pending = true;
                return false;
            case ERROR_PIPE_CONNECTED:
                state = State::READING;
                goto loop;
            default:
                return false;
            }
        case State::READING:
            {
                for (size_t i = 0; i < buffer_count; ++i) {
                    if (buffer[i] == '\n') {
                        std::strncpy(line, buffer, i - 1);
                        line[i - 1] = '\0';

                        std::memmove(buffer, buffer + (i + 1), (std::size(buffer) - (i + 1)) * sizeof(*buffer));
                        buffer_count -= i + 1;

                        return true;
                    }
                }

                DWORD read;
                auto success = ReadFile(pipe, buffer + buffer_count, (std::size(buffer) - buffer_count - 1) * sizeof(*buffer), &read, &overlapped);

                if (success) {
                    buffer_count += read;
                    goto loop;
                }

                switch (GetLastError()) {
                case ERROR_IO_PENDING:
                    pending = true;
                    return false;
                default:
                    state = State::DISCONNECTING;
                    goto loop;
                }
            }
        case State::DISCONNECTING:
            DisconnectNamedPipe(pipe);
            state = State::CONNECTING;
            goto loop;
        }
    }

private:
    ConLogPipe(HANDLE pipe_, HANDLE event)
    {
        pending = false;
        state = State::CONNECTING;
        pipe = pipe_;

        overlapped = {};
        overlapped.hEvent = event;

        buffer_count = 0;
    }

    enum class State
    {
        CONNECTING,
        READING,
        DISCONNECTING
    };

    bool pending;
    State state;
    HANDLE pipe;
    OVERLAPPED overlapped;
    DWORD client_pid_;
    char buffer[CON_LINE_MAX_COUNT];
    size_t buffer_count;
};

struct CtrlSignalHandler
{
    CtrlSignalHandler(HWND hwnd_)
    {
        hwnd = hwnd_;
        event = CreateEventW(nullptr, false, false, nullptr);

        SetConsoleCtrlHandler(proc, true);
    }

    void done()
    {
        SetEvent(event);
    }

private:
    static BOOL proc(DWORD dwCtrlType)
    {
        switch (dwCtrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
            PostMessageW(hwnd, WM_QUIT, 0, 0);
            WaitForSingleObject(event, INFINITE);
            return true;
        }
        return false;
    }

    static inline HWND hwnd;
    static inline HANDLE event;
};

struct TrayIcon
{
    using CreateMenu_t = HMENU (*)();

    TrayIcon(HWND hwnd, const wchar_t *tip, CreateMenu_t create_menu_)
    {
        data = {};
        data.uVersion = NOTIFYICON_VERSION_4;
        data.cbSize = sizeof(data);
        data.hWnd = hwnd;
        data.uID = 1;
        data.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP | NIF_MESSAGE;
        data.uCallbackMessage = WINDOW_MSG;
        data.hIcon = static_cast<HICON>(::LoadImageW(GetModuleHandle(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));

        create_menu = create_menu_;

        Shell_NotifyIconW(NIM_ADD, &data);
        Shell_NotifyIconW(NIM_SETVERSION, &data);
    }

    ~TrayIcon()
    {
        Shell_NotifyIconW(NIM_DELETE, &data);
    }

    void set_tip(const wchar_t *tip)
    {
        std::swprintf(data.szTip, std::size(data.szTip), L"%s", tip);
        Shell_NotifyIconW(NIM_MODIFY, &data);
    }

    bool handle_msg(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
    {
        if (uMsg == win32::SHELL_TASKBAR_CREATED_MSG) {
            Shell_NotifyIconW(NIM_ADD, &data);
            Shell_NotifyIconW(NIM_SETVERSION, &data);
            return true;
        }

        switch (uMsg) {
        case WINDOW_MSG:
            switch (LOWORD(lParam)) {
            case WM_CONTEXTMENU:
                {
                    auto menu = create_menu();

                    POINT point;
                    GetCursorPos(&point);

                    SetForegroundWindow(hwnd);
                    TrackPopupMenuEx(menu, TPM_LEFTBUTTON | TPM_LEFTALIGN | TPM_BOTTOMALIGN, point.x, point.y, hwnd, nullptr);
                    PostMessageW(hwnd, WM_NULL, 0, 0);

                    DestroyMenu(menu);
                }
                break;
            }
        default:
            return false;
        }
    }

private:
    static constexpr auto WINDOW_MSG = WM_USER + 0;

    NOTIFYICONDATAW data;

    CreateMenu_t create_menu;
};

namespace overlay_config {

inline constexpr int DEFAULT_X = 40;
inline constexpr int DEFAULT_Y = 40;
inline constexpr int DEFAULT_FONT_SIZE = 80;
inline constexpr int MIN_FONT_SIZE = 1;
inline constexpr int MAX_FONT_SIZE = 500;
inline constexpr COLORREF DEFAULT_FONT_COLOR = RGB(255, 255, 255);
inline constexpr const wchar_t *DEFAULT_FONT_COLOR_STR = L"#FFFFFF";
inline constexpr const wchar_t *DEFAULT_FONT_FAMILY = L"Segoe UI";
inline constexpr const wchar_t *MISSING_SENTINEL = L"\x01__MISSING__\x01";

using IniKey = std::pair<const wchar_t *, const wchar_t *>;

struct FontEnumState
{
    const wchar_t *target;
    wchar_t matched[LF_FACESIZE];
    bool found;
};

inline int CALLBACK enum_font_family_proc(const LOGFONTW *lpelfe, const TEXTMETRICW *, DWORD, LPARAM lParam)
{
    auto *state = reinterpret_cast<FontEnumState *>(lParam);
    if (lpelfe && _wcsicmp(lpelfe->lfFaceName, state->target) == 0) {
        std::swprintf(state->matched, std::size(state->matched), L"%s", lpelfe->lfFaceName);
        state->found = true;
        return 0;
    }
    return 1;
}

inline void trim_range(const wchar_t *str, const wchar_t *&out_start, const wchar_t *&out_end)
{
    out_start = str;
    while (*out_start && std::iswspace(static_cast<wint_t>(*out_start))) {
        ++out_start;
    }
    out_end = out_start + std::wcslen(out_start);
    while (out_end > out_start && std::iswspace(static_cast<wint_t>(*(out_end - 1)))) {
        --out_end;
    }
}

inline bool resolve_installed_font_family(const wchar_t *raw, wchar_t (&out_family)[LF_FACESIZE])
{
    if (!raw) {
        return false;
    }

    const wchar_t *start = nullptr;
    const wchar_t *end = nullptr;
    trim_range(raw, start, end);

    size_t len = static_cast<size_t>(end - start);
    if (len == 0 || len >= LF_FACESIZE || start[0] == L'@') {
        return false;
    }

    wchar_t trimmed[LF_FACESIZE] = {};
    std::copy_n(start, len, trimmed);
    trimmed[len] = L'\0';

    HDC hdc = GetDC(nullptr);
    if (!hdc) {
        return false;
    }

    LOGFONTW lf = {};
    lf.lfCharSet = DEFAULT_CHARSET;
    std::copy_n(trimmed, len + 1, lf.lfFaceName);

    FontEnumState state = {trimmed, L"", false};
    EnumFontFamiliesExW(hdc, &lf, enum_font_family_proc, reinterpret_cast<LPARAM>(&state), 0);
    ReleaseDC(nullptr, hdc);

    if (state.found) {
        std::swprintf(out_family, std::size(out_family), L"%s", state.matched);
        return true;
    }
    return false;
}

inline std::optional<int> parse_int(const wchar_t *str)
{
    if (!str) {
        return std::nullopt;
    }

    const wchar_t *start = nullptr;
    const wchar_t *end = nullptr;
    trim_range(str, start, end);
    if (start == end) {
        return std::nullopt;
    }

    errno = 0;
    wchar_t *parse_end = nullptr;
    long val = std::wcstol(start, &parse_end, 10);
    if (parse_end != end || errno == ERANGE || val < INT_MIN || val > INT_MAX) {
        return std::nullopt;
    }
    return static_cast<int>(val);
}

inline int hex_digit_value(wchar_t c)
{
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
    return 10 + (c - L'A');
}

inline std::optional<COLORREF> parse_color(const wchar_t *str)
{
    if (!str) {
        return std::nullopt;
    }

    const wchar_t *start = nullptr;
    const wchar_t *end = nullptr;
    trim_range(str, start, end);
    size_t len = static_cast<size_t>(end - start);
    if (len == 0 || len >= 64) {
        return std::nullopt;
    }

    wchar_t trimmed[64] = {};
    std::copy_n(start, len, trimmed);
    trimmed[len] = L'\0';

    struct NamedColor {
        const wchar_t *name;
        COLORREF color;
    };
    static constexpr NamedColor NAMED_COLORS[] = {
        {L"white",   RGB(255, 255, 255)},
        {L"black",   RGB(0, 0, 0)},
        {L"red",     RGB(255, 0, 0)},
        {L"green",   RGB(0, 128, 0)},
        {L"lime",    RGB(0, 255, 0)},
        {L"blue",    RGB(0, 0, 255)},
        {L"yellow",  RGB(255, 255, 0)},
        {L"cyan",    RGB(0, 255, 255)},
        {L"aqua",    RGB(0, 255, 255)},
        {L"magenta", RGB(255, 0, 255)},
        {L"fuchsia", RGB(255, 0, 255)},
        {L"orange",  RGB(255, 165, 0)},
        {L"purple",  RGB(128, 0, 128)},
        {L"pink",    RGB(255, 192, 203)},
        {L"gray",    RGB(128, 128, 128)},
        {L"grey",    RGB(128, 128, 128)},
    };
    for (const auto &entry : NAMED_COLORS) {
        if (_wcsicmp(trimmed, entry.name) == 0) {
            return entry.color;
        }
    }

    if (std::wcschr(trimmed, L',') != nullptr) {
        int channels[3] = {};
        const wchar_t *p = trimmed;
        for (int i = 0; i < 3; ++i) {
            while (*p && std::iswspace(static_cast<wint_t>(*p))) {
                ++p;
            }
            if (*p < L'0' || *p > L'9') {
                return std::nullopt;
            }
            int val = 0;
            while (*p >= L'0' && *p <= L'9') {
                val = val * 10 + (*p - L'0');
                if (val > 255) {
                    return std::nullopt;
                }
                ++p;
            }
            channels[i] = val;
            while (*p && std::iswspace(static_cast<wint_t>(*p))) {
                ++p;
            }
            if (i < 2) {
                if (*p != L',') {
                    return std::nullopt;
                }
                ++p;
            } else if (*p != L'\0') {
                return std::nullopt;
            }
        }
        return RGB(channels[0], channels[1], channels[2]);
    }

    const wchar_t *hex = trimmed;
    size_t hex_len = len;
    bool allow_short = false;
    if (hex[0] == L'#') {
        ++hex;
        --hex_len;
        allow_short = true;
    } else if (hex_len >= 2 && hex[0] == L'0' && (hex[1] == L'x' || hex[1] == L'X')) {
        hex += 2;
        hex_len -= 2;
    }

    if (hex_len != 6 && !(allow_short && hex_len == 3)) {
        return std::nullopt;
    }

    for (size_t i = 0; i < hex_len; ++i) {
        if (!std::iswxdigit(static_cast<wint_t>(hex[i]))) {
            return std::nullopt;
        }
    }

    if (hex_len == 3) {
        int r = hex_digit_value(hex[0]) * 17;
        int g = hex_digit_value(hex[1]) * 17;
        int b = hex_digit_value(hex[2]) * 17;
        return RGB(r, g, b);
    }

    int r = (hex_digit_value(hex[0]) << 4) | hex_digit_value(hex[1]);
    int g = (hex_digit_value(hex[2]) << 4) | hex_digit_value(hex[3]);
    int b = (hex_digit_value(hex[4]) << 4) | hex_digit_value(hex[5]);
    return RGB(r, g, b);
}

inline bool ini_has_any_key(const wchar_t *ini_path, std::initializer_list<IniKey> locations)
{
    wchar_t buffer[256];
    for (const auto &[section, key] : locations) {
        GetPrivateProfileStringW(section, key, MISSING_SENTINEL, buffer, static_cast<DWORD>(std::size(buffer)), ini_path);
        if (std::wcscmp(buffer, MISSING_SENTINEL) != 0) {
            return true;
        }
    }
    return false;
}

inline int read_ini_int(const wchar_t *ini_path, std::initializer_list<IniKey> locations, int default_val)
{
    wchar_t buffer[256];
    for (const auto &[section, key] : locations) {
        GetPrivateProfileStringW(section, key, MISSING_SENTINEL, buffer, static_cast<DWORD>(std::size(buffer)), ini_path);
        if (std::wcscmp(buffer, MISSING_SENTINEL) != 0) {
            auto parsed = parse_int(buffer);
            return parsed ? *parsed : default_val;
        }
    }
    return default_val;
}

inline int read_ini_font_size(const wchar_t *ini_path, std::initializer_list<IniKey> locations)
{
    int val = read_ini_int(ini_path, locations, DEFAULT_FONT_SIZE);
    return (val >= MIN_FONT_SIZE && val <= MAX_FONT_SIZE) ? val : DEFAULT_FONT_SIZE;
}

inline COLORREF read_ini_color(const wchar_t *ini_path, std::initializer_list<IniKey> locations, COLORREF default_val)
{
    wchar_t buffer[256];
    for (const auto &[section, key] : locations) {
        GetPrivateProfileStringW(section, key, MISSING_SENTINEL, buffer, static_cast<DWORD>(std::size(buffer)), ini_path);
        if (std::wcscmp(buffer, MISSING_SENTINEL) != 0) {
            auto parsed = parse_color(buffer);
            return parsed ? *parsed : default_val;
        }
    }
    return default_val;
}

inline void read_ini_font_family(const wchar_t *ini_path, std::initializer_list<IniKey> locations, wchar_t (&out_family)[LF_FACESIZE])
{
    std::swprintf(out_family, std::size(out_family), L"%s", DEFAULT_FONT_FAMILY);

    wchar_t buffer[256];
    for (const auto &[section, key] : locations) {
        GetPrivateProfileStringW(section, key, MISSING_SENTINEL, buffer, static_cast<DWORD>(std::size(buffer)), ini_path);
        if (std::wcscmp(buffer, MISSING_SENTINEL) != 0) {
            if (!resolve_installed_font_family(buffer, out_family)) {
                std::swprintf(out_family, std::size(out_family), L"%s", DEFAULT_FONT_FAMILY);
            }
            return;
        }
    }
}

inline void ensure_ini_overlay_defaults(const wchar_t *ini_path, const wchar_t *app_section)
{
    bool has_x = ini_has_any_key(ini_path, {
        {L"Overlay", L"X"},
        {app_section, L"OverlayX"},
        {app_section, L"X"}
    });

    bool has_y = ini_has_any_key(ini_path, {
        {L"Overlay", L"Y"},
        {app_section, L"OverlayY"},
        {app_section, L"Y"}
    });

    bool has_font_size = ini_has_any_key(ini_path, {
        {L"Overlay", L"FontSize"},
        {L"Overlay", L"Size"},
        {app_section, L"OverlayFontSize"},
        {app_section, L"FontSize"}
    });

    bool has_font_color = ini_has_any_key(ini_path, {
        {L"Overlay", L"FontColor"},
        {L"Overlay", L"Color"},
        {app_section, L"OverlayFontColor"},
        {app_section, L"FontColor"}
    });

    bool has_font_family = ini_has_any_key(ini_path, {
        {L"Overlay", L"FontFamily"},
        {L"Overlay", L"Font"},
        {app_section, L"OverlayFontFamily"},
        {app_section, L"FontFamily"}
    });

    if (!has_x) {
        WritePrivateProfileStringW(L"Overlay", L"X", L"40", ini_path);
    }
    if (!has_y) {
        WritePrivateProfileStringW(L"Overlay", L"Y", L"40", ini_path);
    }
    if (!has_font_size) {
        WritePrivateProfileStringW(L"Overlay", L"FontSize", L"80", ini_path);
    }
    if (!has_font_color) {
        WritePrivateProfileStringW(L"Overlay", L"FontColor", DEFAULT_FONT_COLOR_STR, ini_path);
    }
    if (!has_font_family) {
        WritePrivateProfileStringW(L"Overlay", L"FontFamily", DEFAULT_FONT_FAMILY, ini_path);
    }
}

inline constexpr ULONGLONG HOT_RELOAD_DEBOUNCE_MS = 5000;

struct OverlayConfig
{
    int x = DEFAULT_X;
    int y = DEFAULT_Y;
    int font_size = DEFAULT_FONT_SIZE;
    COLORREF font_color = DEFAULT_FONT_COLOR;
    wchar_t font_family[LF_FACESIZE] = L"Segoe UI";

    bool operator==(const OverlayConfig &other) const
    {
        return x == other.x
            && y == other.y
            && font_size == other.font_size
            && font_color == other.font_color
            && std::wcscmp(font_family, other.font_family) == 0;
    }

    bool operator!=(const OverlayConfig &other) const
    {
        return !(*this == other);
    }
};

inline std::optional<std::uint64_t> compute_file_hash(const wchar_t *path)
{
    HANDLE file = CreateFileW(
        path,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (file == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }

    std::uint64_t hash = 14695981039346656037ULL;
    constexpr std::uint64_t FNV_PRIME = 1099511628211ULL;

    std::uint8_t buffer[4096];
    DWORD bytes_read = 0;
    while (ReadFile(file, buffer, sizeof(buffer), &bytes_read, nullptr)) {
        if (bytes_read == 0) {
            CloseHandle(file);
            return hash;
        }
        for (DWORD i = 0; i < bytes_read; ++i) {
            hash ^= buffer[i];
            hash *= FNV_PRIME;
        }
    }

    CloseHandle(file);
    return std::nullopt;
}

inline OverlayConfig load_overlay_config(const wchar_t *ini_path, const wchar_t *app_section)
{
    // Flush Win32's per-process INI cache so external edits are visible on reload.
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, ini_path);

    OverlayConfig cfg;
    cfg.x = read_ini_int(ini_path, {
        {L"Overlay", L"X"},
        {app_section, L"OverlayX"},
        {app_section, L"X"}
    }, DEFAULT_X);

    cfg.y = read_ini_int(ini_path, {
        {L"Overlay", L"Y"},
        {app_section, L"OverlayY"},
        {app_section, L"Y"}
    }, DEFAULT_Y);

    cfg.font_size = read_ini_font_size(ini_path, {
        {L"Overlay", L"FontSize"},
        {L"Overlay", L"Size"},
        {app_section, L"OverlayFontSize"},
        {app_section, L"FontSize"}
    });

    cfg.font_color = read_ini_color(ini_path, {
        {L"Overlay", L"FontColor"},
        {L"Overlay", L"Color"},
        {app_section, L"OverlayFontColor"},
        {app_section, L"FontColor"}
    }, DEFAULT_FONT_COLOR);

    read_ini_font_family(ini_path, {
        {L"Overlay", L"FontFamily"},
        {L"Overlay", L"Font"},
        {app_section, L"OverlayFontFamily"},
        {app_section, L"FontFamily"}
    }, cfg.font_family);

    return cfg;
}

}

struct OsdOverlay
{
    explicit OsdOverlay(const overlay_config::OverlayConfig &cfg = {})
    {
        auto instance = GetModuleHandle(nullptr);

        WNDCLASSEXW cls = {};
        cls.cbSize = sizeof(WNDCLASSEX);
        cls.lpfnWndProc = proc;
        cls.hInstance = instance;
        cls.lpszClassName = L"ConturnOSD";
        cls.hbrBackground = nullptr;
        RegisterClassExW(&cls);

        font_size_ = (cfg.font_size >= overlay_config::MIN_FONT_SIZE && cfg.font_size <= overlay_config::MAX_FONT_SIZE)
            ? cfg.font_size
            : overlay_config::DEFAULT_FONT_SIZE;
        font_color_ = cfg.font_color;
        color_key_ = (font_color_ == RGB(1, 1, 1)) ? RGB(2, 2, 2) : RGB(1, 1, 1);

        if (!overlay_config::resolve_installed_font_family(cfg.font_family, font_family_)) {
            std::swprintf(font_family_, std::size(font_family_), L"%s", overlay_config::DEFAULT_FONT_FAMILY);
        }

        int width = std::max(500, font_size_ * 8);
        int height = std::max(120, static_cast<int>(font_size_ * 1.6));

        hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            L"ConturnOSD", L"ConturnOSD", WS_POPUP,
            cfg.x, cfg.y, width, height,
            nullptr, nullptr, instance, nullptr
        );

        if (hwnd) {
            SetLayeredWindowAttributes(hwnd, color_key_, 0, LWA_COLORKEY);
        }
    }

    ~OsdOverlay()
    {
        if (hwnd) {
            DestroyWindow(hwnd);
        }
    }

    void apply_config(const overlay_config::OverlayConfig &cfg)
    {
        font_size_ = (cfg.font_size >= overlay_config::MIN_FONT_SIZE && cfg.font_size <= overlay_config::MAX_FONT_SIZE)
            ? cfg.font_size
            : overlay_config::DEFAULT_FONT_SIZE;
        font_color_ = cfg.font_color;
        COLORREF new_color_key = (font_color_ == RGB(1, 1, 1)) ? RGB(2, 2, 2) : RGB(1, 1, 1);

        if (!overlay_config::resolve_installed_font_family(cfg.font_family, font_family_)) {
            std::swprintf(font_family_, std::size(font_family_), L"%s", overlay_config::DEFAULT_FONT_FAMILY);
        }

        if (hwnd) {
            if (new_color_key != color_key_) {
                color_key_ = new_color_key;
                SetLayeredWindowAttributes(hwnd, color_key_, 0, LWA_COLORKEY);
            }

            int width = std::max(500, font_size_ * 8);
            int height = std::max(120, static_cast<int>(font_size_ * 1.6));
            SetWindowPos(hwnd, nullptr, cfg.x, cfg.y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
        } else {
            color_key_ = new_color_key;
        }
    }

    void show(const char *yawspeed_val)
    {
        if (!hwnd) {
            return;
        }

        std::swprintf(text_, std::size(text_), L"%S", yawspeed_val);

        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(hwnd, nullptr, TRUE);

        SetTimer(hwnd, TIMER_ID, 1500, nullptr);
    }

private:
    static constexpr UINT_PTR TIMER_ID = 1001;

    static void draw_outlined_text(HDC hdc, const wchar_t *text, RECT rc, HFONT font)
    {
        auto oldFont = SelectObject(hdc, font);
        SetBkMode(hdc, TRANSPARENT);

        int outline = std::max(1, font_size_ / 40);
        int offset = outline + 2;
        OffsetRect(&rc, offset, offset);

        SetTextColor(hdc, RGB(0, 0, 0));
        for (int dx = -outline; dx <= outline; ++dx) {
            for (int dy = -outline; dy <= outline; ++dy) {
                if (dx == 0 && dy == 0) continue;
                RECT offset_rc = rc;
                OffsetRect(&offset_rc, dx, dy);
                DrawTextW(hdc, text, -1, &offset_rc, DT_LEFT | DT_TOP | DT_SINGLELINE);
            }
        }

        SetTextColor(hdc, font_color_);
        DrawTextW(hdc, text, -1, &rc, DT_LEFT | DT_TOP | DT_SINGLELINE);

        SelectObject(hdc, oldFont);
    }

    static LRESULT CALLBACK proc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
    {
        switch (uMsg) {
        case WM_TIMER:
            if (wParam == TIMER_ID) {
                KillTimer(hwnd, TIMER_ID);
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            break;

        case WM_PAINT:
            {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);

                RECT rc;
                GetClientRect(hwnd, &rc);

                HDC memDC = CreateCompatibleDC(hdc);
                HBITMAP memBmp = CreateCompatibleBitmap(hdc, rc.right - rc.left, rc.bottom - rc.top);
                HBITMAP oldBmp = static_cast<HBITMAP>(SelectObject(memDC, memBmp));

                HBRUSH keyBrush = CreateSolidBrush(color_key_);
                FillRect(memDC, &rc, keyBrush);
                DeleteObject(keyBrush);

                HFONT font = CreateFontW(
                    font_size_, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                    CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, font_family_
                );

                draw_outlined_text(memDC, text_, rc, font);

                DeleteObject(font);

                BitBlt(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, memDC, 0, 0, SRCCOPY);

                SelectObject(memDC, oldBmp);
                DeleteObject(memBmp);
                DeleteDC(memDC);

                EndPaint(hwnd, &ps);
                return 0;
            }
        case WM_ERASEBKGND:
            return 1;
        }

        return DefWindowProcW(hwnd, uMsg, wParam, lParam);
    }

    HWND hwnd = nullptr;
    static inline wchar_t text_[64] = L"";
    static inline int font_size_ = overlay_config::DEFAULT_FONT_SIZE;
    static inline COLORREF color_key_ = RGB(1, 1, 1);
    static inline COLORREF font_color_ = overlay_config::DEFAULT_FONT_COLOR;
    static inline wchar_t font_family_[LF_FACESIZE] = L"Segoe UI";
};

struct ConVar
{
    char name[CON_VAR_MAX_COUNT];
    char value[CON_VAR_MAX_COUNT];

    ConVar(const char *name_)
    {
        std::snprintf(name, std::size(name), "%s", name_);
        std::snprintf(pattern, std::size(pattern), R"("%s" = ")", name_);
    }

    bool parse_con_cvar_line(const char *line)
    {
        if (0 == std::strncmp(line, "[engine] ", 9)) {
            line += 9;
        } else if (line[0] == '[') {
            const char *close_bracket = std::strchr(line, ']');
            if (close_bracket && close_bracket[1] == ' ') {
                line = close_bracket + 2;
            }
        }

        auto start = line;
        for (; pattern[start - line] != '\0'; ++start) {
            if (*start != pattern[start - line]) {
                return false;
            }
        }

        for (size_t i = 0; start[i] != '\0'; ++i) {
            if (start[i] == '"') {
                auto count = std::min(std::size(value), i + 1);
                std::strncpy(value, start, count - 1);
                value[count - 1] = '\0';
                return true;
            }
        }

        return false;
    }

private:
    char pattern[CON_VAR_MAX_COUNT];
};

bool is_momentum_exe(const wchar_t *path)
{
    const wchar_t *filename = PathFindFileNameW(path);
    return (_wcsicmp(filename, L"momentum.exe") == 0);
}

int find_game_steam_appid(const wchar_t *game_path)
{
    if (is_momentum_exe(game_path)) {
        return 1802710;
    }

    wchar_t steam_appid_path[PATHCCH_MAX_CCH];
    std::wcscpy(steam_appid_path, game_path);
    PathCchRemoveFileSpec(steam_appid_path, std::size(steam_appid_path));
    PathCchAppend(steam_appid_path, std::size(steam_appid_path), LR"(steam_appid.txt)");

    char text[32];

    HANDLE file = CreateFileW(steam_appid_path, GENERIC_READ, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (!file) {
        return 0;
    }

    DWORD read;
    if (!ReadFile(file, text, (std::size(text) - 1) * sizeof(*text), &read, nullptr)) {
        CloseHandle(file);
        return 0;
    }

    CloseHandle(file);

    text[read] = '\0';

    return std::atoi(text);
}

enum class Command
{
    ABOUT,
    OPEN_FOLDER,
    OPEN_GAME_FOLDER,
    EXIT
};

struct App
{
    static void run()
    {
        GetModuleFileNameW(nullptr, image_path, std::size(image_path));

        version_info = VersionInfo::load(image_path);

        std::swprintf(pipe_path, std::size(pipe_path), LR"(\\.\pipe\%s-log)", version_info.name);
        std::swprintf(cfg_filename, std::size(cfg_filename), LR"(%s.cfg)", version_info.name);
        std::swprintf(con_log_filename, std::size(con_log_filename), LR"(%s.log)", version_info.name);

        con_log_pipe = ConLogPipe::try_create(pipe_path);
        if (!con_log_pipe) {
            wchar_t text[128];
            std::swprintf(text, std::size(text), L"%s is already running!", version_info.title);
            MessageBoxW(nullptr, text, version_info.title, MB_OK | MB_ICONWARNING);
            return;
        }

        std::wcscpy(ini_path, image_path);
        PathCchRenameExtension(ini_path, std::size(ini_path), LR"(ini)");

        GetPrivateProfileStringW(version_info.name, L"GamePath", L"", game_path, std::size(game_path), ini_path);

        steam_appid = 0;

        if (INVALID_FILE_ATTRIBUTES != GetFileAttributesW(game_path)) {
            steam_appid = find_game_steam_appid(game_path);
            switch (steam_appid) {
            case 240:
            case 730:
            case 1802710:
                break;
            default:
                steam_appid = 0;
                break;
            }
        }

        if (!steam_appid) {
            if (!show_game_path_dialog(game_path)) {
                return;
            }

            WritePrivateProfileStringW(version_info.name, L"GamePath", game_path, ini_path);

            steam_appid = find_game_steam_appid(game_path);
            switch (steam_appid) {
            case 240:
            case 730:
            case 1802710:
                break;
            default:
                MessageBoxW(nullptr, L"Unsupported game.", version_info.title, MB_OK | MB_ICONERROR);
                return;
            }
        }

        switch (steam_appid) {
        case 240:
            std::wcscpy(game_name, L"cstrike");
            break;
        case 730:
            std::wcscpy(game_name, L"csgo");
            break;
        case 1802710:
            std::wcscpy(game_name, L"momentum");
            break;
        }

        wchar_t game_dir[PATHCCH_MAX_CCH];
        std::wcscpy(game_dir, game_path);
        PathCchRemoveFileSpec(game_dir, std::size(game_dir));
        if (steam_appid == 1802710) {
            if (_wcsicmp(PathFindFileNameW(game_dir), L"win64") == 0) {
                PathCchRemoveFileSpec(game_dir, std::size(game_dir));
            }
            if (_wcsicmp(PathFindFileNameW(game_dir), L"bin") == 0) {
                PathCchRemoveFileSpec(game_dir, std::size(game_dir));
            }
        }

        std::wcscpy(cfg_path, game_dir);
        switch (steam_appid) {
        case 240:
            PathCchAppend(cfg_path, std::size(cfg_path), LR"(cstrike\cfg)");
            break;
        case 730:
            PathCchAppend(cfg_path, std::size(cfg_path), LR"(csgo\cfg)");
            break;
        case 1802710:
            PathCchAppend(cfg_path, std::size(cfg_path), LR"(momentum\cfg)");
            break;
        }
        PathCchAppend(cfg_path, std::size(cfg_path), cfg_filename);

        std::wcscpy(con_log_path, game_dir);
        switch (steam_appid) {
        case 240:
            PathCchAppend(con_log_path, std::size(con_log_path), LR"(cstrike)");
            break;
        case 730:
            PathCchAppend(con_log_path, std::size(con_log_path), LR"(csgo)");
            break;
        case 1802710:
            PathCchAppend(con_log_path, std::size(con_log_path), LR"(momentum)");
            break;
        }
        PathCchAppend(con_log_path, std::size(con_log_path), con_log_filename);

        yawspeed.emplace("cl_yawspeed");
        yawspeed_alt.emplace("_cl_yawspeed");

        delete_cfg_file();
        delete_con_log_file();
        create_con_log_file();
        create_cfg_file();

        overlay_config::ensure_ini_overlay_defaults(ini_path, version_info.name);

        overlay_cfg = overlay_config::load_overlay_config(ini_path, version_info.name);
        ini_hash = overlay_config::compute_file_hash(ini_path);
        last_ini_check_tick = GetTickCount64();

        auto hwnd = win32::create_window(version_info.name, version_info.name, window_proc);
        CtrlSignalHandler ctrl_signal_handler(hwnd);
        tray_icon.emplace(hwnd, version_info.title, create_tray_menu);
        osd.emplace(overlay_cfg);

        HANDLE game_process = nullptr;
        std::optional<bool> last_connected;

        do {
            bool handle_window = false;
            bool handle_con_log_pipe = false;
            bool handle_game_process = false;

            if (!game_process) {
                HANDLE handles[] = {con_log_pipe->event()};
                auto result = MsgWaitForMultipleObjects(std::size(handles), handles, false, INFINITE, QS_ALLINPUT);
                switch (result) {
                case WAIT_OBJECT_0 + 0:
                    handle_con_log_pipe = true;
                    break;
                case WAIT_OBJECT_0 + 1:
                    handle_window = true;
                    break;
                }
            } else {
                HANDLE handles[] = {con_log_pipe->event(), game_process};
                auto result = MsgWaitForMultipleObjects(std::size(handles), handles, false, INFINITE, QS_ALLINPUT);
                switch (result) {
                case WAIT_OBJECT_0 + 0:
                    handle_con_log_pipe = true;
                    break;
                case WAIT_OBJECT_0 + 1:
                    handle_game_process = true;
                    break;
                case WAIT_OBJECT_0 + 2:
                    handle_window = true;
                    break;
                }
            }

            if (handle_window) {
            peek:
                MSG msg;
                if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) {
                        break;
                    }
                    DispatchMessage(&msg);
                    goto peek;
                }
            }

            if (handle_con_log_pipe) {
                char line[CON_LINE_MAX_COUNT];
                while (con_log_pipe->get_next_line(line)) {
                    handle_con_line(line);
                }

                bool connected = con_log_pipe->connected();
                if (!last_connected || *last_connected != connected) {
                    if (connected && !game_process) {
                        game_process = OpenProcess(SYNCHRONIZE, false, con_log_pipe->client_pid());
                    }

                    wchar_t buffer[128];
                    if (connected) {
                        std::swprintf(buffer, std::size(buffer), L"%s (%s) [attached: PID %d]", version_info.title, game_name, con_log_pipe->client_pid());
                    } else {
                        std::swprintf(buffer, std::size(buffer), L"%s (%s) [not attached]", version_info.title, game_name);
                    }
                    tray_icon->set_tip(buffer);
                }
                last_connected = connected;
            }

            if (handle_game_process) {
                CloseHandle(game_process);
                game_process = nullptr;

                create_cfg_file();
            }
        } while (true);

        tray_icon.reset();
        osd.reset();

        delete_cfg_file();
        delete_con_log_file();

        ctrl_signal_handler.done();
    }

private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
    {
        switch (uMsg) {
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        case WM_COMMAND:
            switch (static_cast<Command>(LOWORD(wParam))) {
            case Command::ABOUT:
                ShellExecuteW(nullptr, nullptr, version_info.copyright, nullptr, nullptr, SW_SHOWNORMAL);
                break;
            case Command::OPEN_FOLDER:
                win32::open_folder_and_select(image_path);
                break;
            case Command::OPEN_GAME_FOLDER:
                win32::open_folder_and_select(game_path);
                break;
            case Command::EXIT:
                PostMessageW(hwnd, WM_QUIT, 0, 0);
                break;
            }
        default:
            if (tray_icon->handle_msg(hwnd, uMsg, wParam, lParam)) {
                return 0;
            }
            return DefWindowProc(hwnd, uMsg, wParam, lParam);
        }
        return 0;
    }

    static HMENU create_tray_menu()
    {
        wchar_t buffer[128];

        auto menu = CreatePopupMenu();

        std::swprintf(buffer, std::size(buffer), L"%s %s", version_info.title, version_info.version);
        AppendMenuW(menu, MF_STRING, std::to_underlying(Command::ABOUT), buffer);

        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        if (con_log_pipe->connected()) {
            std::swprintf(buffer, std::size(buffer), L"(attached: PID %d)", con_log_pipe->client_pid());
        } else {
            std::swprintf(buffer, std::size(buffer), L"(not attached)");
        }
        AppendMenuW(menu, MF_GRAYED, 0, buffer);

        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        std::swprintf(buffer, std::size(buffer), L"Open game folder (%s)...", game_name);
        AppendMenuW(menu, MF_STRING, std::to_underlying(Command::OPEN_GAME_FOLDER), buffer);

        std::swprintf(buffer, std::size(buffer), L"Open %s folder...", version_info.title);
        AppendMenuW(menu, MF_STRING, std::to_underlying(Command::OPEN_FOLDER), buffer);

        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        AppendMenuW(menu, MF_STRING, std::to_underlying(Command::EXIT), L"Exit");

        return menu;
    }

    static bool show_game_path_dialog(wchar_t (&path)[PATHCCH_MAX_CCH])
    {
        OPENFILENAMEW info;
        info.lStructSize = sizeof(OPENFILENAMEW);
        info.hwndOwner = nullptr;
        info.hInstance = nullptr;
        info.lpstrFilter = L"Game .exe file (csgo.exe/hl2.exe/momentum.exe)\0csgo.exe;hl2.exe;momentum.exe\0All Files (*.*)\0*.*\0";
        info.lpstrCustomFilter = nullptr;
        info.nFilterIndex = 0;
        info.lpstrFile = path;
        info.nMaxFile = std::size(path);
        info.lpstrFileTitle = nullptr;
        info.lpstrInitialDir = nullptr;
        info.lpstrTitle = L"Select your game .exe file";
        info.Flags = OFN_DONTADDTORECENT | OFN_FILEMUSTEXIST | OFN_HIDEREADONLY;
        info.nFileOffset = 0;
        info.nFileExtension = 0;
        info.lpstrDefExt = nullptr;
        info.FlagsEx = 0;
        return GetOpenFileNameW(&info);
    }

    static void create_cfg_file()
    {
        char text[CFG_MAX_COUNT];
        auto count = std::snprintf(text, std::size(text), 1 + R"(
alias %S_off "con_logfile :; con_logfile"

con_logfile %S
cl_yawspeed
_cl_yawspeed
)",
            version_info.name,
            con_log_filename);

        HANDLE file = CreateFileW(cfg_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD written;
        WriteFile(file, text, count * sizeof(*text), &written, nullptr);
        CloseHandle(file);
    }

    static void delete_cfg_file()
    {
        DeleteFileW(cfg_path);
    }

    static void create_con_log_file()
    {
        if (!CreateSymbolicLinkW(con_log_path, pipe_path, 0)) {
            auto err = GetLastError();
            if (err == ERROR_PRIVILEGE_NOT_HELD) {
                MessageBoxW(nullptr, L"Failed to create console log symlink. Please run conturn as Administrator.", version_info.title, MB_OK | MB_ICONERROR);
            } else if (err == ERROR_SHARING_VIOLATION || err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) {
                MessageBoxW(nullptr, L"Failed to create console log symlink because conturn.log is in use or already exists. Please close the game and delete conturn.log first.", version_info.title, MB_OK | MB_ICONERROR);
            }
        }
    }

    static void delete_con_log_file()
    {
        DeleteFileW(con_log_path);
    }

    static void maybe_reload_overlay_config()
    {
        ULONGLONG now = GetTickCount64();
        if (now - last_ini_check_tick < overlay_config::HOT_RELOAD_DEBOUNCE_MS) {
            return;
        }
        last_ini_check_tick = now;

        auto new_hash = overlay_config::compute_file_hash(ini_path);
        if (!new_hash || (ini_hash && *new_hash == *ini_hash)) {
            return;
        }

        ini_hash = new_hash;

        auto new_cfg = overlay_config::load_overlay_config(ini_path, version_info.name);
        if (new_cfg != overlay_cfg) {
            overlay_cfg = new_cfg;
            if (osd) {
                osd->apply_config(overlay_cfg);
            }
        }
    }

    static void handle_con_line(const char *line)
    {
        if (0 == std::strncmp(line, "[engine] ", 9)) {
            line += 9;
        } else if (line[0] == '[') {
            const char *close_bracket = std::strchr(line, ']');
            if (close_bracket && close_bracket[1] == ' ') {
                line = close_bracket + 2;
            }
        }

        if (yawspeed->parse_con_cvar_line(line)) {
            if (osd) {
                maybe_reload_overlay_config();
                osd->show(yawspeed->value);
            }
        } else if (yawspeed_alt->parse_con_cvar_line(line)) {
            if (osd) {
                maybe_reload_overlay_config();
                osd->show(yawspeed_alt->value);
            }
        }
    }

    inline static wchar_t image_path[PATHCCH_MAX_CCH];
    inline static VersionInfo version_info;
    inline static wchar_t pipe_path[PATHCCH_MAX_CCH];
    inline static wchar_t cfg_filename[PATHCCH_MAX_CCH];
    inline static wchar_t con_log_filename[PATHCCH_MAX_CCH];
    inline static std::optional<ConLogPipe> con_log_pipe;
    inline static wchar_t ini_path[PATHCCH_MAX_CCH];
    inline static wchar_t game_path[PATHCCH_MAX_CCH];
    inline static int steam_appid;
    inline static wchar_t game_name[PATHCCH_MAX_CCH];
    inline static wchar_t cfg_path[PATHCCH_MAX_CCH];
    inline static wchar_t con_log_path[PATHCCH_MAX_CCH];
    inline static std::optional<ConVar> yawspeed;
    inline static std::optional<ConVar> yawspeed_alt;
    inline static std::optional<TrayIcon> tray_icon;
    inline static std::optional<OsdOverlay> osd;
    inline static overlay_config::OverlayConfig overlay_cfg;
    inline static std::optional<std::uint64_t> ini_hash;
    inline static ULONGLONG last_ini_check_tick = 0;
};

int main(int argc, char *argv[])
{
    App::run();
    return 0;
}

#ifdef _MSC_VER
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
{
    return main(__argc, __argv);
}
#endif
