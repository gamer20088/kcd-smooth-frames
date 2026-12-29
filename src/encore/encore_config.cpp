#include "encore/encore_config.h"

#include <windows.h>

#include <cstring>
#include <mutex>

#include "core/log.h"

namespace kc::encore_config {

namespace {

std::mutex g_m;
std::wstring g_path;
std::string g_text;
FILETIME g_time{};
bool g_backed_up;

bool complete_object(const std::string& t);

bool load_locked() {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (g_path.empty() || !GetFileAttributesExW(g_path.c_str(), GetFileExInfoStandard, &a))
        return false;
    // A normal settings file is a few KiB. Bound the allocation before reading a damaged file.
    if (a.nFileSizeHigh || !a.nFileSizeLow || a.nFileSizeLow > 1024 * 1024)
        return false;
    if (g_text.size() == a.nFileSizeLow && CompareFileTime(&a.ftLastWriteTime, &g_time) == 0)
        return true;
    HANDLE h = CreateFileW(g_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    std::string text(a.nFileSizeLow, '\0');
    DWORD n = 0;
    const BOOL ok = ReadFile(h, text.data(), a.nFileSizeLow, &n, nullptr);
    CloseHandle(h);
    if (!ok || n != text.size() || !complete_object(text))
        return false;
    g_text.swap(text);
    g_time = a.ftLastWriteTime;
    return true;
}

// Skips whitespace and // or /* */ comments from i.
size_t skip(const std::string& t, size_t i, bool* unfinished = nullptr) {
    for (;;) {
        while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' || t[i] == '\n'))
            ++i;
        if (i + 1 < t.size() && t[i] == '/' && t[i + 1] == '/') {
            while (i < t.size() && t[i] != '\n')
                ++i;
        } else if (i + 1 < t.size() && t[i] == '/' && t[i + 1] == '*') {
            const size_t e = t.find("*/", i + 2);
            if (unfinished && e == std::string::npos)
                *unfinished = true;
            i = e == std::string::npos ? t.size() : e + 2;
        } else {
            return i;
        }
    }
}

size_t string_end(const std::string& t, size_t i) {  // t[i] == '"'; returns index after the closing quote
    for (++i; i < t.size(); ++i) {
        if (t[i] == '\\')
            ++i;
        else if (t[i] == '"')
            return i + 1;
    }
    return t.size();
}

// A member may be readable while Encore is still writing the rest of the file.
// Check the enclosing structure once per reload, ignoring quoted delimiters and comments.
bool complete_object(const std::string& t) {
    size_t i = skip(t, t.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0);
    if (i == t.size() || t[i] != '{')
        return false;
    std::string closing;
    while ((i = skip(t, i)) < t.size()) {
        const char c = t[i++];
        if (c == '"')
            i = string_end(t, i - 1);
        else if (c == '{' || c == '[')
            closing.push_back(c == '{' ? '}' : ']');
        else if (c == '}' || c == ']') {
            if (closing.back() != c)
                return false;
            closing.pop_back();
            if (closing.empty()) {
                bool unfinished = false;
                return skip(t, i, &unfinished) == t.size() && !unfinished;
            }
        }
    }
    return false;
}

// Finds member `key` of the object whose '{' is at `open`. Sets [vb, ve) to its value token. False if absent.
bool find_member(const std::string& t, size_t open, const char* key, size_t* vb, size_t* ve) {
    int depth = 0;
    const std::string quoted = std::string("\"") + key + "\"";
    for (size_t i = open; i < t.size();) {
        i = skip(t, i);
        if (i >= t.size())
            break;
        const char c = t[i];
        if (c == '"') {
            const size_t e = string_end(t, i);
            if (depth == 1 && t.compare(i, quoted.size(), quoted) == 0 && e == i + quoted.size()) {
                size_t j = skip(t, e);
                if (j < t.size() && t[j] == ':') {
                    j = skip(t, j + 1);
                    size_t k = j;
                    if (k < t.size() && t[k] == '"') {
                        k = string_end(t, k);
                    } else if (k < t.size() && (t[k] == '{' || t[k] == '[')) {
                        int d = 0;  // nested value: its whole extent
                        for (; k < t.size(); ++k) {
                            k = skip(t, k);
                            if (k >= t.size())
                                break;
                            if (t[k] == '"') {
                                k = string_end(t, k) - 1;
                                continue;
                            }
                            if (t[k] == '{' || t[k] == '[')
                                ++d;
                            else if ((t[k] == '}' || t[k] == ']') && --d == 0) {
                                ++k;
                                break;
                            }
                        }
                    } else {
                        while (k < t.size() && !strchr(",}] \t\r\n/", t[k]))
                            ++k;
                    }
                    *vb = j;
                    *ve = k;
                    return true;
                }
            }
            i = e;
            continue;
        }
        if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            if (--depth == 0)
                return false;
        }
        ++i;
    }
    return false;
}

bool section_open(const std::string& t, const char* section, size_t* open) {
    size_t root = skip(t, t.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0);
    if (root >= t.size() || t[root] != '{')
        return false;
    size_t vb, ve;
    if (!find_member(t, root, section, &vb, &ve) || t[vb] != '{')
        return false;
    *open = vb;
    return true;
}

}  // namespace

void set_path(const std::wstring& path) {
    std::lock_guard lock(g_m);
    g_path = path;
    g_text.clear();
}

bool available() {
    std::lock_guard lock(g_m);
    return load_locked();
}

std::string get(const char* section, const char* key) {
    std::lock_guard lock(g_m);
    if (!load_locked())
        return {};
    size_t open, vb, ve;
    if (!section_open(g_text, section, &open) || !find_member(g_text, open, key, &vb, &ve))
        return {};
    std::string v = g_text.substr(vb, ve - vb);
    if (v.size() >= 2 && v.front() == '"')
        v = v.substr(1, v.size() - 2);
    return v;
}

bool has(const char* section, const char* key) {
    std::lock_guard lock(g_m);
    size_t open, vb, ve;
    return load_locked() && section_open(g_text, section, &open) && find_member(g_text, open, key, &vb, &ve);
}

bool set_many(const std::vector<Entry>& entries) {
    std::lock_guard lock(g_m);
    g_text.clear();  // always edit the current file
    if (!load_locked())
        return false;
    std::string t = g_text;
    std::string what;
    for (const Entry& e : entries) {
        size_t open, vb, ve;
        if (!section_open(t, e.section, &open)) {
            logf("encore_config: section %s not found in rtx-encore.jsonc; %s not written", e.section, e.key);
            continue;
        }
        if (find_member(t, open, e.key, &vb, &ve)) {
            if (t.compare(vb, ve - vb, e.json) == 0)
                continue;
            t.replace(vb, ve - vb, e.json);
        } else {
            const size_t first = skip(t, open + 1);
            const bool empty = first < t.size() && t[first] == '}';
            t.insert(open + 1, std::string("\n    \"") + e.key + "\": " + e.json + (empty ? "" : ","));
        }
        what += std::string(what.empty() ? "" : ", ") + e.section + "." + e.key + " = " + e.json;
    }
    if (what.empty())
        return true;  // nothing changed
    if (!g_backed_up) {
        const std::wstring bak = g_path + L".nativefg-backup";
        CopyFileW(g_path.c_str(), bak.c_str(), TRUE);  // keeps the first backup ever made
        g_backed_up = true;
    }
    const std::wstring tmp = g_path + L".nativefg-tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD n = 0;
    const BOOL ok = WriteFile(h, t.data(), static_cast<DWORD>(t.size()), &n, nullptr) && n == t.size();
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp.c_str(), g_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        logf("encore_config: writing %s failed (%lu)", what.c_str(), GetLastError());
        return false;
    }
    logf("encore_config: %s", what.c_str());
    return true;
}

std::string value_in(const std::string& text, const char* section, const char* key) {
    size_t open, vb, ve;
    if (!section_open(text, section, &open) || !find_member(text, open, key, &vb, &ve))
        return {};
    std::string v = text.substr(vb, ve - vb);
    if (v.size() >= 2 && v.front() == '"')
        v = v.substr(1, v.size() - 2);
    return v;
}

bool set(const char* section, const char* key, const std::string& json) { return set_many({{section, key, json}}); }

}  // namespace kc::encore_config
