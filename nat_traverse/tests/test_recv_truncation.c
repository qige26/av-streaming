/*
 * test_recv_truncation.c - 接收槽位截断（T-13 收尾）
 *
 * 被测的事实（`ice_agent.c` 的 `on_recv()`）：
 *
 *     size_t copy_size = (size > RECV_BUF_SIZE - 1) ? RECV_BUF_SIZE - 1 : size;
 *
 * 这一句**砍掉报文尾部且不置任何标志**，`nt_recv()` 又把砍短后的长度当正常长度返回
 * ⇒ **接收方分辨不出**。本用例把"库接受了一条比槽位宽的报文、对端只拿到砍短的"钉成
 * 可执行的事实，并钉住**那行日志真的打出来**。
 *
 * 🔴 2026-09-25：槽位已**回退 2048**（T-13 初版改 1280 的依据被推翻，见方案 §10.7 / R-02），
 * 所以下面两个常量跟着回退。回退的理由：三条 ICE 连接上跑的**不是 KCP**，真实上界是
 * **1432 B**（音频 FEC 包 = `sizeof(audio_fec_packet_t)`(24) + AES 缓冲 1408），
 * 1280 会把整条音频 FEC 包截掉。2048 留 616 B 余量。
 * 📌 本用例**不是**"槽位够不够"的判据（正常流量到不了 2047），它是**截断机制本身**
 * 的守卫 + 那条日志的守卫。
 *
 * 这个不变量原来被认为"没有缝可注入"（`RECV_BUF_SIZE` 是 `ice_agent.c` 的文件内宏，
 * `on_recv()` 是 static）。那个判断错了一半：缝不在 `on_recv()` 内部，而在**公开 API 的
 * 边界**上 —— `nt_send()` 把任意长度原样交给 `juice_send()`（`ice_agent.c:568`），
 * 于是"发一条 3000 B 的报文"就能从外面走到那句截断。所以这里不需要任何新钩子，
 * 只用公开 API 在本机搭一对真的 ICE 连接。
 *
 * 三个用例：
 *   ① 夹具自检：回环对建得起来（双方 nt_wait_connected 都成功）。
 *   ② 对照：64 B 原样往返（收到 64），且 stderr 里**没有**截断行。
 *   ③ 主判据：发 3000 B ⇒ `nt_send` **接受**（返回 3000，不是错误），
 *      对端 `nt_recv` 返回 **2047** 且是正数（不是 NT_ERR_*），stderr 里**有**截断行。
 *
 * ②与③是成对的：③单独存在时，"stderr 里找到那行"可能只是"抓到的是别的东西"；
 * ②把同一条抓取路径在"不该有"的一侧跑一遍。一红一绿才说明这条判据有区分力。
 *
 * ⚠️ 为什么必须抓 stderr 而不是只断言 2047：本轮的产物**就是一行日志**。
 *    只断言 2047 的话，把日志删掉用例照样绿 —— 那用例对本次改动等于零区分力。
 *
 * ⚠️ `SLOT_MAX_PAYLOAD` 是把 `RECV_BUF_SIZE` 写死了（那个宏是文件内宏，导不出来）。
 *    这是**有意**的：哪天有人再调这个常量，这条用例会红，而红正是要的 ——
 *    调它的人必须回来答一句"调用方现在最大能发多少"。
 *    📌 2026-09-25 这次回退（1280 → 2048）就是被这句话挡下来的：答案不是 KCP 的 1200，
 *    是 **1432**（音频 FEC）。答不出这个数就不该动那个常量。
 */
#include "nat_traverse.h"
/* 2026-09-30 P1.5：本用例用到的部分符号（裸 ICE 原语 / 信令内部件）已从公开头
 * 移入 nt_api_internal.h。**必须显式包含** —— 漏了它 MSVC 会按"隐式 int 声明"
 * 放行（C4013），指针返回值被截成 int，症状是段错误而不是编译错误。 */
#include "nt_api_internal.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifdef _WIN32
#include <io.h>
#define dup    _dup
#define dup2   _dup2
#define close  _close
#define fileno _fileno
#else
#include <unistd.h>
#endif

/* ── 常量 ── */

/* = ice_agent.c 的 RECV_BUF_SIZE(2048) - 1。见文件头 ⚠️。 */
#define SLOT_MAX_PAYLOAD    2047

/* 必须 > SLOT_MAX_PAYLOAD，且 < libjuice 自己的读缓冲 4096
 * （third_party/libjuice/src/conn_thread.c BUFFER_SIZE）——
 * 超过 4096 就成了"网卡层面截断"，测的就不是这句话了。 */
#define OVERSIZE_PAYLOAD    3000

#define SMALL_PAYLOAD         64

#define CONNECT_TIMEOUT_MS 15000
#define RECV_TIMEOUT_MS     5000

/* 与完整报文一起出现的应答行；判"有没有出现"只认这一串。 */
#define TRUNC_MARK "ICE recv slot too small"

/* ── 抓 stderr ── */

static int g_saved_stderr = -1;

/* 把 stderr 接到 path（不还原 stdout：判读信息都走 stdout，仍然可见）。 */
static int capture_begin(const char *path) {
    fflush(stderr);
    g_saved_stderr = dup(fileno(stderr));
    if (g_saved_stderr < 0) return -1;
    if (!freopen(path, "w", stderr)) return -1;
    return 0;
}

/* 1 = 找到，0 = 没找到，-1 = 读取失败。**不许把 -1 当 0 用**：
 * 抓取本身坏掉时，"没找到"会假绿，所以两个用例都要求拿到确切的 0 或 1。 */
static int capture_contains(const char *path, const char *needle) {
    char buf[65536];
    fflush(stderr);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return strstr(buf, needle) != NULL ? 1 : 0;
}

static void capture_end(void) {
    fflush(stderr);
    if (g_saved_stderr >= 0) {
        dup2(g_saved_stderr, fileno(stderr));
        close(g_saved_stderr);
        g_saved_stderr = -1;
    }
}

/* ── 夹具：一对真的回环 ICE 连接（只用公开 API） ──
 *
 * 与 tools/nat_test/integration_test.c 的 run_loopback() 同形。回环上双方都只有 host
 * 候选，不需要 STUN/TURN，也不需要信令 —— SDP 在本进程里直接传。
 * 返回 0 成功；失败时已往 stdout 打印卡在哪一步。 */
static int g_fails;

static int make_pair(nt_connection_t **out_a, nt_connection_t **out_b) {
    nt_connection_t *a = NULL, *b = NULL;
    char sdp[4096];
    int why = 0;

    do {
        a = nt_create_connection();
        if (!a) { why = __LINE__; break; }
        if (nt_gather_connection_candidates(a) != NT_OK) { why = __LINE__; break; }
        if (nt_wait_gathering_done(a, 5000) != NT_OK) { why = __LINE__; break; }
        if (nt_get_local_description(a, sdp, sizeof(sdp)) != NT_OK) { why = __LINE__; break; }

        b = nt_connect_no_gather();
        if (!b) { why = __LINE__; break; }
        if (nt_set_remote_description(b, sdp) != NT_OK) { why = __LINE__; break; }
        if (nt_gather_connection_candidates(b) != NT_OK) { why = __LINE__; break; }
        if (nt_wait_gathering_done(b, 5000) != NT_OK) { why = __LINE__; break; }
        if (nt_get_local_description(b, sdp, sizeof(sdp)) != NT_OK) { why = __LINE__; break; }
        if (nt_set_remote_description(a, sdp) != NT_OK) { why = __LINE__; break; }

        nt_set_remote_gathering_done(a);
        nt_set_remote_gathering_done(b);

        if (nt_wait_connected(a, CONNECT_TIMEOUT_MS) != NT_OK) { why = __LINE__; break; }
        if (nt_wait_connected(b, CONNECT_TIMEOUT_MS) != NT_OK) { why = __LINE__; break; }
    } while (0);

    if (why) {
        printf("    ✗ 回环对没搭起来（卡在第 %d 行对应的那一步）\n", why);
        if (a) nt_disconnect(a);
        if (b) nt_disconnect(b);
        return -1;
    }
    *out_a = a;
    *out_b = b;
    return 0;
}

/* ── 用例 ①：夹具自检 ── */
static int case_pair_selfcheck(void) {
    printf("  ① 夹具自检：回环 ICE 对建得起来\n");
    nt_connection_t *a = NULL, *b = NULL;
    int fails = 0;

    if (make_pair(&a, &b) != 0) {
        fails++;
    } else {
        printf("    ✓ 双方 nt_wait_connected 都成功\n");
    }

    if (a) nt_disconnect(a);
    if (b) nt_disconnect(b);
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ── 用例 ②：对照 —— 小报文原样往返，且没有截断行 ── */
static int case_small_roundtrip(void) {
    printf("  ② 对照：%d B 原样往返，stderr 里不该有截断行\n", SMALL_PAYLOAD);
    const char *cap = "recv_trunc_stderr_small.txt";
    nt_connection_t *a = NULL, *b = NULL;
    char payload[SMALL_PAYLOAD];
    char rx[4096];
    int fails = 0;

    memset(payload, 'A', sizeof(payload));

    if (make_pair(&a, &b) != 0) { fails++; goto done; }

    if (capture_begin(cap) != 0) {
        printf("    ✗ 抓不到 stderr（夹具问题，不是被测缺陷）\n");
        fails++; goto done;
    }

    /* P1.5 移植：nt_send 的返回值在 2026-09-29 P1 改成"只表错误"，
     * 字节数走 out 参。这里保留原判据的语义（发了多少字节）。 */
    uint32_t sent_len = 0;
    int sent_rc = nt_send(a, payload, sizeof(payload), &sent_len);
    int sent = (sent_rc == NT_OK) ? (int)sent_len : sent_rc;
    int got  = nt_recv(b, rx, sizeof(rx), RECV_TIMEOUT_MS);

    capture_end();

    if (sent != SMALL_PAYLOAD) {
        printf("    ✗ nt_send 返回 %d（rc=%d, len=%u），期望 %d\n",
               sent, sent_rc, sent_len, SMALL_PAYLOAD);
        fails++;
    }
    if (got != SMALL_PAYLOAD) {
        printf("    ✗ nt_recv 返回 %d，期望 %d\n", got, SMALL_PAYLOAD);
        fails++;
    } else if (memcmp(rx, payload, SMALL_PAYLOAD) != 0) {
        printf("    ✗ 收到的内容和发出去的不一样\n");
        fails++;
    }

    int has = capture_contains(cap, TRUNC_MARK);
    if (has != 0) {
        printf("    ✗ 抓取结果 %d —— 期望 0（没有截断行）。"
               "-1 表示抓取本身坏了，此时本用例不成立，不能当通过。\n", has);
        fails++;
    }

done:
    capture_end();
    if (a) nt_disconnect(a);
    if (b) nt_disconnect(b);
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ── 用例 ③：主判据 —— 超长报文被静默截断，且有日志 ── */
static int case_oversize_truncation(void) {
    printf("  ③ 主判据：发 %d B ⇒ 对端拿到 %d B，且 stderr 里出现截断行\n",
           OVERSIZE_PAYLOAD, SLOT_MAX_PAYLOAD);
    const char *cap = "recv_trunc_stderr_oversize.txt";
    nt_connection_t *a = NULL, *b = NULL;
    char payload[OVERSIZE_PAYLOAD];
    char rx[4096];
    int fails = 0;

    /* 尾部填一个可辨认的图案：证明"砍掉的是尾部、留下的是头部"，
     * 而不是"复制错了位置"这种另一种 bug。 */
    memset(payload, 'B', SLOT_MAX_PAYLOAD);
    memset(payload + SLOT_MAX_PAYLOAD, 'C', OVERSIZE_PAYLOAD - SLOT_MAX_PAYLOAD);

    if (make_pair(&a, &b) != 0) { fails++; goto done; }

    if (capture_begin(cap) != 0) {
        printf("    ✗ 抓不到 stderr（夹具问题，不是被测缺陷）\n");
        fails++; goto done;
    }

    /* P1.5 移植：同用例 ① 的说明。 */
    uint32_t sent_len = 0;
    int sent_rc = nt_send(a, payload, sizeof(payload), &sent_len);
    int sent = (sent_rc == NT_OK) ? (int)sent_len : sent_rc;
    int got  = nt_recv(b, rx, sizeof(rx), RECV_TIMEOUT_MS);

    capture_end();

    /* ① 库**接受**了这条超宽报文 —— 没有在入口拒掉，也没有返回错误。 */
    if (sent != OVERSIZE_PAYLOAD) {
        printf("    ✗ nt_send 返回 %d（rc=%d, len=%u），期望 %d（本用例的前提是「发得出去」）\n",
               sent, sent_rc, sent_len, OVERSIZE_PAYLOAD);
        fails++;
    }

    /* ② 对端拿到的是砍短的，而且**是个正数**（不是 NT_ERR_*）——
     *    这一条就是"调用方分辨不出"的可执行形式。 */
    if (got != SLOT_MAX_PAYLOAD) {
        printf("    ✗ nt_recv 返回 %d，期望 %d\n", got, SLOT_MAX_PAYLOAD);
        fails++;
    } else {
        printf("    ✓ nt_recv 返回 %d（NT_OK 侧的普通正数，无法与被截断区分）\n", got);
        if ((size_t)got > 0 && memcmp(rx, payload, (size_t)got) != 0) {
            printf("    ✗ 留下的不是报文头部\n");
            fails++;
        }
    }

    /* ③ 日志。判 1 而不是"非 0"：-1（抓取坏了）不能算过。 */
    int has = capture_contains(cap, TRUNC_MARK);
    if (has != 1) {
        printf("    ✗ 抓取结果 %d —— 期望 1（出现截断行：\"%s\"）\n", has, TRUNC_MARK);
        fails++;
    } else {
        printf("    ✓ stderr 里出现 \"%s\"\n", TRUNC_MARK);
    }

done:
    capture_end();
    if (a) nt_disconnect(a);
    if (b) nt_disconnect(b);
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

int main(void) {
    printf("test_recv_truncation: 接收槽位截断（T-13 收尾）\n");

    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (nt_init(&cfg) != NT_OK) {
        fprintf(stderr, "nt_init failed\n");
        return 1;
    }

    g_fails += case_pair_selfcheck();
    g_fails += case_small_roundtrip();
    g_fails += case_oversize_truncation();

    nt_cleanup();

    printf("\n%s（累计 %d 条断言失败）\n", g_fails ? "RESULT: FAIL" : "RESULT: PASS", g_fails);
    return g_fails ? 1 : 0;
}
