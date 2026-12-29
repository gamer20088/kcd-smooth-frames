// Offline test of encore/encore_config.cpp: in-place edits of an rtx-encore.jsonc keep everything but the value.
//   cl /std:c++20 /EHsc /I..\..\src ..\..\tests\encore_config_test.cpp ..\..\src\encore\encore_config.cpp
// Optional argument: a copy of a real rtx-encore.jsonc to edit as well (the copy is modified).
#include "encore/encore_config.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

namespace kc {
void logf(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    printf("  log: ");
    vprintf(fmt, a);
    printf("\n");
    va_end(a);
}
}  // namespace kc

namespace ec = kc::encore_config;
static int g_fail;
#define CHECK(c, ...)                                   \
    do {                                                \
        if (!(c)) {                                     \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
            ++g_fail;                                   \
        }                                               \
    } while (0)

static std::string read_all(const std::wstring& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

static const char kSample[] =
    "\xEF\xBB\xBF{\n"
    "  \"configVersion\": 4,\n"
    "  // a comment with \"frameGeneration\": { \"multiplier\": 9 }\n"
    "  \"frameGeneration\": {\n"
    "    \"mode\": \"fixed\",                         // fixed, dynamic, game\n"
    "    \"multiplier\": 2,                         /* block */\n"
    "    \"flipMeteringBypass\": \"auto\",\n"
    "    \"nested\": { \"multiplier\": 7 },\n"
    "    \"frameGenerationWithoutGameFg\": true     // last\n"
    "  },\n"
    "  \"empty\": {},\n"
    "  \"menuState\": { \"menuKey\": 46 }\n"
    "}\n";

int main(int argc, char** argv) {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring path = std::wstring(tmp) + L"kcd_encore_config_test.jsonc";
    DeleteFileW((path + L".nativefg-backup").c_str());
    {
        std::ofstream f(path, std::ios::binary);
        f << kSample;
    }
    ec::set_path(path);
    CHECK(ec::get("frameGeneration", "multiplier") == "2", "multiplier %s", ec::get("frameGeneration", "multiplier").c_str());
    CHECK(ec::get("frameGeneration", "mode") == "fixed", "mode");
    CHECK(ec::get("menuState", "menuKey") == "46", "menuKey");
    CHECK(ec::get("frameGeneration", "missing").empty(), "missing key");
    CHECK(ec::set_many({{"frameGeneration", "multiplier", "3"}, {"frameGeneration", "mode", ec::str("dynamic")},
                        {"frameGeneration", "flipMeteringBypass", "true"}}),
          "set_many");
    CHECK(ec::get("frameGeneration", "multiplier") == "3", "multiplier after");
    CHECK(ec::get("frameGeneration", "mode") == "dynamic", "mode after");
    CHECK(ec::get("frameGeneration", "flipMeteringBypass") == "true", "flip after");
    std::string t = read_all(path);
    std::string want = kSample;
    want.replace(want.find("\"fixed\""), 7, "\"dynamic\"");
    want.replace(want.find("\"multiplier\": 2") + 14, 1, "3");
    want.replace(want.find("\"auto\""), 6, "true");
    CHECK(t == want, "only the values changed:\n%s", t.c_str());
    CHECK(t.find("{ \"multiplier\": 7 }") != std::string::npos, "nested object untouched");
    CHECK(ec::set("empty", "added", "1") && ec::get("empty", "added") == "1", "insert into empty object");
    CHECK(ec::set("frameGeneration", "dynamicTargetFrameRate", "120") &&
              ec::get("frameGeneration", "dynamicTargetFrameRate") == "120" &&
              ec::get("frameGeneration", "multiplier") == "3",
          "insert into object");
    CHECK(read_all(path).compare(0, 3, "\xEF\xBB\xBF") == 0, "BOM kept");
    CHECK(GetFileAttributesW((path + L".nativefg-backup").c_str()) != INVALID_FILE_ATTRIBUTES, "backup made");
    CHECK(read_all(path + L".nativefg-backup") == kSample, "backup is the original");

    for (const char* broken : {
             R"({"frameGeneration":{"multiplier":2})",
             R"({"frameGeneration":{"multiplier":2,"mode":"fixed}})",
             R"({"frameGeneration":{"multiplier":2},"other":[1,2}})",
             R"({"frameGeneration":{"multiplier":2}} /* unfinished)",
             R"({"frameGeneration":{"multiplier":2}} {"next":1})"}) {
        std::ofstream(path, std::ios::binary) << broken;
        ec::set_path(path);
        CHECK(!ec::available() && ec::get("frameGeneration", "multiplier").empty(), "accepted incomplete file: %s", broken);
        CHECK(!ec::set("frameGeneration", "multiplier", "4") && read_all(path) == broken,
              "edited incomplete file: %s", broken);
    }
    std::ofstream(path, std::ios::binary) << R"({"frameGeneration":{"multiplier":2},"items":[{"msg":"} ] \""}]})";
    CHECK(ec::get("frameGeneration", "multiplier") == "2", "complete file after partial write");
    std::ofstream(path, std::ios::binary) << kSample << std::string(1024 * 1024, ' ');
    CHECK(!ec::available(), "oversized settings file accepted");

    if (argc > 1) {  // a real file copy
        wchar_t w[MAX_PATH];
        MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, w, MAX_PATH);
        ec::set_path(w);
        const std::string before = read_all(w);
        printf("real file: mode %s, multiplier %s, menuKey %s, reflexMode %s, vsync %s, fgPreset %s\n",
               ec::get("frameGeneration", "mode").c_str(), ec::get("frameGeneration", "multiplier").c_str(),
               ec::get("menuState", "menuKey").c_str(), ec::get("nativeMenuFeatures", "reflexMode").c_str(),
               ec::get("nativeMenuFeatures", "vsync").c_str(), ec::get("dlssPresets", "dlssFgPreset").c_str());
        const std::string m = ec::get("frameGeneration", "multiplier");
        CHECK(ec::set("frameGeneration", "multiplier", "3"), "real set");
        CHECK(ec::set("frameGeneration", "multiplier", m), "real restore");
        CHECK(read_all(w) == before, "real file byte-identical after set + restore");
    }
    printf(g_fail ? "encore_config_test: %d FAILED\n" : "encore_config_test: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
