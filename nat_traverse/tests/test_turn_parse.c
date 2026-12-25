/*
 * test_turn_parse - TURN 凭证解析的不变量：「消息没带凭证」= 「没有凭证」
 *
 * 🔴 这条不变量是 2026-09-24 一个真缺陷（《级联实施方案》§9.5）的直接来源：
 *    `json_get_string` 在**键不存在**时返回 -1，但**不碰输出缓冲区**；而它的输出目标是
 *    常驻字段 `sig->turn_server`/`_username`/`_password`。两条携带凭证的消息又不对称 ——
 *
 *	session_assigned   （→ catcher）  Go 侧**无** `omitempty` ⇒ 空值是 `"turn_server":""` ⇒ 覆盖成空串 ✅
 *	candidates_exchange（→ pitcher）  Go 侧**有** `omitempty` ⇒ 空值时**整键省略**     ⇒ 旧值留下 ❌
 *
 *    ⇒ pitcher 拿着**上一次会话**的中继地址去申请分配；而 libjuice 只要 relay 条目还 PENDING
 *      就不算 gathering 完成 ⇒ 端侧发 SDP 前 `nt_wait_gathering_done(10s)` **每通道白等满 10 秒**。
 *      真机实测：pitcher 进程跨两次会话没重启，第二次 LC **一个字段都没下发**，它仍指着第一次
 *      那个死地址 ⇒ 仍是 10.37s（证据 `tools/lcdrv/evidence/真机级联-20260924/`）。
 *
 * 🔴 **为什么这条不变量必须有一条用例**：它**只有读码才看得见** —— 缺陷活了两天，
 *    期间所有人（包括写它的人）读这段代码都觉得"三行解析，没问题"。
 *    症状又长得像别的东西（"pitcher 自己慢"），所以没有用例就永远归不到因上。
 *
 * 用例（每条都对应一种真实消息形态）：
 *   ① 三字段都在            → 解析出来
 *   ② 三字段都不在（整键省略）→ **必须清空**（← 就是它守着的这条）
 *   ③ 在、但值为空串        → 清空（`session_assigned` 的形态）
 *   ④ 只有 turn_server 在   → 另两个清空（部分字段）
 *   ⑤ 传 NULL / 空 JSON     → 不崩、清空
 *
 * 不变量的**反面**（把 `nt_parse_turn_fields` 里那三行清零去掉）会让 ②③⑤ 三条用例失败 ——
 * 这正是"修复前必失败"的证明。
 */
#include "nat_traverse_internal.h"
#include <stdio.h>
#include <string.h>

static int failures = 0;

/* 造一个"上一次会话留下的"状态：三个缓冲区都**非空**，再喂新消息。
 * 这样每条用例都在验"新消息能不能把它抹掉"，而不是"空缓冲区能不能填上"。 */
static void case_parse(const char *label, const char *json,
                       const char *want_server, const char *want_user, const char *want_pass) {
    char server[128], user[64], pass[64];
    snprintf(server, sizeof(server), "%s", "STALE-SERVER:3479");
    snprintf(user, sizeof(user), "%s", "STALE-USER");
    snprintf(pass, sizeof(pass), "%s", "STALE-PASS");

    nt_parse_turn_fields(json, server, sizeof(server), user, sizeof(user), pass, sizeof(pass));

    int ok = strcmp(server, want_server) == 0 &&
             strcmp(user, want_user) == 0 &&
             strcmp(pass, want_pass) == 0;
    printf("%-58s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) {
        printf("    server: 期望 %-24s 实得 %s\n", want_server, server);
        printf("    user  : 期望 %-24s 实得 %s\n", want_user, user);
        printf("    pass  : 期望 %-24s 实得 %s\n", want_pass, pass);
        ++failures;
    }
}

int main(void) {
    printf("=== TURN 凭证解析（缺字段 = 没有凭证）===\n");

    /* ① 三字段都在 —— 与刷新前一样，是按值覆盖，不能回归 */
    case_parse("① 三字段都在 ⇒ 取新值",
               "{\"type\":\"candidates_exchange\",\"turn_server\":\"203.0.113.9:3479\","
               "\"turn_username\":\"1234:abc\",\"turn_password\":\"sig=\"}",
               "203.0.113.9:3479", "1234:abc", "sig=");

    /* ② 整键省略（`candidates_exchange` 空值的形态）—— **本用例存在的理由** */
    case_parse("② 三字段整键省略 ⇒ 必须清空（不再是旧值）",
               "{\"type\":\"candidates_exchange\",\"session_id\":\"sess_x\",\"conv_id\":123}",
               "", "", "");

    /* ③ 键在、值为空串（`session_assigned` 空值的形态） */
    case_parse("③ 键在但是空串 ⇒ 清空",
               "{\"type\":\"session_assigned\",\"turn_server\":\"\",\"turn_username\":\"\",\"turn_password\":\"\"}",
               "", "", "");

    /* ④ 只有 server 在 —— 部分字段也不能"半个留下" */
    case_parse("④ 只有 turn_server ⇒ 另两个清空",
               "{\"turn_server\":\"198.51.100.7:3479\"}",
               "198.51.100.7:3479", "", "");

    /* ⑤ 空 JSON / NULL —— 不崩、清空 */
    case_parse("⑤ 空 JSON ⇒ 清空", "{}", "", "", "");
    case_parse("⑤ NULL ⇒ 清空且不崩", NULL, "", "", "");

    if (failures) {
        printf("\n[FAIL] %d 条用例失败\n", failures);
        return 1;
    }
    printf("\n[PASS] 全部通过\n");
    return 0;
}
