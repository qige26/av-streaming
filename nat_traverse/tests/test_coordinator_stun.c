/*
 * test_coordinator_stun.c —— SO-01：协调器下发的 STUN 地址，显式配置优先
 *
 * 被测的事实（`nat_core.c` 的 `nt_config_apply_coordinator_stun`）：
 *   · 本地**显式**配置了 `stun_server` ⇒ 协调器下发的地址**不得**覆盖它；
 *   · 本地没配置（`NULL`/空）⇒ 用协调器下发的那个；
 *   · 老 LC 不发 `stun_addr`（空串）⇒ 保持原值；
 *   · 重新 `nt_init` 会重新判定"是否显式"（不能把上一轮的状态带过来）。
 *
 * 🔴 **为什么要有它**：这条优化改的是**全局配置**，写错方向（协调器覆盖了用户
 * 显式指定的 STUN）会让"用户明确配置了内网 STUN"的部署悄悄失效 —— 症状是
 * 打洞/中继行为与配置不符，而不是报错。`docs/串流启动优化方案.md` §6 SO-01
 * 的"显式配置优先，不可反"就是这条判据。
 *
 * ⚠️ 本用例只碰配置，不建 ICE、不连网络（`nt_init` 的 WSAStartup/pal_init 是
 * 进程级副作用，与其它用例同形）。
 */
#include "nat_traverse.h"
#include "nat_traverse_internal.h"

#include <stdio.h>
#include <string.h>

static int g_fails;

static void expect_stun(const char *label, const char *want) {
    char got[256];
    nt_config_get_stun_server(got, sizeof(got));
    int ok = (strcmp(got, want) == 0);
    printf("    %s %s：期望 \"%s\"，实际 \"%s\"\n", ok ? "✓" : "✗", label, want, got);
    if (!ok) g_fails++;
}

static int init_with_stun(const char *stun) {
    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.stun_server = stun;
    return nt_init(&cfg);
}

/* ── ①：显式配置优先（不可被协调器覆盖） ── */
static void case_explicit_wins(void) {
    printf("  ① 显式配置优先：协调器地址不得覆盖\n");
    if (init_with_stun("10.1.1.1:3478") != NT_OK) { g_fails++; return; }
    nt_config_apply_coordinator_stun("192.0.2.1:3478");
    expect_stun("显式地址保持", "10.1.1.1:3478");
    nt_cleanup();
}

/* ── ②：未配置 ⇒ 采用协调器地址 ── */
static void case_coordinator_fills_default(void) {
    printf("  ② 未显式配置：采用协调器地址\n");
    if (init_with_stun(NULL) != NT_OK) { g_fails++; return; }
    nt_config_apply_coordinator_stun("192.0.2.1:3478");
    expect_stun("协调器地址生效", "192.0.2.1:3478");
    nt_cleanup();
}

/* ── ③：老 LC 不发 stun_addr（空串）⇒ 保持原值 ── */
static void case_empty_is_ignored(void) {
    printf("  ③ 空串（老 LC）⇒ 不覆盖\n");
    if (init_with_stun(NULL) != NT_OK) { g_fails++; return; }
    nt_config_apply_coordinator_stun("");
    expect_stun("仍是默认值", "stun.l.google.com:19302");
    nt_config_apply_coordinator_stun(NULL);
    expect_stun("NULL 也不覆盖", "stun.l.google.com:19302");
    nt_cleanup();
}

/* ── ④：默认值可被覆盖（init(NULL) 也算"未显式配置"） ── */
static void case_default_is_overridable(void) {
    printf("  ④ nt_init(NULL) ⇒ 默认 STUN 可被协调器替换\n");
    if (nt_init(NULL) != NT_OK) { g_fails++; return; }
    nt_config_apply_coordinator_stun("198.51.100.7:3478");
    expect_stun("默认值被替换", "198.51.100.7:3478");
    nt_cleanup();
}

/* ── ⑤：重新 init 必须重新判定"是否显式" ── */
static void case_reinit_resets_flag(void) {
    printf("  ⑤ 重新 init 复位：上一轮的显式标记不得残留\n");
    if (init_with_stun("10.1.1.1:3478") != NT_OK) { g_fails++; return; }
    nt_config_apply_coordinator_stun("192.0.2.1:3478");
    expect_stun("第一轮：显式优先", "10.1.1.1:3478");
    nt_cleanup();

    if (init_with_stun(NULL) != NT_OK) { g_fails++; return; }
    nt_config_apply_coordinator_stun("192.0.2.1:3478");
    expect_stun("第二轮：协调器生效", "192.0.2.1:3478");
    nt_cleanup();
}

/* ── ⑥：畸形地址必须忽略（协调器没起 STUN 时会下发 ":13478" 之类） ── */
static void case_malformed_is_ignored(void) {
    printf("  ⑥ 畸形 stun_addr ⇒ 保持原值（不能让空主机名去 gather）\n");
    if (init_with_stun(NULL) != NT_OK) { g_fails++; return; }
    const char *bad[] = { ":13478", "127.0.0.1:", "127.0.0.1:0", "127.0.0.1:99999" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        nt_config_apply_coordinator_stun(bad[i]);
        expect_stun(bad[i], "stun.l.google.com:19302");
    }
    nt_cleanup();
}

int main(void) {
    printf("test_coordinator_stun —— SO-01 配置优先级\n");

    case_explicit_wins();
    case_coordinator_fills_default();
    case_empty_is_ignored();
    case_default_is_overridable();
    case_reinit_resets_flag();
    case_malformed_is_ignored();

    if (g_fails) {
        printf("结果：%d 条失败\n", g_fails);
    } else {
        printf("结果：全部通过\n");
    }
    return g_fails ? 1 : 0;
}
