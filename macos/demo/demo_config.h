// demo_config.h — macOS catcher-demo 配置（键名/优先级与 Windows 一致）
#pragma once

#include <string>

struct DemoConfig {
    std::string coordinator_url = "ws://127.0.0.1:8443";
    std::string host_id;
    std::string client_id;
    std::string stun_server;
    int         connection_timeout_ms = 0;

    int width = 0;
    int height = 0;
    int fps = 0;
    int bitrate_kbps = 0;
    int audio_channels = 0;

    int log_level = 0;
    std::string log_file;

    int duration_sec = 0;
    int rounds = 1;
    int reuse_sessions = 1;
    int reuse_gap_sec = 0;
    int round_gap_sec = 0;
    bool list_only = false;
    bool release_on_exit = false;
    bool fullscreen = false;
    bool relative_mouse = true;
    bool input_test = false;
    bool stats_overlay = false;
    bool headless = false;
    bool auto_reconnect = false;
    int dump_every = 0;
    std::string dump_prefix = "frame";
};

std::string demo_default_config_path();
bool demo_config_load(const std::string& path, DemoConfig* out, std::string* err, bool* file_found);
