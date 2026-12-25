/*
 * test_candidates_no_ipv4.c - 对端没有可用 IPv4 时，候选块不能被整块吞掉（T-19，K1/H1）
 *
 * 被测的事实（`nat_traverse/src/signaling_client.c` 的 `parse_message_candidates`）：
 *
 *     那里原本是 `if (strstr(src, "\"ipv4_local\""))` —— **一个键的有无**
 *     决定了**整块 8 个字段**解不解析。于是「对端没有被认可的 IPv4」这一个
 *     事实，会把 has_ipv6 / ipv6_global / ipv4_mapped / relay_addr 一起吞掉
 *     ⇒ 候选读成空 ⇒ `channel.c` 的 `is_candidates_empty()` 判成
 *     `session_resume` ⇒ **首次连接直接失败**（Android 上 `channel_is_reuse=0`，
 *     重试条件进不去，见 simplejni.c 的 attempt==0 分支）。
 *
 * 触发形状不是假想的：`candidate.c:31-35` 只收**非 loopback、非 link-local**
 * 的 IPv4，而 Go 侧 `IPv4Local` 带 `json:"ipv4_local,omitempty"`（protocol.go:50）
 * ⇒ 「纯 IPv6 主机 / IPv4 只剩 169.254 的主机」在线上就长成「这个键不存在」。
 *
 * 为什么在 **signaling 层**测就够了
 * ────────────────────────────────
 * 缺陷全部落在解析这一步：键在不在 ⇒ 字段有没有被填。下游那句
 * 「候选空 ⇒ 当成 resume」是 `channel.c` 的既定语义，本条**不改它**
 * （改法选的是「让解析如实」而不是「把 message type 传下去」）。
 * 所以判据是**解析出来的结构体**，不是 channel 的行为 —— 后者要跑完整
 * SDP/ICE，会把用例变成集成测试。
 *
 * 🔴 **这条缺陷只有「整块被吞」一个形态，没有「旧值残留」那一个**
 * ────────────────────────────────────────────────────────────
 * `parse_message_candidates` 开头（`signaling_client.c:483`）**原本就有**
 * `memset(c, 0, sizeof(*c))` —— 闸门关上时是「清零后跳过」，不是「沿用旧值」。
 * 所以本用例的判据只有一条：**同一条消息里别的字段有没有被解析出来**。
 * （② 里那条 `ipv4_local` 必须为空串的断言，钉的是**那句既有的 memset**，
 *   不是本次修复；两半的归属在 ② 的输出里分开写明了。）
 *
 * 用例（①②③）
 * ───────────
 *   ① 主判据：`candidates_exchange` **不带** `ipv4_local`、带 `has_ipv6`
 *      ⇒ must parse `has_ipv6=1` + 非空的 `ipv6_global`
 *   ② 跨会话不串味 + 其余字段：先收一条**带** `ipv4_local` 的，再收一条
 *      **不带**但带 IPv6 的 ⇒ 第二条的 `ipv4_local` 为空（既有 memset 的功劳）、
 *      且 `has_ipv6` / `ipv6_global` 照常解析（本次修复的功劳）
 *   ③ 对照组：`session_resume` 仍然给出空候选
 *      ⇒ 证明「候选空 ⇒ resume」这条既有语义没被改坏
 *
 * 🔴 撤销 `signaling_client.c` 那处修复（把 `strstr` 闸装回去）⇒ ①② 变红：
 *    两处 `has_ipv6` 都会读成 0。核对记录见
 *    docs/evidence/执行轮-20260925/T-19-单元-20260925/。
 */
#include "nat_traverse.h"
/* 2026-09-30 P1.5：本用例用到的部分符号（裸 ICE 原语 / 信令内部件）已从公开头
 * 移入 nt_api_internal.h。**必须显式包含** —— 漏了它 MSVC 会按"隐式 int 声明"
 * 放行（C4013），指针返回值被截成 int，症状是段错误而不是编译错误。 */
#include "nt_api_internal.h"
#include "signaling_client.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ① 主判据用的帧：**没有** ipv4_local 键，但有 IPv6 全局地址。
 * 这正是「纯 IPv6 主机」在 coordinator 那条 omitempty 下的线上形状。 */
#define MSG_V6_ONLY \
    "{\"type\":\"candidates_exchange\",\"session_id\":\"s-v6\",\"conv_id\":305419896," \
    "\"candidates\":{\"has_ipv6\":true,\"ipv6_global\":\"[2001:db8::1]:47998\",\"has_ipv4_nat\":false}}"

/* ② 第一条：带 ipv4_local —— 让 sig->remote 里留下一个**旧值** */
#define MSG_WITH_IPV4 \
    "{\"type\":\"candidates_exchange\",\"session_id\":\"s-old\",\"conv_id\":1," \
    "\"candidates\":{\"has_ipv6\":false,\"ipv4_local\":\"192.168.1.100:47998\"}}"

/* ② 第二条：不带 ipv4_local，带 IPv6 —— 旧值必须被清掉 */
#define MSG_V6_ONLY_2 \
    "{\"type\":\"candidates_exchange\",\"session_id\":\"s-new\",\"conv_id\":2," \
    "\"candidates\":{\"has_ipv6\":true,\"ipv6_global\":\"[2001:db8::2]:47998\"}}"

/* ③ 对照组：协调器明确告知"复用既有通道，跳过候选交换" */
#define MSG_SESSION_RESUME \
    "{\"type\":\"session_resume\",\"session_id\":\"s-resume\",\"conv_id\":7}"

#define WAIT_TIMEOUT_MS 3000
#define SCRIPT_SETTLE_MS 300

static int g_fails;

static void verdict(const char *label, int ok) {
    printf("  %-58s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) g_fails++;
}

static const char *ret_name(int r) {
    switch (r) {
    case NT_OK:           return "NT_OK";
    case NT_ERR_TIMEOUT:  return "NT_ERR_TIMEOUT";
    case NT_ERR_NETWORK:  return "NT_ERR_NETWORK";
    case NT_ERR_INVALID:  return "NT_ERR_INVALID";
    default:              return "?(其它)";
    }
}

/* ── 夹具 ──
 * 只要一条 external signaling：被测的是 signaling 层的解析，不需要 channel。 */
typedef struct {
    mock_ws_t        srv;
    mock_ws_script_t sc;
    pal_thread_t     srv_th;
    nt_signaling_t  *sig;
} fixture_t;

static void fixture_die(const char *what) {
    fflush(stdout);
    fprintf(stderr, "\n[夹具故障] %s\n  这不是被测缺陷，是夹具没过。\n", what);
    exit(3);
}

static void fixture_up(fixture_t *f, const char *const *script) {
    memset(f, 0, sizeof(*f));

    if (mock_ws_listen(&f->srv) != 0) fixture_die("mock_ws_listen 失败（端口耗尽？）");

    f->sc.srv = &f->srv;
    f->sc.script = script;
    f->sc.delay_before_ms = 0;
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) fixture_die("mock_ws_run_script 失败");

    char url[64];
    mock_ws_url(&f->srv, url, sizeof(url));

    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL");

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    if (nt_signaling_open(f->sig, url, "catcher", "cand-parse-test", &local) != NT_OK) {
        fixture_die("nt_signaling_open 没完成（握手？见 mock_ws_server.h 的说明）");
    }
    pal_sleep_ms(SCRIPT_SETTLE_MS);
}

static void fixture_down(fixture_t *f) {
    if (f->sig) nt_signaling_disconnect(f->sig);
    uint32_t t0 = pal_get_tick_ms();
    while (!f->sc.finished) {
        if (pal_get_tick_ms() - t0 > 10000) {
            printf("    ⏱[卡住] 夹具服务端线程 10 s 未收工，放弃等待\n");
            break;
        }
        pal_sleep_ms(20);
    }
    if (f->sc.finished) pal_thread_join(&f->srv_th);
    mock_ws_close(&f->srv);
}

/* ══════════════════════════════════════════════════════════════════════
 * ① 主判据：没有 ipv4_local 键时，同一条消息里的 IPv6 必须照样解析出来
 * ══════════════════════════════════════════════════════════════════════ */
static int case_no_ipv4_key(void) {
    printf("\n① candidates_exchange 不带 ipv4_local（纯 IPv6 对端）⇒ 其余字段仍要解析\n");

    static const char *const script[] = { MSG_V6_ONLY, NULL };
    fixture_t f;
    fixture_up(&f, script);

    nt_candidates_t remote;
    memset(&remote, 0xAB, sizeof(remote));   /* 故意填垃圾，看它会不会被如实覆盖 */
    const char *sid = NULL;

    int ret = nt_signaling_wait_candidates(f.sig, &remote, &sid, WAIT_TIMEOUT_MS, 0);
    printf("    nt_signaling_wait_candidates → %s（session=%s）\n",
           ret_name(ret), sid ? sid : "(null)");
    printf("    has_ipv6=%d  ipv6_global=\"%s\"  ipv4_local=\"%s\"\n",
           remote.has_ipv6, remote.ipv6_global, remote.ipv4_local);

    int ok = (ret == NT_OK)
          && remote.has_ipv6 == 1
          && remote.ipv6_global[0] != '\0';

    if (!ok && ret == NT_OK) {
        printf("    ── 失败归因 ──\n");
        printf("    整块候选被吞了：parse_message_candidates 开头那道\n");
        printf("    `if (strstr(src, \"\\\"ipv4_local\\\"\"))` 闸住了后面 7 个字段。\n");
        printf("    Go 侧 IPv4Local 带 omitempty（protocol.go:50）⇒ 对端没有可用 IPv4 时\n");
        printf("    这个键整个消失，于是 IPv6 也一起读成 0。\n");
    }
    verdict("① 不带 ipv4_local 时 has_ipv6 / ipv6_global 照样解析", ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ② 跨会话不串味 + 其余字段：第二次不带 ipv4_local，但 IPv6 照样要出来
 *
 * 🔴 两半的归属不同，输出里分开写：
 *    · `ipv4_local` 为空串 —— 靠 **既有的** memset（:483）。撤销它会变红，
 *      但那不是 T-19 的修复点，本用例只是顺带把它钉住。
 *    · `has_ipv6 == 1` —— 靠 **本次** 去掉 `strstr` 闸。撤销修复 ⇒ 这一半红。
 * ══════════════════════════════════════════════════════════════════════ */
static int case_second_message(void) {
    printf("\n② 先收一条带 ipv4_local 的、再收一条不带的 ⇒ 后者要出 IPv6、且不串上次的 IPv4\n");

    static const char *const script[] = { MSG_WITH_IPV4, MSG_V6_ONLY_2, NULL };
    fixture_t f;
    fixture_up(&f, script);

    nt_candidates_t first, second;
    const char *sid = NULL;

    int r1 = nt_signaling_wait_candidates(f.sig, &first, &sid, WAIT_TIMEOUT_MS, 0);
    printf("    第一次（带 ipv4_local） → %s：ipv4_local=\"%s\"\n",
           ret_name(r1), first.ipv4_local);

    int r2 = nt_signaling_wait_candidates(f.sig, &second, &sid, WAIT_TIMEOUT_MS, 0);
    printf("    第二次（不带）           → %s：ipv4_local=\"%s\"  has_ipv6=%d\n",
           ret_name(r2), second.ipv4_local, second.has_ipv6);

    /* 两条同时判：
     *   - 第一次真的收到了旧值（否则本用例没测到东西）
     *   - 第二次它被清掉了（这正是 memset 那一半的作用） */
    int ok = (r1 == NT_OK) && first.ipv4_local[0] != '\0'
          && (r2 == NT_OK)
          && second.ipv4_local[0] == '\0'
          && second.has_ipv6 == 1;

    if (!ok && r1 == NT_OK && r2 == NT_OK) {
        printf("    ── 失败归因（看是哪一半红的）──\n");
        if (second.ipv4_local[0] != '\0') {
            printf("    [旧值那一半] 上一会话的 ipv4_local 留下来了 —— 去查 :483 那句\n");
            printf("                 `memset(c, 0, sizeof(*c))` 还在不在。\n");
            printf("                 （这一半与 T-19 的修复无关，是既有行为。）\n");
        }
        if (second.has_ipv6 == 0) {
            printf("    [T-19 那一半] 整块候选又被 strstr 那道闸吞掉了（同 ① 的归因）。\n");
        }
    }
    verdict("② 第二次不带 ipv4_local ⇒ IPv6 照常解析、且不串上次的 IPv4", ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ③ 对照组：session_resume 仍然给出空候选（既有语义没被改坏）
 * ══════════════════════════════════════════════════════════════════════ */
static int case_session_resume_still_empty(void) {
    printf("\n③ 对照组：session_resume ⇒ 候选仍为空（channel 那边仍会认成 reuse）\n");

    static const char *const script[] = { MSG_SESSION_RESUME, NULL };
    fixture_t f;
    fixture_up(&f, script);

    nt_candidates_t remote;
    const char *sid = NULL;

    int ret = nt_signaling_wait_candidates(f.sig, &remote, &sid, WAIT_TIMEOUT_MS, 0);
    printf("    nt_signaling_wait_candidates → %s（session=%s）\n",
           ret_name(ret), sid ? sid : "(null)");
    printf("    has_ipv6=%d  has_ipv4_nat=%d  has_relay=%d  ipv4_local=\"%s\"\n",
           remote.has_ipv6, remote.has_ipv4_nat, remote.has_relay, remote.ipv4_local);

    /* 与 channel.c 的 is_candidates_empty() 同一条判据 */
    int empty = !remote.has_ipv6 && !remote.has_ipv4_nat && !remote.has_relay
             && remote.ipv4_local[0] == '\0';
    int ok = (ret == NT_OK) && empty;

    if (!ok && ret == NT_OK) {
        printf("    ── 失败归因 ──\n");
        printf("    resume 这条路被改坏了：它本应 memset 后返回零值候选，\n");
        printf("    让 channel.c 的 is_candidates_empty() 认出来并跳过 ICE。\n");
    }
    verdict("③ session_resume 仍给出空候选（复用通道的判据没坏）", ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== 对端没有可用 IPv4 时的候选解析（T-19 / K1-H1）===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    case_no_ipv4_key();
    case_second_message();
    case_session_resume_still_empty();

    printf("\n=== 判读 ===\n");
    if (g_fails == 0) {
        printf("  全绿：不带 ipv4_local 的候选块照样解析、跨会话不串味、resume 语义不变。\n");
        printf("  撤销 signaling_client.c 的修复（把 strstr 闸装回去）⇒ ①② 变红。\n");
    } else {
        printf("  **红 %d 条** —— 见上面逐条输出。\n", g_fails);
    }

    pal_cleanup();
    return g_fails;
}
