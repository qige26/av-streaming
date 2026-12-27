// demo_config.cpp — 键 = 值 配置解析（与 Windows demo_config.cpp 同键名/同错误口径）
#include "demo_config.h"

#include <mach-o/dyld.h>
#include <stdlib.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace {

std::string trim(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

bool parse_int(const std::string& v, int* out)
{
    if (v.empty()) return false;
    char* end = nullptr;
    long n = std::strtol(v.c_str(), &end, 10);
    if (end == v.c_str() || *end != '\0') return false;
    *out = (int)n;
    return true;
}

bool parse_bool(const std::string& v, bool* out)
{
    if (v == "1" || v == "true" || v == "yes" || v == "on") { *out = true; return true; }
    if (v == "0" || v == "false" || v == "no" || v == "off") { *out = false; return true; }
    return false;
}

bool file_exists(const std::string& p)
{
    return access(p.c_str(), R_OK) == 0;
}

}  // namespace

std::string demo_default_config_path()
{
    char buf[4096];
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) == 0) {
        char real[4096];
        const char* exe = realpath(buf, real) ? real : buf;
        std::string p(exe);
        size_t slash = p.find_last_of('/');
        if (slash != std::string::npos) p.resize(slash + 1);
        // .app/Contents/MacOS/exe -> Contents/Resources/config/catcher.conf
        std::string rsrc = p + "../Resources/config/catcher.conf";
        if (file_exists(rsrc)) return rsrc;
        // dist/macOS/app/catcher-demo.app/Contents/MacOS/exe -> dist/macOS/config/catcher.conf
        std::string dist_cfg = p + "../../../../config/catcher.conf";
        if (file_exists(dist_cfg)) return dist_cfg;
        std::string local = p + "config/catcher.conf";
        if (file_exists(local)) return local;
        return local;
    }
    return "config/catcher.conf";
}

bool demo_config_load(const std::string& path, DemoConfig* out, std::string* err, bool* file_found)
{
    if (file_found) *file_found = false;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        if (!file_exists(path)) return true;
        if (err) *err = "配置文件存在但打不开：" + path;
        return false;
    }
    if (file_found) *file_found = true;

    std::string line;
    int lineno = 0;
    while (std::getline(in, line)) {
        ++lineno;
        const std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        const size_t eq = t.find('=');
        if (eq == std::string::npos) {
            if (err) *err = "第 " + std::to_string(lineno) + " 行不是 `键 = 值`：" + t;
            return false;
        }
        const std::string key = trim(t.substr(0, eq));
        const std::string val = trim(t.substr(eq + 1));
        auto want_int = [&](int* dst) -> bool {
            if (!parse_int(val, dst)) {
                if (err) *err = key + " 需要一个整数，得到 `" + val + "`（第 " + std::to_string(lineno) + " 行）";
                return false;
            }
            return true;
        };
        auto want_bool = [&](bool* dst) -> bool {
            if (!parse_bool(val, dst)) {
                if (err) *err = key + " 需要一个布尔值，得到 `" + val + "`（第 " + std::to_string(lineno) + " 行）";
                return false;
            }
            return true;
        };

        if (key == "coordinator_url") out->coordinator_url = val;
        else if (key == "host_id") out->host_id = val;
        else if (key == "client_id") out->client_id = val;
        else if (key == "stun_server") out->stun_server = val;
        else if (key == "connection_timeout_ms") { if (!want_int(&out->connection_timeout_ms)) return false; }
        else if (key == "width") { if (!want_int(&out->width)) return false; }
        else if (key == "height") { if (!want_int(&out->height)) return false; }
        else if (key == "fps") { if (!want_int(&out->fps)) return false; }
        else if (key == "bitrate_kbps") { if (!want_int(&out->bitrate_kbps)) return false; }
        else if (key == "audio_channels") { if (!want_int(&out->audio_channels)) return false; }
        else if (key == "log_level") { if (!want_int(&out->log_level)) return false; }
        else if (key == "log_file") out->log_file = val;
        else if (key == "duration_sec") { if (!want_int(&out->duration_sec)) return false; }
        else if (key == "rounds") { if (!want_int(&out->rounds)) return false; }
        else if (key == "reuse_sessions") { if (!want_int(&out->reuse_sessions)) return false; }
        else if (key == "reuse_gap_sec") { if (!want_int(&out->reuse_gap_sec)) return false; }
        else if (key == "round_gap_sec") { if (!want_int(&out->round_gap_sec)) return false; }
        else if (key == "list_only") { if (!want_bool(&out->list_only)) return false; }
        else if (key == "release_on_exit") { if (!want_bool(&out->release_on_exit)) return false; }
        else if (key == "fullscreen") { if (!want_bool(&out->fullscreen)) return false; }
        else if (key == "relative_mouse") { if (!want_bool(&out->relative_mouse)) return false; }
        else if (key == "input_test") { if (!want_bool(&out->input_test)) return false; }
        else if (key == "stats_overlay") { if (!want_bool(&out->stats_overlay)) return false; }
        else if (key == "headless") { if (!want_bool(&out->headless)) return false; }
        else if (key == "auto_reconnect") { if (!want_bool(&out->auto_reconnect)) return false; }
        else if (key == "dump_every") { if (!want_int(&out->dump_every)) return false; }
        else if (key == "dump_prefix") out->dump_prefix = val;
        else {
            if (err) *err = "未知配置键 `" + key + "`（第 " + std::to_string(lineno) + " 行）";
            return false;
        }
    }
    return true;
}
