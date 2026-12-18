#include "safety.h"
#include "utils.h"

#include <algorithm>
#include <cwctype>
#include <vector>

namespace diskcleaner {

namespace {

std::wstring Lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(),
        [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::wstring TrimTrailingSlash(std::wstring p) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) {
        p.pop_back();
    }
    return p;
}

bool EndsWith(const std::wstring& s, const std::wstring& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

} // namespace

bool IsProtectedDataName(const std::wstring& leaf) {
    static const wchar_t* kNames[] = {
        // Chromium / Firefox 用户数据
        L"login data", L"login data-journal", L"login data for account",
        L"cookies", L"cookies-journal", L"network",
        L"bookmarks", L"bookmarks.bak", L"encryptedbookmarks2",
        L"preferences", L"secure preferences", L"local state",
        L"web data", L"history", L"history-journal",
        L"favicons", L"top sites", L"shortcuts",
        L"session storage", L"local storage", L"indexeddb",
        L"local extension settings", L"managed extension settings",
        L"extension state", L"extension cookies", L"sync data",
        L"sync extension settings", L"origin bound certs", L"transportsecurity",
        L"affiliation database", L"dips", L"autofillstrikedatabase",
        L"profile data", L"app data", L"web applications",
        // 开发工具配置
        L"settings.json", L"keybindings.json", L"keymap.json",
        L"auth.json", L"credentials.json", L"config.toml",
        // 邮件与密钥
        L"backup", L"backups", L"plugins", L"extensions",
    };

    const std::wstring name = Lower(leaf);
    for (const auto* n : kNames) {
        if (name == n) return true;
    }

    static const wchar_t* kExts[] = {
        L".ost", L".pst", L".kdbx", L".key", L".pem", L".pfx", L".p12",
    };
    for (const auto* ext : kExts) {
        if (EndsWith(name, ext)) return true;
    }
    return false;
}

bool PathEqualsOrUnder(const std::wstring& path, const std::wstring& root) {
    std::wstring p = Lower(TrimTrailingSlash(path));
    std::wstring r = Lower(TrimTrailingSlash(root));
    if (r.empty()) return false;
    if (p == r) return true;
    if (p.size() <= r.size()) return false;
    return p.compare(0, r.size(), r) == 0 && p[r.size()] == L'\\';
}

bool IsSafeDeleteRoot(const std::wstring& path) {
    const std::wstring p = Lower(TrimTrailingSlash(path));
    if (p.empty()) return false;

    // 盘符根 "c:" / "c:\"（去掉反斜杠后长度为 2）
    if (p.size() <= 2 && p.size() >= 1 && p.back() == L':') return false;
    if (p.size() == 3 && p[1] == L':' && p[2] == L'\\') return false;

    const std::wstring winDir = Lower(TrimTrailingSlash(GetWindowsDir()));
    const std::wstring sysDir = Lower(TrimTrailingSlash(GetSystemDir()));
    const std::wstring userProfile = Lower(TrimTrailingSlash(ExpandPath(L"%USERPROFILE%")));
    const std::wstring localAppData = Lower(TrimTrailingSlash(ExpandPath(L"%LOCALAPPDATA%")));
    const std::wstring appData = Lower(TrimTrailingSlash(ExpandPath(L"%APPDATA%")));
    const std::wstring programData = Lower(TrimTrailingSlash(ExpandPath(L"%ProgramData%")));
    const std::wstring programFiles = Lower(TrimTrailingSlash(ExpandPath(L"%ProgramFiles%")));
    const std::wstring programFilesX86 = Lower(TrimTrailingSlash(ExpandPath(L"%ProgramFiles(x86)%")));

    // 危险根路径按实际系统盘/系统目录动态构造，兼容非 C 盘安装。
    // 注意这里只做“整根精确匹配”，不能按子树拒绝：许多合法类别的根路径本身
    // 就位于 System32\spool、SysWOW64\config、WinSxS\Backup、Installer\$PatchCache$
    // 之下，若按子树拦截会误伤这些清理项。
    // GetSystemDrive() 形如 "C:\"，取前两个字符得到 "c:" 再拼接，避免双反斜杠。
    std::wstring sysDrive = Lower(GetSystemDrive());
    if (sysDrive.size() >= 2 && sysDrive[1] == L':') sysDrive = sysDrive.substr(0, 2);
    std::vector<std::wstring> denyRoots = {
        winDir + L"\\syswow64", winDir + L"\\winsxs",
        winDir + L"\\installer", winDir + L"\\fonts", winDir + L"\\assembly",
        winDir + L"\\servicing",
        sysDrive + L"\\users", sysDrive + L"\\users\\public",
        sysDrive + L"\\$recycle.bin", sysDrive + L"\\system volume information",
        // 回收站与卷影副本永久禁止作为删除根（无任何类别合法地位于其下）
    };

    if (p == winDir || p == sysDir || p == userProfile || p == localAppData ||
        p == appData || p == programData || p == programFiles || p == programFilesX86) {
        return false;
    }
    for (const auto& d : denyRoots) {
        if (p == d) return false;
        // 仅对确实不该有合法类别的下级路径使用层级判断
        if ((d.find(L"$recycle.bin") != std::wstring::npos ||
             d.find(L"system volume information") != std::wstring::npos) &&
            PathEqualsOrUnder(p, d)) {
            return false;
        }
    }

    // 目录联接/符号链接一律不删
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) return false;

    return true;
}

} // namespace diskcleaner
