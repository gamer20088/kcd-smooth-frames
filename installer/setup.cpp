// KCD Smooth Frames Setup.
//
// A plain Win32 installer, no scripts. The mod (dinput8.dll) is inside this exe; the two runtimes it needs are
// downloaded from their official GitHub releases and every file is checked against a SHA-256 pinned below:
//   - RTX Encore 2.5.0 (frame generation runtime, by SilyNoMeta), installed as version.dll
//   - NVIDIA Streamline 2.14.16 runtime files (sl.*.dll, nvngx_dlss.dll, nvngx_dlssg.dll)
// Everything it replaces is backed up; Uninstall puts back exactly what was there. State lives in
// Bin\Win64\.kcd-encore\manifest.json, the same format as the PowerShell installer of earlier releases, so installs
// made by either tool can be updated or removed by the other.
//
// Command line (no window): --status | --install | --uninstall | --rollback  [--game <dir>] [--cache <dir>]
//                           [--log <file>] [--force]
#include <windows.h>

#include <bcrypt.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <tuple>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <regex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "json.h"
#include "miniz.h"

namespace fs = std::filesystem;

namespace {

// ---- Pinned sources ---------------------------------------------------------------------------------------------------
constexpr const char* kRelease = "setup-" SETUP_VERSION;

struct Source {
    const wchar_t* url;
    const char* zip_sha;
};
const Source kEncore = {L"https://github.com/SilyNoMeta/rtx-encore/releases/download/v2.5.0/RTX-Encore-v2.5.0.zip",
                        "249a22ff63bbbeedc29d1509c1f7bb21570e18cf09a1ae3eeba775855beacbda"};
constexpr const char* kEncoreDllSha = "58fff4489e2222cb263e17142613693869acec458e0fa0b7ab260482fbf8c762";
const Source kStreamline = {
    L"https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip",
    "32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b"};
const std::pair<const char*, const char*> kStreamlineFiles[] = {
    {"sl.interposer.dll", "b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf"},
    {"sl.common.dll", "38eea3b4209afc455636ea372b5933d65fcc13becec6c84d101dcfc4d8648f75"},
    {"sl.dlss.dll", "18871eea87c90345da97d8109faa81ea7d5840e8d99b51b55b0e46cfa177f84e"},
    {"sl.dlss_g.dll", "3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f"},
    {"sl.pcl.dll", "5698c38e722318681f215c9fe68e45b9bedd51378acc699d8eee26e961e57770"},
    {"sl.reflex.dll", "443577e869352436ff7ec8f4d9c90418d3e95368436ce219261e0f4f07a38122"},
    {"nvngx_dlss.dll", "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e"},
    {"nvngx_dlssg.dll", "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7"},
};
constexpr const char* kKcdAppId = "379430";
constexpr int kModResource = 101, kSettingsResource = 102;

using Bytes = std::vector<uint8_t>;
using Log = std::function<void(const std::wstring&)>;
using Progress = std::function<void(int)>;  // 0..100, -1 = indeterminate

// ---- Small helpers -----------------------------------------------------------------------------------------------------
std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}
std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
[[noreturn]] void fail(const std::wstring& m) { throw std::runtime_error(narrow(m)); }

struct Sha256 {
    BCRYPT_HASH_HANDLE h = nullptr;
    Sha256() {
        if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &h, nullptr, 0, nullptr, 0, 0) != 0) fail(L"SHA-256 unavailable");
    }
    ~Sha256() { if (h) BCryptDestroyHash(h); }
    void add(const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        while (n) {
            ULONG c = ULONG(std::min<size_t>(n, 1u << 30));
            BCryptHashData(h, const_cast<PUCHAR>(b), c, 0);
            b += c;
            n -= c;
        }
    }
    std::string hex() {
        uint8_t d[32];
        BCryptFinishHash(h, d, sizeof(d), 0);
        static const char* x = "0123456789abcdef";
        std::string s;
        for (uint8_t c : d) { s += x[c >> 4]; s += x[c & 15]; }
        return s;
    }
};
std::string sha_bytes(const Bytes& b) { Sha256 s; s.add(b.data(), b.size()); return s.hex(); }
std::string sha_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) fail(L"cannot read " + p.wstring());
    Sha256 s;
    std::vector<char> buf(1 << 20);
    while (f) {
        f.read(buf.data(), buf.size());
        s.add(buf.data(), size_t(f.gcount()));
    }
    return s.hex();
}
Bytes read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) fail(L"cannot read " + p.wstring());
    return Bytes(std::istreambuf_iterator<char>(f), {});
}
// Written next to the target, then moved over it, so a failure never leaves a half-written file.
void write_file(const fs::path& p, const void* data, size_t n) {
    fs::path tmp = p;
    tmp += L".ksf-tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) fail(L"cannot write " + p.wstring() + L" (is the folder read-only? run Setup as administrator)");
        f.write(static_cast<const char*>(data), std::streamsize(n));
        f.close();  // the last part is written here: a full disk may show only now
        if (!f) {
            std::error_code ec;
            fs::remove(tmp, ec);
            fail(L"cannot write " + p.wstring() + L" (is the disk full?)");
        }
    }
    if (!MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tmp);
        fail(L"cannot replace " + p.wstring() + L" (is the game still running?)");
    }
}

bool game_running() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{sizeof(pe)};
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
        found = _wcsicmp(pe.szExeFile, L"KingdomCome.exe") == 0;
    CloseHandle(snap);
    return found;
}

std::wstring timestamp() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[32];
    swprintf(b, 32, L"%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}

// ---- Finding the game ---------------------------------------------------------------------------------------------------
std::wstring reg_string(HKEY root, const wchar_t* key, const wchar_t* value) {
    wchar_t buf[1024];
    DWORD size = sizeof(buf);
    if (RegGetValueW(root, key, value, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return {};
    return buf;
}

std::string slurp_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return f ? std::string(std::istreambuf_iterator<char>(f), {}) : std::string();
}

// Link time in a DLL's PE header, 0 if it can't be read.
uint32_t pe_timestamp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    uint32_t at = 0, head[3] = {};  // "PE\0\0", machine + sections, timestamp
    if (!f.seekg(0x3C) || !f.read(reinterpret_cast<char*>(&at), 4) || !f.seekg(at) ||
        !f.read(reinterpret_cast<char*>(head), sizeof(head)) || head[0] != 0x4550)
        return 0;
    return head[2];
}

// The folder with KingdomCome.exe in game folder g, empty if there is none. The second game has an exe of the same name,
// so the Epic folder counts only with the WHGame.dll the mod knows (src/game/builds.h), or with the mod in it, which
// must stay removable after a game update.
fs::path bin_dir(const fs::path& g) {
    constexpr uint32_t kEpicBuild = 0x69ccdca1;
    std::error_code ec;
    const fs::path steam = g / L"Bin" / L"Win64", epic = g / L"Bin" / L"Win64MasterMasterEpicPGO";
    if (fs::exists(steam / L"KingdomCome.exe", ec)) return steam;
    if (fs::exists(epic / L"KingdomCome.exe", ec) &&
        (pe_timestamp(epic / L"WHGame.dll") == kEpicBuild || fs::exists(epic / L".kcd-encore" / L"manifest.json", ec)))
        return epic;
    return {};
}

bool is_game_dir(const fs::path& g) { return !bin_dir(g).empty(); }

std::string unescape_backslashes(const std::string& p) {
    std::string out;
    for (size_t i = 0; i < p.size(); ++i) {
        if (p[i] == '\\' && i + 1 < p.size() && p[i + 1] == '\\') ++i;
        out += p[i];
    }
    return out;
}

// The Epic launcher keeps one JSON file per installed game.
fs::path find_epic_game() {
    std::wstring data = reg_string(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Epic Games\\EpicGamesLauncher", L"AppDataPath");
    if (data.empty())
        if (const wchar_t* p = _wgetenv(L"ProgramData")) data = std::wstring(p) + L"\\Epic\\EpicGamesLauncher\\Data";
    std::error_code ec;
    const std::regex re("\"InstallLocation\"\\s*:\\s*\"([^\"]+)\"");
    for (fs::directory_iterator it(fs::path(data) / L"Manifests", ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != L".item") continue;
        const std::string item = slurp_text(it->path());
        std::smatch m;
        if (!std::regex_search(item, m, re)) continue;
        const fs::path g = widen(unescape_backslashes(m[1]));
        if (is_game_dir(g)) return g;
    }
    return {};
}

fs::path find_game() {
    std::vector<fs::path> roots;
    for (auto [root, key, value] : {std::tuple{HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"},
                                    std::tuple{HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath"}}) {
        std::wstring p = reg_string(root, key, value);
        for (auto& c : p) if (c == L'/') c = L'\\';
        if (!p.empty()) roots.emplace_back(p);
    }
    std::vector<fs::path> libs;
    for (const auto& r : roots) {
        libs.push_back(r);
        std::string vdf = slurp_text(r / L"steamapps" / L"libraryfolders.vdf");
        std::regex re("\"path\"\\s+\"([^\"]+)\"");
        for (std::sregex_iterator it(vdf.begin(), vdf.end(), re), end; it != end; ++it) {
            libs.emplace_back(widen(unescape_backslashes((*it)[1])));
        }
    }
    for (const auto& l : libs) {
        std::string acf = slurp_text(l / L"steamapps" / (std::wstring(L"appmanifest_") + widen(kKcdAppId) + L".acf"));
        std::smatch m;
        if (std::regex_search(acf, m, std::regex("\"installdir\"\\s+\"([^\"]+)\""))) {
            fs::path g = l / L"steamapps" / L"common" / widen(m[1]);
            if (is_game_dir(g)) return g;
        }
    }
    return find_epic_game();
}

// Accepts the game folder, Bin or the exe's folder.
fs::path normalize_game_dir(fs::path p) {
    for (int up = 0; up < 3 && !p.empty(); ++up) {
        if (is_game_dir(p)) return p;
        p = p.parent_path();
    }
    return {};
}

// ---- Downloads ----------------------------------------------------------------------------------------------------------
void http_download(const std::wstring& url, const fs::path& out, const Log& log, const Progress& progress) {
    URL_COMPONENTS uc{sizeof(uc)};
    wchar_t host[256], path[2048];
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) fail(L"bad URL " + url);
    HINTERNET s = WinHttpOpen(L"KCD-Smooth-Frames-Setup/" SETUP_VERSION, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) fail(L"network unavailable");
    HINTERNET c = WinHttpConnect(s, host, uc.nPort, 0);
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                    : nullptr;
    auto close = [&] {
        if (r) WinHttpCloseHandle(r);
        if (c) WinHttpCloseHandle(c);
        WinHttpCloseHandle(s);
    };
    if (!r || !WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(r, nullptr)) {
        DWORD e = GetLastError();
        close();
        fail(L"download failed (" + std::to_wstring(e) + L"): " + url);
    }
    DWORD status = 0, len = sizeof(status);
    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &len, nullptr);
    if (status != 200) {
        close();
        fail(L"download failed (HTTP " + std::to_wstring(status) + L"): " + url);
    }
    wchar_t lenbuf[32] = {};
    DWORD lb = sizeof(lenbuf);
    uint64_t total = 0;
    if (WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH, nullptr, lenbuf, &lb, nullptr)) total = _wcstoui64(lenbuf, nullptr, 10);
    fs::path tmp = out;
    tmp += L".part";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) { close(); fail(L"cannot write " + tmp.wstring()); }
    std::vector<char> buf(1 << 16);
    uint64_t got = 0;
    int last = -2;
    for (;;) {
        DWORD n = 0;
        if (!WinHttpReadData(r, buf.data(), DWORD(buf.size()), &n)) { close(); fail(L"download interrupted: " + url); }
        if (!n) break;
        if (!f.write(buf.data(), n)) break;
        got += n;
        int pct = total ? int(got * 100 / total) : -1;
        if (pct != last) { progress(pct); last = pct; }
    }
    close();
    f.close();
    if (!f) {
        std::error_code ec;
        fs::remove(tmp, ec);
        fail(L"cannot write " + out.wstring() + L" (is the disk full? the downloads need about 500 MB for a moment)");
    }
    fs::rename(tmp, out);
    log(L"    downloaded " + std::to_wstring(got / (1024 * 1024)) + L" MB");
}

// Cached download checked against its pinned hash. Also reuses the PowerShell installer's cache.
fs::path get_verified(const Source& src, const fs::path& cache, const Log& log, const Progress& progress) {
    std::wstring name = fs::path(src.url).filename().wstring();
    std::vector<fs::path> candidates = {cache / name};
    if (wchar_t* la = _wgetenv(L"LOCALAPPDATA")) candidates.push_back(fs::path(la) / L"KCDEncore" / L"cache" / name);
    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::exists(c, ec) && sha_file(c) == src.zip_sha) {
            log(L"    already downloaded: " + name);
            return c;
        }
    }
    fs::create_directories(cache);
    fs::path out = cache / name;
    log(L"Downloading " + std::wstring(src.url));
    http_download(src.url, out, log, progress);
    std::string h = sha_file(out);
    if (h != src.zip_sha) {
        fs::remove(out);
        fail(L"the download of " + name + L" does not match its pinned SHA-256 (got " + widen(h) + L"). Nothing was installed.");
    }
    log(L"    checked: SHA-256 matches");
    return out;
}

// The first entry in the zip whose file name is `base` and whose content has the pinned hash.
Bytes extract(const fs::path& zip_path, const char* base, const char* sha) {
    FILE* fp = _wfopen(zip_path.c_str(), L"rb");
    if (!fp) fail(L"cannot open " + zip_path.wstring());
    _fseeki64(fp, 0, SEEK_END);
    uint64_t size = uint64_t(_ftelli64(fp));
    _fseeki64(fp, 0, SEEK_SET);
    mz_zip_archive z{};
    if (!mz_zip_reader_init_cfile(&z, fp, size, 0)) { fclose(fp); fail(L"cannot read " + zip_path.wstring()); }
    Bytes found;
    const size_t base_len = strlen(base);
    for (mz_uint i = 0, n = mz_zip_reader_get_num_files(&z); i < n && found.empty(); ++i) {
        if (mz_zip_reader_is_file_a_directory(&z, i)) continue;
        char name[1024];
        mz_zip_reader_get_filename(&z, i, name, sizeof(name));
        size_t len = strlen(name);
        if (len < base_len || _stricmp(name + len - base_len, base) != 0) continue;
        if (len > base_len && name[len - base_len - 1] != '/' && name[len - base_len - 1] != '\\') continue;
        size_t out = 0;
        void* p = mz_zip_reader_extract_to_heap(&z, i, &out, 0);
        if (!p) continue;
        Bytes b(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + out);
        mz_free(p);
        if (sha_bytes(b) == sha) found = std::move(b);
    }
    mz_zip_reader_end(&z);
    fclose(fp);
    if (found.empty()) fail(widen(base) + L" with the pinned SHA-256 was not found in " + zip_path.filename().wstring());
    return found;
}

// An older build of this mod (any version since 1.0) rather than another mod's dinput8.dll: it names both its own
// settings file and the frame generation runtime's settings file. Upstream KCD1 Clarity has only the first.
bool is_our_mod(const fs::path& p) {
    std::error_code ec;
    if (!fs::exists(p, ec)) return false;
    Bytes b = read_file(p);
    auto has = [&](const char* text) {
        std::string a = text;
        std::wstring w = widen(a);
        const uint8_t* q = reinterpret_cast<const uint8_t*>(a.data());
        const uint8_t* r = reinterpret_cast<const uint8_t*>(w.data());
        return std::search(b.begin(), b.end(), q, q + a.size()) != b.end() ||
               std::search(b.begin(), b.end(), r, r + w.size() * sizeof(wchar_t)) != b.end();
    };
    return has("kcd_clarity.ini") && has("rtx-encore");
}

Bytes embedded(int id) {
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    HGLOBAL h = res ? LoadResource(nullptr, res) : nullptr;
    const uint8_t* p = h ? static_cast<const uint8_t*>(LockResource(h)) : nullptr;
    if (!p) fail(L"this setup is damaged (mod file missing); download it again");
    return Bytes(p, p + SizeofResource(nullptr, res));
}

Bytes embedded_mod() {
    Bytes b = embedded(kModResource);
    if (sha_bytes(b) != MOD_DLL_SHA256) fail(L"this setup is damaged (mod file corrupted); download it again");
    return b;
}

struct Payload {
    std::vector<std::pair<std::string, Bytes>> files;  // target name in Bin\Win64 -> content
    std::map<std::string, std::string> pinned;           // runtime files: name -> pinned hash
};

// Runtime files already in the game folder with the pinned hash are used as they are: an update then downloads nothing.
Payload build_payload(const fs::path& bin, const fs::path& cache, const Log& log, const Progress& progress) {
    Payload p;
    auto installed = [&](const char* name, const char* sha) {
        std::error_code ec;
        return fs::exists(bin / name, ec) && sha_file(bin / name) == sha;
    };
    p.pinned["version.dll"] = kEncoreDllSha;
    if (installed("version.dll", kEncoreDllSha))
        p.files.emplace_back("version.dll", read_file(bin / L"version.dll"));
    else
        p.files.emplace_back("version.dll", extract(get_verified(kEncore, cache, log, progress), "rtx-encore.dll", kEncoreDllSha));
    fs::path sl;
    for (auto [name, sha] : kStreamlineFiles) {
        p.pinned[name] = sha;
        if (installed(name, sha)) {
            p.files.emplace_back(name, read_file(bin / name));
            continue;
        }
        if (sl.empty()) sl = get_verified(kStreamline, cache, log, progress);
        p.files.emplace_back(name, extract(sl, name, sha));
    }
    p.files.emplace_back("dinput8.dll", embedded_mod());
    return p;
}

// The downloads (about 470 MB) are only needed while installing. Removes just the files setup itself saved there.
void clean_cache(const fs::path& cache, const Log& log) {
    std::error_code ec;
    bool any = false;
    for (const Source* src : {&kEncore, &kStreamline}) any |= fs::remove(cache / fs::path(src->url).filename(), ec);
    fs::remove(cache, ec);                // only if empty
    fs::remove(cache.parent_path(), ec);  // only if empty
    if (any) log(L"    removed the downloaded zips");
}

// ---- State (Bin\Win64\.kcd-encore\manifest.json) ---------------------------------------------------------------------------
struct State {
    fs::path dir, path;
    json::Value root = json::Value::obj();

    json::Value& files() {
        json::Value* f = const_cast<json::Value*>(root.get("files"));
        if (!f || f->type != json::Value::Object) f = &root.set("files", json::Value::obj());
        return *f;
    }
    json::Value& tx() {
        json::Value* t = const_cast<json::Value*>(root.get("transactions"));
        if (!t) t = &root.set("transactions", json::Value::arr());
        if (t->type == json::Value::Object) {  // a single transaction written without its array
            json::Value one = *t;
            *t = json::Value::arr();
            t->a.push_back(one);
        } else if (t->type != json::Value::Array) {
            *t = json::Value::arr();
        }
        return *t;
    }
    std::string owned(const std::string& name) {
        const json::Value* v = files().get(name);
        return v && v->type == json::Value::String ? v->s : std::string();
    }
};

State load_state(const fs::path& bin) {
    State s;
    s.dir = bin / L".kcd-encore";
    s.path = s.dir / L"manifest.json";
    std::error_code ec;
    if (fs::exists(s.path, ec)) s.root = json::parse(slurp_text(s.path));
    if (s.root.type != json::Value::Object) s.root = json::Value::obj();
    s.files();
    s.tx();
    return s;
}

void save_state(State& s) {
    fs::create_directories(s.dir);
    std::string text = json::dump(s.root) + "\n";
    write_file(s.path, text.data(), text.size());
}

std::vector<std::string> names(const json::Value* v) {
    std::vector<std::string> out;
    if (!v) return out;
    if (v->type == json::Value::String) out.push_back(v->s);
    if (v->type == json::Value::Array)
        for (const auto& e : v->a)
            if (e.type == json::Value::String) out.push_back(e.s);
    return out;
}

// ---- Actions ------------------------------------------------------------------------------------------------------------
using AskForce = std::function<bool(const std::wstring&)>;

void install(const fs::path& bin, const fs::path& cache, bool force, const AskForce& ask, const Log& log,
             const Progress& progress) {
    if (game_running()) fail(L"Close Kingdom Come: Deliverance first.");
    State s = load_state(bin);
    Payload p = build_payload(bin, cache, log, progress);
    progress(-1);
    std::map<std::string, std::string> payload_sha;
    for (const auto& [name, data] : p.files) payload_sha[name] = sha_bytes(data);

    // Another mod's proxy DLL is only replaced with consent (it is backed up either way).
    for (const char* proxy : {"version.dll", "dinput8.dll"}) {
        fs::path t = bin / proxy;
        std::error_code ec;
        if (!fs::exists(t, ec) || !s.owned(proxy).empty() || force) continue;
        std::string h = sha_file(t);
        if (h == payload_sha[proxy] || (p.pinned.count(proxy) && p.pinned[proxy] == h)) continue;
        if (std::string(proxy) == "dinput8.dll" && is_our_mod(t)) continue;  // an older version: updated in place
        if (!ask(widen(proxy) + L" in the game folder belongs to another mod. Replace it? (It will be backed up and "
                                L"Uninstall puts it back.)"))
            fail(widen(proxy) + L" belongs to another mod; nothing was changed.");
    }

    const std::wstring now = timestamp();
    std::wstring id = now;
    for (int n = 2; fs::exists(s.dir / L"tx" / id); ++n) id = now + L"-" + std::to_wstring(n);  // never into an older backup
    fs::path tx_dir = s.dir / L"tx" / id;
    fs::create_directories(tx_dir);
    json::Value before = s.files();
    json::Value created = json::Value::arr(), replaced = json::Value::arr();
    auto record = [&] {
        json::Value t = json::Value::obj();
        t.set("id", json::Value::str(narrow(id)));
        t.set("release", json::Value::str(kRelease));
        t.set("created", created);
        t.set("replaced", replaced);
        t.set("before", before);
        s.tx().a.push_back(t);
        save_state(s);
    };
    try {
        for (const auto& [name, data] : p.files) {
            fs::path t = bin / name;
            std::error_code ec;
            if (fs::exists(t, ec)) {
                if (sha_file(t) == payload_sha[name]) {
                    s.files().set(name, json::Value::str(payload_sha[name]));
                    continue;
                }
                fs::copy_file(t, tx_dir / name, fs::copy_options::overwrite_existing);
                // An older copy of this mod that no installer recorded (copied by hand) is an upgrade: kept as a backup,
                // but Uninstall removes the mod instead of bringing the old version back without its runtime.
                if (name == "dinput8.dll" && s.owned(name) != sha_file(t) && is_our_mod(t))
                    created.a.push_back(json::Value::str(name));
                else
                    replaced.a.push_back(json::Value::str(name));
            } else {
                created.a.push_back(json::Value::str(name));
            }
            write_file(t, data.data(), data.size());
            s.files().set(name, json::Value::str(payload_sha[name]));
            log(L"    installed " + widen(name));
        }
        // The runtime's start settings (its own menu off), so that menu is hidden from the first start. Never replaces an
        // existing file; the runtime adds the settings that are missing. Not recorded: it is a settings file, like the ini.
        const fs::path settings = bin / L"rtx-encore.jsonc";
        if (std::error_code ec; !fs::exists(settings, ec)) {
            const Bytes b = embedded(kSettingsResource);
            write_file(settings, b.data(), b.size());
            log(L"    installed rtx-encore.jsonc (settings)");
        }
    } catch (...) {  // stopped halfway: what is already in place stays on record, so Uninstall can undo it
        record();
        throw;
    }
    record();
    log(L"Done: " + std::to_wstring(created.a.size()) + L" added, " + std::to_wstring(replaced.a.size()) +
        L" replaced (backed up).");
}

void rollback(const fs::path& bin, const Log& log) {
    State s = load_state(bin);
    if (s.tx().a.empty()) fail(L"Nothing to undo.");
    json::Value last = s.tx().a.back();
    const json::Value* idv = last.get("id");
    std::wstring id = idv ? widen(idv->s) : L"";
    fs::path tx_dir = s.dir / L"tx" / id;
    for (const auto& n : names(last.get("created"))) {
        fs::path t = bin / n;
        std::error_code ec;
        if (!fs::exists(t, ec)) continue;
        if (sha_file(t) == s.owned(n)) { fs::remove(t); log(L"    removed " + widen(n)); }
        else log(L"    " + widen(n) + L" changed since install; left in place");
    }
    for (const auto& n : names(last.get("replaced"))) {
        Bytes b = read_file(tx_dir / n);
        write_file(bin / n, b.data(), b.size());
        log(L"    restored " + widen(n));
    }
    const json::Value* before = last.get("before");
    s.root.set("files", before && before->type == json::Value::Object ? *before : json::Value::obj());
    s.tx().a.pop_back();
    save_state(s);
    log(L"Undid the install from " + id + L".");
}

void uninstall(const fs::path& bin, const Log& log) {
    if (game_running()) fail(L"Close Kingdom Come: Deliverance first.");
    // The mod was first installed by hand (the zip) if Setup found it unrecorded, or if it outlives the undoing below.
    // Its runtime files are then on no record either, and would keep running in the game without it.
    const fs::path mod = bin / L"dinput8.dll";
    bool by_hand = false;
    {
        State s = load_state(bin);
        for (const auto& t : s.tx().a) {
            const json::Value* id = t.get("id");
            const auto made = names(t.get("created"));
            by_hand |= id && std::find(made.begin(), made.end(), "dinput8.dll") != made.end() &&
                       is_our_mod(s.dir / L"tx" / widen(id->s) / L"dinput8.dll");
        }
    }
    while (!load_state(bin).tx().a.empty()) rollback(bin, log);
    State s = load_state(bin);
    for (const auto& [n, v] : s.files().o) {
        fs::path t = bin / n;
        std::error_code ec;
        if (v.type == json::Value::String && fs::exists(t, ec) && sha_file(t) == v.s) {
            fs::remove(t);
            log(L"    removed " + widen(n));
        }
    }
    if (is_our_mod(mod)) {
        by_hand = true;
        fs::remove(mod);
        log(L"    removed dinput8.dll");
    }
    if (by_hand) {
        auto drop = [&](const char* name, const char* sha) {
            std::error_code ec;
            if (!fs::exists(bin / name, ec)) return;
            if (sha_file(bin / name) == sha) {
                fs::remove(bin / name);
                log(L"    removed " + widen(name));
            } else {
                log(L"    " + widen(name) + L" is not the file this mod uses; left in place");
            }
        };
        drop("version.dll", kEncoreDllSha);
        for (auto [name, sha] : kStreamlineFiles) drop(name, sha);
    }
    std::error_code ec;
    fs::remove_all(s.dir, ec);
    log(L"Uninstalled. Your settings files (kcd_clarity.ini, rtx-encore.jsonc) and logs were left in place.");
}

struct Status {
    bool mod_installed = false, mod_current = false, runtime_ok = true, foreign_proxy = false;
    std::wstring text;
};

Status get_status(const fs::path& bin) {
    Status st;
    State s = load_state(bin);
    std::error_code ec;
    fs::path mod = bin / L"dinput8.dll";
    if (fs::exists(mod, ec)) {
        std::string h = sha_file(mod);
        st.mod_installed = !s.owned("dinput8.dll").empty() || h == MOD_DLL_SHA256 || is_our_mod(mod);
        st.mod_current = h == MOD_DLL_SHA256;
        st.foreign_proxy = !st.mod_installed;
    }
    if (fs::exists(bin / L"version.dll", ec) && sha_file(bin / L"version.dll") != kEncoreDllSha) st.foreign_proxy = true;
    int missing = 0;
    for (auto [name, sha] : kStreamlineFiles)
        if (!fs::exists(bin / name, ec) || sha_file(bin / name) != sha) ++missing;
    if (!fs::exists(bin / L"version.dll", ec)) ++missing;
    st.runtime_ok = missing == 0;
    if (st.mod_current && st.runtime_ok) st.text = L"Installed and up to date (version " SETUP_VERSION L").";
    else if (st.mod_installed) st.text = L"An older version is installed. Install updates it and keeps your settings.";
    else if (st.foreign_proxy) st.text = L"Not installed. Another mod's DLL is in the game folder (Setup will ask before replacing it).";
    else st.text = L"Not installed.";
    return st;
}

// ---- Command line -----------------------------------------------------------------------------------------------------------
int run_cli(int argc, wchar_t** argv) {
    std::wstring action, game, cache, logpath;
    bool force = false;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--install" || a == L"--uninstall" || a == L"--status" || a == L"--rollback") action = a.substr(2);
        else if (a == L"--force") force = true;
        else if (i + 1 < argc && a == L"--game") game = argv[++i];
        else if (i + 1 < argc && a == L"--cache") cache = argv[++i];
        else if (i + 1 < argc && a == L"--log") logpath = argv[++i];
    }
    std::ofstream lf;
    if (!logpath.empty()) lf.open(fs::path(logpath), std::ios::binary | std::ios::trunc);
    Log log = [&](const std::wstring& m) { if (lf) lf << narrow(m) << "\n" << std::flush; };
    Progress progress = [](int) {};
    try {
        fs::path g = game.empty() ? find_game() : normalize_game_dir(game);
        if (g.empty()) fail(L"Kingdom Come: Deliverance not found. Pass --game <folder>.");
        fs::path bin = bin_dir(g);
        fs::path c = cache.empty() ? fs::path(_wgetenv(L"LOCALAPPDATA")) / L"KCDSmoothFrames" / L"cache" : fs::path(cache);
        log(L"Game: " + g.wstring());
        if (action == L"install") {
            install(bin, c, force, [](const std::wstring&) { return false; }, log, progress);
            if (cache.empty()) clean_cache(c, log);  // a folder passed with --cache is kept
        } else if (action == L"uninstall") {
            uninstall(bin, log);
            if (cache.empty()) clean_cache(c, log);
        }
        else if (action == L"rollback") { if (game_running()) fail(L"Close the game first."); rollback(bin, log); }
        else log(get_status(bin).text);
        return 0;
    } catch (const std::exception& e) {
        log(L"ERROR: " + widen(e.what()));
        return 1;
    }
}

// ---- Window -----------------------------------------------------------------------------------------------------------------
enum : UINT { WM_APP_LOG = WM_APP + 1, WM_APP_PROGRESS, WM_APP_DONE };
enum { ID_BROWSE = 100, ID_INSTALL, ID_UNINSTALL, ID_CLOSE };

HWND g_wnd, g_title, g_sub, g_gamelabel, g_game, g_browse, g_status, g_install, g_uninstall, g_close, g_progress, g_log,
    g_note;
HFONT g_font, g_font_title;
fs::path g_game_dir;
std::atomic<bool> g_busy;

const wchar_t* kNote =
    L"Setup downloads two files from their official GitHub releases and checks each against a pinned SHA-256:\r\n"
    L"  \x2022 RTX Encore 2.5.0, the frame generation runtime by SilyNoMeta (github.com/SilyNoMeta/rtx-encore)\r\n"
    L"  \x2022 NVIDIA Streamline 2.14.16 (github.com/NVIDIA-RTX/Streamline)\r\n"
    L"Anything it replaces is backed up; Uninstall puts the game folder back as it was. No admin rights needed.";

void post_log(const std::wstring& m) { PostMessageW(g_wnd, WM_APP_LOG, 0, reinterpret_cast<LPARAM>(new std::wstring(m))); }

void refresh() {
    SetWindowTextW(g_game, g_game_dir.empty() ? L"(not found: click Browse and pick the game folder)" : g_game_dir.c_str());
    bool have = !g_game_dir.empty();
    Status st;
    if (have) {
        try { st = get_status(bin_dir(g_game_dir)); } catch (const std::exception& e) { st.text = widen(e.what()); }
    } else {
        st.text = L"Kingdom Come: Deliverance was not found through Steam or Epic Games.";
    }
    SetWindowTextW(g_status, st.text.c_str());
    SetWindowTextW(g_install, st.mod_installed && !(st.mod_current && st.runtime_ok) ? L"Update" :
                              st.mod_current && st.runtime_ok ? L"Repair" : L"Install");
    bool busy = g_busy;
    EnableWindow(g_install, have && !busy);
    EnableWindow(g_uninstall, have && !busy && st.mod_installed);
    EnableWindow(g_browse, !busy);
}

void start(bool do_install) {
    if (g_busy.exchange(true)) return;
    refresh();
    SendMessageW(g_log, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L""));
    fs::path bin = bin_dir(g_game_dir);
    std::thread([bin, do_install] {
        Log log = post_log;
        Progress progress = [](int pct) { PostMessageW(g_wnd, WM_APP_PROGRESS, WPARAM(pct), 0); };
        bool ok = true;
        try {
            if (bin.empty()) fail(L"The game is no longer in that folder.");
            const fs::path cache = fs::path(_wgetenv(L"LOCALAPPDATA")) / L"KCDSmoothFrames" / L"cache";
            if (do_install) {
                install(bin, cache, false,
                        [](const std::wstring& q) {
                            return MessageBoxW(g_wnd, q.c_str(), L"KCD Smooth Frames Setup", MB_YESNO | MB_ICONWARNING) == IDYES;
                        },
                        log, progress);
                clean_cache(cache, log);
                log(L"\r\nStart the game and press Delete to open the menu.");
            } else {
                uninstall(bin, log);
                clean_cache(cache, log);
            }
        } catch (const std::exception& e) {
            ok = false;
            log(L"ERROR: " + widen(e.what()));
        }
        PostMessageW(g_wnd, WM_APP_DONE, ok, 0);
    }).detach();
}

void browse() {
    IFileOpenDialog* d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return;
    DWORD opts = 0;
    d->GetOptions(&opts);
    d->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    d->SetTitle(L"Pick the Kingdom Come: Deliverance folder");
    if (SUCCEEDED(d->Show(g_wnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(d->GetResult(&item))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                fs::path g = normalize_game_dir(p);
                if (g.empty())
                    MessageBoxW(g_wnd, L"That folder doesn't contain Kingdom Come: Deliverance 1.9.8 from Steam or Epic Games.",
                                L"KCD Smooth Frames Setup", MB_OK | MB_ICONINFORMATION);
                else
                    g_game_dir = g;
                CoTaskMemFree(p);
            }
            item->Release();
        }
    }
    d->Release();
    refresh();
}

void make_fonts(UINT dpi) {
    if (g_font) DeleteObject(g_font);
    if (g_font_title) DeleteObject(g_font_title);
    NONCLIENTMETRICSW m{sizeof(m)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(m), &m, 0, dpi);
    g_font = CreateFontIndirectW(&m.lfMessageFont);
    LOGFONTW t = m.lfMessageFont;
    t.lfHeight = t.lfHeight * 7 / 4;
    t.lfWeight = FW_SEMIBOLD;
    g_font_title = CreateFontIndirectW(&t);
}

void layout(HWND w) {
    UINT dpi = GetDpiForWindow(w);
    auto S = [dpi](int v) { return MulDiv(v, int(dpi), 96); };
    RECT rc;
    GetClientRect(w, &rc);
    int W = rc.right, H = rc.bottom, m = S(16), x = m, cw = W - 2 * m;
    int y = m;
    MoveWindow(g_title, x, y, cw, S(34), TRUE); y += S(36);
    MoveWindow(g_sub, x, y, cw, S(20), TRUE); y += S(30);
    MoveWindow(g_gamelabel, x, y, cw, S(18), TRUE); y += S(20);
    MoveWindow(g_game, x, y, cw - S(96), S(24), TRUE);
    MoveWindow(g_browse, x + cw - S(88), y - S(1), S(88), S(26), TRUE); y += S(34);
    MoveWindow(g_status, x, y, cw, S(36), TRUE); y += S(40);
    int bw = S(110), bh = S(30);
    MoveWindow(g_install, x, y, bw, bh, TRUE);
    MoveWindow(g_uninstall, x + bw + S(8), y, bw, bh, TRUE);
    MoveWindow(g_close, x + cw - bw, y, bw, bh, TRUE); y += bh + S(10);
    MoveWindow(g_progress, x, y, cw, S(14), TRUE); y += S(22);
    int note_h = S(74);
    MoveWindow(g_log, x, y, cw, H - y - note_h - m - S(6), TRUE);
    MoveWindow(g_note, x, H - m - note_h, cw, note_h, TRUE);
}

void set_fonts() {
    for (HWND h : {g_sub, g_gamelabel, g_game, g_browse, g_status, g_install, g_uninstall, g_close, g_log, g_note})
        SendMessageW(h, WM_SETFONT, WPARAM(g_font), TRUE);
    SendMessageW(g_title, WM_SETFONT, WPARAM(g_font_title), TRUE);
}

LRESULT CALLBACK wndproc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_wnd = w;
        HINSTANCE hi = GetModuleHandleW(nullptr);
        auto ctl = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id = 0) {
            return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, w,
                                   reinterpret_cast<HMENU>(INT_PTR(id)), hi, nullptr);
        };
        g_title = ctl(L"STATIC", L"KCD Smooth Frames " SETUP_VERSION, SS_LEFT);
        g_sub = ctl(L"STATIC", L"Adds DLSS, DLAA and frame generation to Kingdom Come: Deliverance.", SS_LEFT);
        g_gamelabel = ctl(L"STATIC", L"Game folder:", SS_LEFT);
        g_game = ctl(L"EDIT", L"", WS_BORDER | ES_READONLY | ES_AUTOHSCROLL);
        g_browse = ctl(L"BUTTON", L"Browse...", BS_PUSHBUTTON, ID_BROWSE);
        g_status = ctl(L"STATIC", L"", SS_LEFT);
        g_install = ctl(L"BUTTON", L"Install", BS_DEFPUSHBUTTON, ID_INSTALL);
        g_uninstall = ctl(L"BUTTON", L"Uninstall", BS_PUSHBUTTON, ID_UNINSTALL);
        g_close = ctl(L"BUTTON", L"Close", BS_PUSHBUTTON, ID_CLOSE);
        g_progress = ctl(PROGRESS_CLASSW, L"", 0);
        g_log = ctl(L"EDIT", L"", WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL);
        g_note = ctl(L"STATIC", kNote, SS_LEFT);
        make_fonts(GetDpiForWindow(w));
        set_fonts();
        layout(w);
        g_game_dir = find_game();
        refresh();
        return 0;
    }
    case WM_SIZE: layout(w); return 0;
    case WM_DPICHANGED: {
        make_fonts(HIWORD(wp));
        set_fonts();
        const RECT* r = reinterpret_cast<const RECT*>(lp);
        SetWindowPos(w, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        if (reinterpret_cast<HWND>(lp) == g_game || reinterpret_cast<HWND>(lp) == g_log) break;
        SetBkMode(HDC(wp), TRANSPARENT);
        return LRESULT(GetSysColorBrush(COLOR_WINDOW));
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_BROWSE: browse(); return 0;
        case ID_INSTALL: start(true); return 0;
        case ID_UNINSTALL:
            if (MessageBoxW(w, L"Remove KCD Smooth Frames and put the game folder back as it was before?",
                            L"KCD Smooth Frames Setup", MB_YESNO | MB_ICONQUESTION) == IDYES)
                start(false);
            return 0;
        case ID_CLOSE: SendMessageW(w, WM_CLOSE, 0, 0); return 0;
        }
        break;
    case WM_APP_LOG: {
        std::unique_ptr<std::wstring> m(reinterpret_cast<std::wstring*>(lp));
        int len = GetWindowTextLengthW(g_log);
        SendMessageW(g_log, EM_SETSEL, len, len);
        std::wstring line = (len ? L"\r\n" : L"") + *m;
        SendMessageW(g_log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(line.c_str()));
        return 0;
    }
    case WM_APP_PROGRESS: {
        int pct = int(wp);
        LONG_PTR style = GetWindowLongPtrW(g_progress, GWL_STYLE);
        if (pct < 0) {
            if (!(style & PBS_MARQUEE)) SetWindowLongPtrW(g_progress, GWL_STYLE, style | PBS_MARQUEE);
            SendMessageW(g_progress, PBM_SETMARQUEE, TRUE, 30);
        } else {
            if (style & PBS_MARQUEE) {
                SendMessageW(g_progress, PBM_SETMARQUEE, FALSE, 0);
                SetWindowLongPtrW(g_progress, GWL_STYLE, style & ~PBS_MARQUEE);
            }
            SendMessageW(g_progress, PBM_SETPOS, pct, 0);
        }
        return 0;
    }
    case WM_APP_DONE: {
        g_busy = false;
        LONG_PTR style = GetWindowLongPtrW(g_progress, GWL_STYLE);
        SendMessageW(g_progress, PBM_SETMARQUEE, FALSE, 0);
        SetWindowLongPtrW(g_progress, GWL_STYLE, style & ~PBS_MARQUEE);
        SendMessageW(g_progress, PBM_SETPOS, wp ? 100 : 0, 0);
        refresh();
        return 0;
    }
    case WM_CLOSE:
        if (g_busy && MessageBoxW(w, L"Setup is still working. Close anyway?", L"KCD Smooth Frames Setup",
                                  MB_YESNO | MB_ICONWARNING) != IDYES)
            return 0;
        DestroyWindow(w);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR, int show) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc > 1) return run_cli(argc, argv);

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = hi;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"KCDSmoothFramesSetup";
    RegisterClassExW(&wc);
    UINT dpi = GetDpiForSystem();
    int w = MulDiv(640, int(dpi), 96), h = MulDiv(560, int(dpi), 96);
    HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"KCD Smooth Frames Setup", WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX,
                               CW_USEDEFAULT, CW_USEDEFAULT, w, h, nullptr, nullptr, hi, nullptr);
    ShowWindow(wnd, show);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    CoUninitialize();
    return 0;
}
