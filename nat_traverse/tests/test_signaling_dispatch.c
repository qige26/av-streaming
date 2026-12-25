/*
 * test_signaling_dispatch - T-00：用测试证明 A1「消息被不匹配的等待者吃掉」真的存在
 *
 * 🔴 **这个二进制在 T-01 改造前预期是红的 —— 这正是 T-00 的目的。**
 *    判读见运行输出末尾的「判读」段：夹具自检必须绿，T-01 基线预期红。
 *
 * 背景（《nat_traverse 稳定性审查报告》A1 / A2）：
 *   库当前的读取模型是「谁调用谁读 socket」，而「按类型分发」被实现成了
 *   **读到了不匹配就丢掉**（`signaling_client.c` 的 `wait_candidates` 与 `recv_message_of_type`
 *   各写一遍，共 12 个阻塞 API）。于是：
 *     - 两个等待者共用一个 WebSocket 时，**A 要的消息会被 B 读走并 free 掉**；
 *     - 等待者看到的只是"超时"，与真的超时**无法区分**（报告里的约束 C4）。
 *
 * 本文件用**最小的 mock**（`mock_ws_server.c`）把这条机制钉死：
 *   ① 夹具自检        —— 证明夹具本身可信（任何时候都必须绿）
 *   ② 跨等待者吃消息  —— 确定性复现，不依赖线程调度
 *   ③ peer_disconnected 被吞 —— `check_push_event` 只覆盖了 12 个里的一部分
 *      （🔴 2026-09-25：已由 **push 事件补齐**修掉 ⇒ ③b/③c/③d/③e 现在预期**绿**，
 *        ③a 仍是它们的正对照。改之前它们把 push 事件报成 NT_ERR_TIMEOUT。）
 *   ④ 超时 ≠ 断开     —— 🔴 **写本用例时新发现的缺陷，审查报告没有这一条**，见 case_timeout_not_disconnect
 *   ⑤ 双线程同读一个 socket —— 把 A1 的并发那一半量出来（竞态；**默认不跑**，加参数 `concurrent`）
 *
 * **日常门禁只跑 ①②③④**：它们是确定性的，几秒内结束（报告 §2.3 要求"稳定失败，不是偶发"）。
 * ⑤ 是竞态型，改造前 10 轮 ≈ 50 秒且偶尔卡住 —— 证据与未结项见文件末尾。
 *
 * ⚠️ 本文件**不修改任何库代码** —— T-00 只负责证明。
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

/* ── 服务端要推的报文（线格式与协调器一致） ── */

/* ⚠️ 必须是宏，不能是 `static const char *const` 变量：MSVC 的 C 前端（C2099）不接受
 *    非字符串字面量做数组初始值，而下面这些帧序列都要当静态数组的初值用。 */
/* 走 wait_candidates 的那一条。candidates 里带 ipv4_local，便于改造后断言真解析出了内容。 */
#define MSG_SESSION_ASSIGNED                                                    \
    "{\"type\":\"session_assigned\","                                           \
     "\"session_id\":\"sess-T00\","                                             \
     "\"conv_id\":305419896,"                                                   \
     "\"candidates\":{"                                                         \
       "\"has_ipv6\":false,"                                                    \
       "\"ipv6_global\":\"\","                                                  \
       "\"ipv4_local\":\"192.0.2.9:47998\","                                    \
       "\"has_ipv4_nat\":true,"                                                 \
       "\"ipv4_mapped\":\"198.51.100.4:51234\","                                \
       "\"nat_type\":\"cone\","                                                 \
       "\"has_relay\":false,"                                                   \
       "\"relay_addr\":\"\""                                                    \
     "}}"

/* 走 list_machines 的那一条。 */
#define MSG_MACHINE_LIST                                                        \
    "{\"type\":\"machine_list\",\"machines\":["                                 \
      "{\"machine_id\":\"m-T00\",\"display_name\":\"T00\","                     \
        "\"status\":\"idle\",\"occupied\":false}"                               \
    "]}"

#define MSG_PEER_DISCONNECTED                                                   \
    "{\"type\":\"peer_disconnected\",\"reason\":\"T00-baseline\"}"

/* ── 夹具 ── */

typedef struct {
    mock_ws_t        srv;
    mock_ws_script_t sc;
    pal_thread_t     srv_th;
    nt_signaling_t  *sig;
} fixture_t;

/* 🔴 夹具起不来 ⇒ **立刻结束进程**，不返回。
 *
 * 理由：此刻服务端线程多半正阻塞在 accept()/recv 上，而"关掉监听套接字来唤醒 accept"
 * 并不跨平台可靠 —— 与其写一段可能挂死的清场代码，不如让夹具故障响亮且立刻地结束。
 * 而且夹具故障会让**所有**用例的结论不可信，本该一眼看出来，不该混进用例的 FAIL 里。 */
static void fixture_die(const char *what, const char *detail) {
    fflush(stdout);
    fprintf(stderr, "\n[夹具故障] %s%s\n  这不是被测缺陷，是夹具没过。\n", what, detail);
    exit(3);
}

/* 起夹具：监听 → 起服务端线程 → 客户端 open（open 内部要等 register_ack，由线程回）。 */
static void fixture_up(fixture_t *f, const char *const *script, uint32_t delay_ms) {
    memset(f, 0, sizeof(*f));

    if (mock_ws_listen(&f->srv) != 0) {
        fixture_die("mock_ws_listen 失败（端口耗尽？）", "");
    }

    f->sc.srv = &f->srv;
    f->sc.script = script;
    f->sc.delay_before_ms = delay_ms;
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) {
        fixture_die("mock_ws_run_script 失败（pal_thread_create？）", "");
    }

    char url[64];
    mock_ws_url(&f->srv, url, sizeof(url));

    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL", "");

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    int ret = nt_signaling_open(f->sig, url, "catcher", "T00-test", &local);
    if (ret != NT_OK) {
        char buf[512];
        snprintf(buf, sizeof(buf),
            "\n  nt_signaling_open(%s) → %d：WebSocket 握手没能完成。\n"
            "  最可能的原因：ws_client.c 的 do_handshake 改成强制校验\n"
            "  Sec-WebSocket-Accept 了（夹具刻意不发那个响应头，见 mock_ws_server.h）\n"
            "  —— 给它补上即可。", url, ret);
        fixture_die("握手未完成。", buf);
    }
}

/* 带预算的 join。
 *
 * 🔴 **为什么必须有**：`pal_thread_join` **没有超时参数**（Windows 侧就是
 *    `WaitForSingleObject(INFINITE)`，`pal_win.c:433-439`）。而被测缺陷**真的能把读线程卡住** ——
 *    帧失步之后 `recv_exact` 会一层层叠加它自己的硬编码超时（A10/A11）。
 *    没有预算的话，一次卡死会让整个用例**无声地挂到天荒地老**，而这恰恰是最该被看见的结果。
 *    ⇒ 超预算 = 被测缺陷的**证据**，报出来并终止（退出码 4），不静默等待。 */
static void join_bounded(const char *who, volatile int *done, volatile int *entered,
                         volatile int *left, pal_thread_t *t,
                         int created, uint32_t budget_ms) {
    if (!created) return;
    uint32_t t0 = pal_get_tick_ms();
    while (!*done) {
        if (pal_get_tick_ms() - t0 > budget_ms) {
            uint32_t waited = pal_get_tick_ms() - t0;
            printf("\n  ⏱[卡住] %s 超过 %u ms 未返回 —— 判定失败并终止。\n"
                   "     entered=%d left=%d ⇒ %s\n"
                   "  卡点位置见上一行；而 pal_thread_join 没有超时参数（与 T-09 同一片地方），\n"
                   "  没有预算的话整个用例会**无声挂死**。这是**被测缺陷**，不是夹具问题。\n",
                   who, waited, entered ? *entered : -1, left ? *left : -1,
                   (entered && *entered && !(left && *left))
                       ? "线程卡在**库调用内部**"
                       : "线程卡在库调用**之外**");
            fflush(stdout);
            exit(4);
        }
        pal_sleep_ms(20);
    }
    pal_thread_join(t);
}

/* join 服务端线程的预算：正常一轮是毫秒级，给足余量只为区分"慢"与"卡死"。 */
#define SRV_JOIN_BUDGET_MS 30000

static void fixture_down(fixture_t *f) {
    /* 先断客户端 ⇒ 服务端线程的 drain 循环读到关帧退出 ⇒ 再 join，顺序不能反。 */
    if (f->sig) nt_signaling_disconnect(f->sig);
    join_bounded("夹具服务端线程", &f->sc.finished, NULL, NULL, &f->srv_th, 1, SRV_JOIN_BUDGET_MS);
    mock_ws_close(&f->srv);
}

/* ── 判读用的小工具 ── */

static const char *ret_name(int r) {
    switch (r) {
    case NT_OK:                   return "NT_OK";
    case NT_ERR_INVALID:          return "NT_ERR_INVALID";
    case NT_ERR_NETWORK:          return "NT_ERR_NETWORK";
    case NT_ERR_TIMEOUT:          return "NT_ERR_TIMEOUT";
    case NT_ERR_PEER_DISCONNECTED:return "NT_ERR_PEER_DISCONNECTED";
    case NT_ERR_SDP_TIMEOUT:      return "NT_ERR_SDP_TIMEOUT";
    default:                      return "?(其它)";
    }
}

static void verdict(const char *label, int ok) {
    printf("  %-52s %s\n", label, ok ? "[PASS]" : "[FAIL]");
}

/* ══════════════════════════════════════════════════════════════════════
 * ① 夹具自检 —— 一条消息、类型匹配。任何时候都必须绿。
 *    它绿了才说明"上面的失败是库的行为，不是我夹具的毛病"。
 * ══════════════════════════════════════════════════════════════════════ */
static int case_control(void) {
    printf("\n① 夹具自检：单一消息、类型匹配 ⇒ 应正常取到（任何时候都必须绿）\n");

    static const char *const script[] = { MSG_SESSION_ASSIGNED, NULL };
    fixture_t f;
    fixture_up(&f, script, 0);

    nt_candidates_t remote;
    const char *sess = NULL;
    memset(&remote, 0, sizeof(remote));
    int ret = nt_signaling_wait_candidates(f.sig, &remote, &sess, 3000, 0);

    int ok = (ret == NT_OK) && strcmp(remote.ipv4_local, "192.0.2.9:47998") == 0;
    printf("    wait_candidates → %s, ipv4_local=\"%s\"\n", ret_name(ret), remote.ipv4_local);
    verdict("① 夹具自检（消息取到且解析正确）", ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ② T-01 基线 A：跨等待者吃消息（确定性，改造前必须红）
 *
 *    服务端按 session_assigned → machine_list 的顺序推两帧。
 *    客户端先调 list_machines（在等 machine_list），再调 wait_candidates（在等 session_assigned）。
 *
 *    改造前：list_machines 读到 session_assigned —— 不匹配，free 掉 —— 再读到 machine_list，成功。
 *            wait_candidates 此时已无消息可读，只能等满超时。
 *    改造后：session_assigned 进队列、不被丢，两个调用各拿各的。
 * ══════════════════════════════════════════════════════════════════════ */
static int case_steal(void) {
    printf("\n② T-01 基线 A：list_machines 吃掉 session_assigned（确定性，改造前预期红）\n");

    static const char *const script[] = { MSG_SESSION_ASSIGNED, MSG_MACHINE_LIST, NULL };
    fixture_t f;
    fixture_up(&f, script, 0);

    nt_machine_entry_t entries[8];
    memset(entries, 0, sizeof(entries));
    int n = nt_signaling_list_machines(f.sig, entries, 8, 3000);

    nt_candidates_t remote;
    const char *sess = NULL;
    memset(&remote, 0, sizeof(remote));
    int ret = nt_signaling_wait_candidates(f.sig, &remote, &sess, 2000, 0);

    printf("    服务端推了 %d 帧：session_assigned, machine_list\n", f.sc.script_sent);
    printf("    list_machines    → %d 台（入参上限 8）\n", n);
    printf("    wait_candidates  → %s\n", ret_name(ret));

    int ok = (n == 1) && (ret == NT_OK);
    if (!ok) {
        printf("    ── 失败归因 ──\n");
        if (n == 1 && ret == NT_ERR_TIMEOUT) {
            printf("    list_machines 要的是 machine_list，却成功返回 ⇒ 它必然连**第 1 帧**\n");
            printf("    session_assigned 也读走了；两者的消费者不是同一个函数 ⇒ 那一帧在\n");
            printf("    recv_message_of_type 的 `free(response); continue;` 里被销毁。\n");
            printf("    随后 wait_candidates 无消息可读 ⇒ 只能报 NT_ERR_TIMEOUT。\n");
            printf("    ⇒ session_assigned 被 list_machines 吃掉了（这就是 A1）。\n");
        } else {
            printf("    实得与预期不符（list_machines=%d 期望 1；wait_candidates=%s 期望 NT_OK）。\n",
                   n, ret_name(ret));
        }
    }
    verdict("② 跨等待者吃消息（两帧应各归其主）", ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ③ T-01 基线 B：peer_disconnected 被吞（确定性，改造前必须红）
 *
 *    `check_push_event` 只在 12 个阻塞 API 里的 5 个里被调用。同一台服务端、
 *    同一条 peer_disconnected，换一个等待者就得到两种结果：
 *      - recv_sdp        （有 check_push_event）⇒ 立刻 NT_ERR_PEER_DISCONNECTED  ← 正对照
 *      - exchange_sdp    （没有）              ⇒ 丢掉，等满超时                 ← 缺陷
 *    正对照是这条用例的关键：它证明"消息送到了、能被识别"，差别只在函数自己查不查。
 * ══════════════════════════════════════════════════════════════════════ */
/* which: 0=exchange_sdp 1=recv_sdp(正对照) 2=list_machines 3=recv_sdp_ch 4=recv_mode
 *
 * 🔴 2026-09-25（push 事件补齐）：本函数原来只有 0/1 两种。补齐覆盖后，缺
 *    `check_push_event` 的一共是 6 个函数 —— 其中 3 个是等待循环、3 个是单次读
 *    或特殊路径；而 `recv_message_of_type` 又被 4 个上层等待共用。
 *    ⇒ 新增 2/3/4 三档，把"缺的那几个"也钉住：
 *      2 → recv_message_of_type（list_machines 是它的上层之一）
 *      3 → recv_sdp_ch_locked（跨网音频通道的 SDP）
 *      4 → recv_mode_locked（9 个等待里**唯一不循环**的那个）
 */
static int case_push_event(const char *label, int which) {
    static const char *const script[] = { MSG_PEER_DISCONNECTED, NULL };
    fixture_t f;
    fixture_up(&f, script, 0);

    char peer_sdp[2048];
    nt_machine_entry_t entries[8];
    memset(peer_sdp, 0, sizeof(peer_sdp));
    memset(entries, 0, sizeof(entries));

    int ret;
    switch (which) {
    case 1:
        ret = nt_signaling_recv_sdp(f.sig, peer_sdp, sizeof(peer_sdp), 700);
        break;
    case 2:
        ret = nt_signaling_list_machines(f.sig, entries, 8, 700);
        break;
    default:
        ret = nt_signaling_recv_sdp_ch(f.sig, peer_sdp, sizeof(peer_sdp), "audio", 700);
        break;
    }
    /* which: 1=recv_sdp（正对照）2=list_machines 3=recv_sdp_ch(audio)
     * 📌 2026-09-30 P1.5：原来的 0（exchange_sdp）与 4（recv_mode，当时是
     * "唯一不循环的等待"）两档**随函数一起删除** —— 那 8 个信令函数属于端口预测
     * 特性，且在被删前就零调用方。它们的 check_push_event 覆盖不再有意义：
     * 删掉的代码里不会有推送事件丢失。**失去的覆盖**：再无一条用例钉住
     * "非循环等待路径"，因为剩下的等待全是循环式的。 */
    static const char *const names[] = { "", "recv_sdp", "list_machines",
                                         "recv_sdp_ch(audio)" };
    int ok = (ret == NT_ERR_PEER_DISCONNECTED);
    printf("    %-20s → %s\n", names[which], ret_name(ret));
    if (!ok && which != 1) {
        printf("    服务端只推了 peer_disconnected（广播语义，与等待者的类型无关）。\n");
        printf("    这个函数的等待循环里**没有** check_push_event ⇒ 这帧被当"
               "\"不认识的类型\"\n    free 掉了，函数根本没认出它是推送事件。\n");
        printf("    📌 T-20 已修（8 处分支对调）⇒ 这里若出现 NT_ERR_NETWORK，\n"
               "       不再是「超时被当成断开」（见 ④）盖住了返回码，而是真的收到了关闭帧。\n");
    }
    verdict(label, ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ④ T-01 基线 D：超时 ≠ 断开（确定性）
 *
 *    🔴 2026-09-24 就地更正：**本条已由 T-20 修复**（8 处分支对调 + 改正
 *    `wait_candidates` 那段与代码相反的注释），现在**预期绿**。缺陷期的描述
 *    保留在下面（勿删）—— T-01 重写这 9 个等待循环时仍必须保证它继续绿。
 *
 *    【缺陷期行为（T-20 之前）】`WS_RECV_CLOSED == 0`、`WS_RECV_ERROR == -1`，
 *    而 9 个阻塞循环里**有 8 个**把 `rlen == WS_RECV_CLOSED || !response` 写在
 *    `rlen < 0` **前面**。`ws_recv_text` 在超时/出错时返回 -1 且把 `*out_text`
 *    置 NULL（函数入口处就置）⇒ `!response` 恒真 ⇒ 先命中"已断开"那一支：
 *      `sig->connected = 0; return NT_ERR_NETWORK;`
 *    于是 `rlen < 0` 那支是**死代码**，而"超时"被上报成"断开"、还把连接状态打掉。
 *
 *    🔴 这正是 Bug 27 那一类（"超时 ≠ 断开"）—— `nt_signaling_wait_candidates` 的
 *    注释**自称**那 8 个函数"都返回 NT_ERR_TIMEOUT 且不置 connected=0"，而事实
 *    **只有它自己**做到了。注释与代码不一致，且这句话正好是 §6.4 说的
 *    "grep 新结论的名字找不到"的残留描述 —— T-20 已把它改对。
 *
 *    后果不止是返回码难看：catcher 主线程 `list_machines(10s)` 一旦超时就会把
 *    整条信令连接标记为断开，下一次调用会去走重连。
 *
 *    📌 **2026-10-29（SB-02）就地订正一句**：上面"`ws_recv_text` 在超时/出错时
 *    返回 -1"说的是缺陷期的事实，**现在只对了一半** —— 超时改成了单独的
 *    `WS_RECV_TIMEOUT`（-3），出错仍是 `WS_RECV_ERROR`（-1）。理由：合并成一个值
 *    会把"对端复位"报成"没人说话"（现场 10054 → `wait_candidates timeout`，
 *    见 `docs/串流启动优化方案.md` 的 SB-02）。本条判据不变，仍然要绿。
 * ══════════════════════════════════════════════════════════════════════ */
static int case_timeout_not_disconnect(void) {
    printf("\n④ T-01 基线 D：超时不得被当成断开（确定性；T-20 已修 ⇒ 现应绿）\n");

    static const char *const script[] = { NULL };   /* 服务端什么都不推 */
    fixture_t f;
    fixture_up(&f, script, 0);

    char peer_sdp[2048];
    memset(peer_sdp, 0, sizeof(peer_sdp));
    int ret = nt_signaling_recv_sdp(f.sig, peer_sdp, sizeof(peer_sdp), 600);
    int conn = nt_signaling_is_connected(f.sig);

    /* 📌 ST-22（2026-10-27）：recv_sdp / wait_ready 的超时从 NT_ERR_TIMEOUT
     * 改成了**单独的** NT_ERR_SDP_TIMEOUT —— catcher_start 要据此区分
     * "等对端 SDP 超时"（归还配对 + 整链重试一次）与其它超时。
     * "超时不得被当成断开"这条判据本身不变。 */
    printf("    recv_sdp      → %s（期望 NT_ERR_SDP_TIMEOUT）\n", ret_name(ret));
    printf("    is_connected  → %d（期望 1：只是没人说话，连接没断）\n", conn);

    int ok = (ret == NT_ERR_SDP_TIMEOUT) && (conn == 1);
    if (!ok) {
        printf("    ── 失败归因 ──\n");
        if (ret == NT_ERR_NETWORK && conn == 0) {
            printf("    服务端**一条消息都没推**，socket 也没关 ⇒ 唯一发生的事是读超时。\n");
            printf("    但 recv_sdp 报了 NT_ERR_NETWORK 并置 connected=0 —— 因为它先判\n");
            printf("    `rlen == WS_RECV_CLOSED || !response`，而超时时 rlen=-1、response=NULL，\n");
            printf("    `!response` 先命中 ⇒ 下面那句 `if (rlen < 0) return NT_ERR_SDP_TIMEOUT;`\n");
            printf("    永远执行不到（在 nt_signaling_recv_sdp 的等待循环里；\n");
            printf("    行号会漂，按符号找）。\n");
        } else {
            printf("    实得 ret=%s conn=%d，与预期（NT_ERR_SDP_TIMEOUT / 1）不符。\n",
                   ret_name(ret), conn);
        }
    }
    verdict("④ 超时不得被当成断开（Bug 27 同型，第 10 处）", ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ⑤ T-01 基线 E：两个线程同读一个 socket（竞态，只能给统计量）
 *
 *    两个线程分别等 session_assigned 与 machine_list，服务端在**两者都已阻塞之后**才推。
 *    改造前每一轮只有两种结局（谁先 recv 到第一帧谁说了算）：
 *      - 对的线程先到 ⇒ 两个都拿到（轮次成功）
 *      - 错的线程先到 ⇒ 另一条被 free ⇒ 该线程等满超时（轮次失败）
 *    （还会有更糟的：两个线程各读到半帧 ⇒ 都失败。那属于 A2/A11 的帧状态互踩。）
 *
 *    ⚠️ 这一段的数字**只作证据**，不做"必须红"的验收 —— 它本来就是概率性的。
 * ══════════════════════════════════════════════════════════════════════ */

#define CONC_ROUNDS     10
#define CONC_TIMEOUT_MS 800

typedef struct {
    nt_signaling_t *sig;
    int             which;        /* 0 = wait_candidates, 1 = list_machines */
    volatile int   *go;
    volatile int    done;         /* 已收工 —— 供 join_bounded() 设预算用 */
    volatile int    entered;      /* 已进入库调用（与 left 一起定位卡点在库内还是库外）*/
    volatile int    left;         /* 已从库调用返回 */
    int             ret;
    int             count;
    char            ipv4_local[64];
} conc_arg_t;

static void *conc_thread(void *p) {
    conc_arg_t *a = (conc_arg_t *)p;
    while (!*a->go) pal_sleep_ms(1);   /* 尽量让两个线程同时进入阻塞读 */

    a->entered = 1;
    if (a->which == 0) {
        nt_candidates_t r;
        const char *s = NULL;
        memset(&r, 0, sizeof(r));
        a->ret = nt_signaling_wait_candidates(a->sig, &r, &s, CONC_TIMEOUT_MS, 0);
        snprintf(a->ipv4_local, sizeof(a->ipv4_local), "%s", r.ipv4_local);
    } else {
        nt_machine_entry_t e[8];
        memset(e, 0, sizeof(e));
        a->ret = nt_signaling_list_machines(a->sig, e, 8, CONC_TIMEOUT_MS);
        a->count = a->ret;
    }
    a->left = 1;
    a->done = 1;
    return NULL;
}

/* 一轮里两个客户端线程的 join 预算。
 * 合法最坏情况 ≈ 每次等待 800ms + 一次 5000ms 的 payload 读（库硬编码）≈ 6s；
 * 给到 60s 是为了**只区分"慢"与"卡死"**，不误伤。 */
#define CONC_JOIN_BUDGET_MS 60000

static int case_concurrent(void) {
    printf("\n⑤ T-01 基线 E：两个线程同读一个 socket（%d 轮，竞态 ⇒ 只给统计量）\n", CONC_ROUNDS);

    int lost_sess = 0, lost_list = 0, rounds_bad = 0, rounds_setup_failed = 0;

    for (int i = 0; i < CONC_ROUNDS; i++) {
        static const char *const script[] = { MSG_SESSION_ASSIGNED, MSG_MACHINE_LIST, NULL };
        fixture_t f;
        /* delay=150ms：让两个线程先都阻塞在 select 上，服务端再推 —— 这才是真竞态。 */
        fixture_up(&f, script, 150);

        volatile int go = 0;
        conc_arg_t a0, a1;
        memset(&a0, 0, sizeof(a0));
        memset(&a1, 0, sizeof(a1));
        a0.sig = f.sig; a0.which = 0; a0.go = &go;
        a1.sig = f.sig; a1.which = 1; a1.go = &go;

        /* ⚠️ 两个线程要么都起得来，要么**先把已起的那个放走再收尾** ——
         * 否则它会在 `while (!*go)` 上永久自旋，而 go 是栈上的、马上失效。 */
        pal_thread_t t0, t1;
        int t0_ok = (pal_thread_create(&t0, conc_thread, &a0) == 0);
        int t1_ok = (pal_thread_create(&t1, conc_thread, &a1) == 0);

        pal_sleep_ms(30);
        go = 1;                       /* 无论如何先放行，保证已起的线程能退出 */

        join_bounded("wait_candidates 线程", &a0.done, &a0.entered, &a0.left,
                     &t0, t0_ok, CONC_JOIN_BUDGET_MS);
        join_bounded("list_machines  线程", &a1.done, &a1.entered, &a1.left,
                     &t1, t1_ok, CONC_JOIN_BUDGET_MS);

        if (!t0_ok || !t1_ok) {
            rounds_setup_failed++;
            printf("    第 %2d 轮：线程创建失败（t0=%d t1=%d）\n", i + 1, t0_ok, t1_ok);
            fixture_down(&f);
            continue;
        }

        int ok_sess = (a0.ret == NT_OK);
        int ok_list = (a1.count == 1);
        if (!ok_sess) lost_sess++;
        if (!ok_list) lost_list++;
        if (!ok_sess || !ok_list) {
            rounds_bad++;
            printf("    第 %2d 轮：wait_candidates=%s%s   list_machines=%d%s\n",
                   i + 1,
                   ret_name(a0.ret), ok_sess ? "" : " ← 丢了 session_assigned",
                   a1.count,      ok_list ? "" : " ← 丢了 machine_list");
        }

        fixture_down(&f);
    }

    printf("    ── 统计（%d 轮）──\n", CONC_ROUNDS);
    printf("    夹具起不来的轮次        : %d\n", rounds_setup_failed);
    printf("    session_assigned 未到手 : %d\n", lost_sess);
    printf("    machine_list   未到手   : %d\n", lost_list);
    printf("    至少丢一条的轮次        : %d / %d\n", rounds_bad, CONC_ROUNDS);

    if (rounds_setup_failed) {
        verdict("⑤ 并发读（轮次全部成功）", 0);
        return 1;
    }
    verdict("⑤ 并发读（每轮两个等待者都该拿到自己的那条）", rounds_bad == 0);
    return rounds_bad == 0 ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════ */

int main(int argc, char **argv) {
    /* ⑤ 默认**不跑**：它是竞态型用例，改造前每轮要烧掉库自己硬编码的 5000ms
     * payload 读超时（10 轮 ≈ 50 秒），而且偶尔会把读线程卡到分钟级
     * （见文件末尾「未结」段）。①②③④ 是确定性的，几秒内跑完 —— 那才是日常门禁。
     * 要跑 ⑤：`test_signaling_dispatch concurrent` */
    int run_concurrent = (argc > 1 && strcmp(argv[1], "concurrent") == 0);

    /* 🔴 关掉 stdout 缓冲：⑤ 可能卡住，而重定向到文件时块缓冲会让
     * "卡在哪一条"完全看不见 —— 那正是排查一次卡死时最需要的信息。 */
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== T-00：信令分发缺陷的最小复现（改造前预期红）===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败，无法起夹具\n");
        return 2;
    }

    int self_check = 0;   /* 夹具自检：任何时候都必须绿 */
    int baseline   = 0;   /* T-01 验收基线：改造前预期红 */

    /* 逐条计时：改造前每条都可能很慢（库自己的硬编码 5000ms payload 读超时，见下），
     * 而"哪一条特别慢"本身就是判读的一部分 —— 见文件末尾的说明。 */
#define RUN_CASE(slot, label, expr)                                  \
    do {                                                             \
        uint32_t _t0 = pal_get_tick_ms();                            \
        slot += (expr);                                              \
        printf("  ⏱ %-46s %u ms\n", (label), pal_get_tick_ms() - _t0); \
    } while (0)

    RUN_CASE(self_check, "① 夹具自检", case_control());
    RUN_CASE(baseline,   "② 跨等待者吃消息", case_steal());
    RUN_CASE(baseline,   "③a 正对照 recv_sdp",
             case_push_event("③a 正对照：recv_sdp（有 check_push_event）", 1));
    /* 🔴 2026-09-25 新增三档（push 事件补齐）：在上面这批之前，它们全都会
     * 把 peer_disconnected 报成 NT_ERR_TIMEOUT。③a 仍是它们的正对照。
     * 📌 2026-09-30 P1.5：原有的 ③b（exchange_sdp）与 ③e（recv_mode）两档
     *    随那两个函数一起删除，理由见 case_push_event 顶部的说明。 */
    RUN_CASE(baseline,   "③c list_machines",
             case_push_event("③c list_machines（经 recv_message_of_type）", 2));
    RUN_CASE(baseline,   "③d recv_sdp_ch(audio)",
             case_push_event("③d recv_sdp_ch(audio)", 3));
    RUN_CASE(baseline,   "④ 超时 ≠ 断开", case_timeout_not_disconnect());

    if (run_concurrent) {
        RUN_CASE(baseline, "⑤ 并发读", case_concurrent());
    } else {
        printf("\n⑤ 并发读：**本轮跳过**（要跑加参数 `concurrent`）。\n"
               "   它是竞态型用例：改造前 10 轮 ≈ 50 秒，且偶尔把读线程卡到分钟级。\n"
               "   证据与「未结」说明见文件末尾。\n");
    }

#undef RUN_CASE

    printf("\n=== 判读 ===\n");
    if (self_check == 0) {
        printf("  夹具自检  : 通过（夹具可信 ⇒ 上面那些失败是**库的行为**）\n");
    } else {
        printf("  夹具自检  : **失败** —— 上面所有结论都不可信，先修夹具\n");
    }
    if (baseline == 0) {
        printf("  T-01 基线 : 全绿 ⇒ 改造已生效（或缺陷已不在）\n");
    } else {
        printf("  T-01 基线 : **红 %d 条** —— 改造前预期如此；这 %d 条即 T-01 的验收判据\n",
               baseline, baseline);
    }
    printf("\n⚠️ 本用例的红是**故意**的 —— T-00 的目的就是用测试把 A1 钉住。\n");
    printf("   退出码 = 失败条数（%d）；T-01 完成后应为 0。\n", self_check + baseline);
    printf("   📌 2026-09-24：④ 已由 T-20 转绿（失败数 3 → 2）。\n");
    printf("   📌 2026-09-25：③b 与新增的 ③c/③d/③e 已由 **push 事件补齐**转绿"
           "（失败数 2 → 1）。\n");
    printf("      它们此前把 peer_disconnected 报成 NT_ERR_TIMEOUT，而 ③a 是它们的正对照。\n");

    pal_cleanup();
    return self_check + baseline;
}

/* ══════════════════════════════════════════════════════════════════════
 * ⑤ 的证据与「未结」项（2026-09-24）
 *
 * **已经钉住的（有实测）**
 *
 *   两个线程同读一个 socket 会把一条帧的**长度字段**读错。临时给 `ws_client.c` 的
 *   `recv_exact` 加 stderr 探针后抓到（探针已还原，`ws_client.c` 当前工作区无改动）：
 *
 *	[DIAG] recv_exact loop: remaining=2      tmo=800    ← 正常帧头
 *	[DIAG] recv_exact loop: remaining=2      tmo=1000   ← 读扩展长度
 *	[DIAG] recv_exact loop: remaining=31522  tmo=5000   ← 🔴 长度字段被读成 31 KB
 *
 *   真帧只有 ~258 字节（`session_assigned`）与 ~120 字节（`machine_list`），
 *   所以 31522 是**长度字段本身被另一个线程偷走**的产物：
 *   一个线程读了 `81 7E`（= 文本 + 126 ⇒ 后面还有 2 字节长度），另一个线程把本该是
 *   `01 02`（= 258）的那 2 字节当成了自己的帧头，于是第一个线程把 JSON 的头两个字节
 *   `{"` 读成了长度 —— `0x7B22` = 31522。观测到的同类值还有 31153 / 31266 / 31155。
 *
 *   代价：`ws_recv_text` 读 payload 用的是**硬编码 5000ms**（`ws_client.c:779`），
 *   于是每中一次就是 5 秒。实测每轮约 5 秒、10 轮 ≈ 50 秒（一次实测 52156 ms）。
 *
 * **未结（不写结论）**
 *
 *   🔴 **在未加探针的 Release 构建上，6 次运行里有 5 次出现：**
 *   `nt_signaling_wait_candidates(..., timeout_ms=800)` 在 **60 秒内没有返回**
 *   （判定方式：本文件 `join_bounded()` 的预算；探针显示线程停在 `entered=1, left=0`，
 *   即**卡在库调用内部**）。
 *
 *   ⚠️ **"那条路径"没有被证明** —— 上面那些 5 秒块是各自独立的（每次 select 超时后
 *   `recv_exact` 就返回了，实测单次最长 5015 ms），**拼不出 60 秒的连续阻塞**。
 *   而**加上探针之后就不再复现**、Debug 构建也不复现 ⇒ 是时序敏感的，
 *   成因**未定**。三种可能都没排除：（a）某个尚未找到的循环；
 *   （b）还有一条我没量到的长阻塞；（c）夹具自身的时序（不成立的面更大，但未证）。
 *
 *   ⇒ **不焊因果**。要接着查的两条路：
 *     1. 对 Release 构建挂调试器抓栈（本机没有可用的调试器，未做）
 *     2. 把读写两侧都做成可单步重放的确定性序列，去掉竞态本身
 *
 *   📌 **它与 T-01 的关系**：T-01 把"多个线程读同一个 socket"换成"唯一 reader + 队列"，
 *   **前提（并发读）消失了**。但"前提消失"≠"成因已明" —— 依报告 §9.4，
 *   T-01 完成后必须**重跑 ⑤**确认它不再出现，而不是推定它不会。
 * ══════════════════════════════════════════════════════════════════════ */
