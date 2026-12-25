/*
 * test_ui_contract.c — catcher_ui.dll 的 C ABI 契约测试（2026-10-10）。
 *
 * 测什么：版本一致、`catcher_ui_strerror` 覆盖、三个公开结构体的 `size` 契约、
 *         以及**所有入口的参数校验**。
 *
 * 🔴 **用 C 写，不是 C++** —— 它同时验证 `catcher_ui.h` 是 C 干净的：
 *    头文件里若不慎混进 C++ 才有的东西（引用、默认参数、`enum class`），这里**编不过**。
 *    非 C/C++ 宿主（JS/FFI）走的正是这条路径。
 *
 * ⚠️ **不测什么（如实登记，别把这当成"全测过了"）**：
 *   1. **任何需要真窗口的东西**（`create` 的成功路径、`destroy`、`set_size` 的效果…）。
 *      本用例**刻意不建窗口** —— 它要能在无显示器的会话里跑。那是 `ui-selftest`
 *      （`catcher/ui/tools/ui-selftest/`）的活，它带 `--duration` 自退。
 *   2. **`CATCHER_UI_ERR_WOULD_DEADLOCK` 那条守卫**：它要求"此时正跑在本库的回调里"，
 *      而那需要真窗口 + 真事件回调。同上。
 *   3. **窗口线程与调用线程之间的事件编组**：同上。
 *   4. **会话那一整条路**（`catcher_ui_start` / `_stop` / `_is_running`、
 *      事件透传、渲染）：全都要**真协调器 + 真主机**才走得到。
 *      ⇒ 它们由端到端跑（`scripts/run-scenario.sh` 的 headless 档 +
 *        人工/专项跑的开窗档）覆盖，**不在这里**。
 *      本文件对这几个入口只覆盖"参数校验"那一层 —— 那层不需要会话。
 *
 * 🔴 判据是**退出码**：非 0 = 有 FAIL。
 */

#include "catcher_ui.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;

static void check(int cond, const char* what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        ++g_failures;
    }
}

static void check_rc(int got, int want, const char* what)
{
    if (got != want) {
        printf("FAIL %s: 期望 %d（%s），实得 %d（%s）\n",
               what, want, catcher_ui_strerror(want), got, catcher_ui_strerror(got));
        ++g_failures;
    }
}

int main(void)
{
    /* ── 1. 版本 ────────────────────────────────────────────────────────── */
    check(catcher_ui_abi_version() == CATCHER_UI_ABI_VERSION,
          "catcher_ui_abi_version() 等于头文件的 CATCHER_UI_ABI_VERSION");
    check(catcher_ui_version() != NULL && catcher_ui_version()[0] != '\0',
          "catcher_ui_version() 返回非空字符串");

    /* ── 2. strerror：永不 NULL + 本层的码各自可辨 + 未知码稳定 ──────────── */
    {
        static const int codes[] = {
            CATCHER_UI_ERR_WINDOW,
            CATCHER_UI_ERR_INTERNAL,
            CATCHER_UI_ERR_MAIN_THREAD,
            CATCHER_UI_ERR_WOULD_DEADLOCK,
        };
        const size_t n = sizeof(codes) / sizeof(codes[0]);
        for (size_t i = 0; i < n; ++i) {
            const char* s = catcher_ui_strerror(codes[i]);
            check(s != NULL, "catcher_ui_strerror：本层的码不返回 NULL");
            check(s != NULL && s[0] != '\0', "catcher_ui_strerror：本层的码非空串");
            for (size_t j = i + 1; j < n; ++j) {
                /* 两条不同的码给同一句说明 ⇒ 宿主认不出是哪一条。 */
                const char* t = catcher_ui_strerror(codes[j]);
                check(s != NULL && t != NULL && strcmp(s, t) != 0,
                      "catcher_ui_strerror：两个不同的码不共用同一句说明");
            }
        }
        /* 落在 libcatcher 号段（-1…-9）的码要**转发**过去，不是落进 unknown。 */
        check(strcmp(catcher_ui_strerror(CATCHER_ERR_INVALID_ARG), "unknown error") != 0,
              "catcher_ui_strerror 转发了 catcher.h 号段的码");
        check(strcmp(catcher_ui_strerror(CATCHER_OK), "unknown error") != 0,
              "catcher_ui_strerror(0) 不是一个未知码");
        /* 未知码：稳定、非 NULL（与 catcher_strerror 同一契约）。 */
        check(catcher_ui_strerror(-12345) != NULL, "未知码也不返回 NULL");
        check(strcmp(catcher_ui_strerror(-12345), catcher_ui_strerror(-54321)) == 0,
              "两个未知码给出同一句稳定说明");
    }

    /* ── 3. 号段：本层的码**不得**与 catcher.h 的 -1…-9 重叠 ──────────────
     * 重叠了就是"宿主按 A 的意思解释了 B 的错误"—— 两个头文件各自演进时必撞。 */
    /* ⚠️ 先落成 int 局部量再比：两侧是**两个不同的无名枚举**，直接比较会吃
     *    MSVC 的 C5287（实测：连 `(int)A < (int)B` 这种写法都还报，见
     *    docs/教训集.md 的同型样本 —— "看着像已经修了"）。 */
    {
        const int ui_window  = (int)CATCHER_UI_ERR_WINDOW;
        const int ui_dead    = (int)CATCHER_UI_ERR_WOULD_DEADLOCK;
        const int cat_last   = (int)CATCHER_ERR_INTERNAL;   /* catcher.h 号段最负的那个 */
        check(ui_window < cat_last, "catcher_ui 的码都比 catcher.h 号段更负（-20 < -9）");
        check(ui_dead < cat_last, "CATCHER_UI_ERR_WOULD_DEADLOCK 不与 catcher.h 号段重叠");
    }

    /* ── 4. 公开结构体：首字段必须是 size ──────────────────────────────── */
    check(offsetof(catcher_ui_config_t, size) == 0, "catcher_ui_config_t 的首字段是 size");
    check(offsetof(catcher_ui_window_info_t, size) == 0,
          "catcher_ui_window_info_t 的首字段是 size");
    check(offsetof(catcher_ui_event_t, size) == 0, "catcher_ui_event_t 的首字段是 size");

    /* ── 5. 事件取值：1…5 留给 catcher_event_kind_t 透传（P2 起），本层的从 100 起 ──
     * 撞上就会让宿主 switch 一套枚举时**静默串台**。 */
    {
        /* 同上：先落成 int 再比，避开 C5287。 */
        const int ev_created = (int)CATCHER_UI_EV_WINDOW_CREATED;
        const int ev_starting = (int)CATCHER_EV_STAGE_STARTING;
        const int ev_degraded = (int)CATCHER_EV_DEGRADED;
        check(ev_created >= 100, "本层的事件取值从 100 起");
        check(ev_created != ev_starting && ev_created != ev_degraded,
              "本层的事件取值不与 catcher_event_kind_t 的 1…5 重叠");
    }

    /* ── 6. 入口的参数校验（**不建窗口**，见文件头）────────────────────── */
    {
        catcher_ui_t* ui = NULL;

        /* create：NULL 参数 */
        check_rc(catcher_ui_create(NULL, &ui), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_create：cfg 为 NULL");
        check_rc(catcher_ui_create(NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_create：两个都是 NULL");

        /* create：size 不足 ⇒ 拒绝，且**一个字段都不读、一个字段都不写**。
         * ⚠️ 这里断言的是"**没被改写**"而不是"被写成 NULL" —— 与 `catcher_create`
         *    同一口径（它在 size 校验失败时同样不碰 `*out`）。用一个哨兵去验，
         *    才能把"没写"和"写了 NULL"区分开。 */
        {
            catcher_ui_config_t cfg;
            memset(&cfg, 0, sizeof(cfg));
            cfg.size = sizeof(cfg) - 1;
            ui = (catcher_ui_t*)0x1;   /* 哨兵：非法但非 NULL */
            check_rc(catcher_ui_create(&cfg, &ui), CATCHER_ERR_INVALID_ARG,
                     "catcher_ui_create：size 比 sizeof 小 1");
            check(ui == (catcher_ui_t*)0x1,
                  "被拒的 catcher_ui_create 不写调用方的句柄（哨兵未被改写）");
        }

        /* create：size 够了但 **client_config 是 NULL** ⇒ 拒绝。
         * 没配协调器就没法建连（`catcher_create` 会拒），那属于调用方的**编程错误** ——
         * 在 create 就报出来，比等到 start 才炸好（后者看起来像网络问题）。 */
        {
            catcher_ui_config_t cfg;
            memset(&cfg, 0, sizeof(cfg));
            cfg.size = sizeof(cfg);
            cfg.client_config = NULL;
            ui = NULL;
            check_rc(catcher_ui_create(&cfg, &ui), CATCHER_ERR_INVALID_ARG,
                     "catcher_ui_create：client_config 为 NULL");
            check(ui == NULL, "被拒的 catcher_ui_create 不交出句柄");
        }

        /* 其余入口：句柄为 NULL 一律 INVALID_ARG。
         * ⚠️ 这些**只证明"NULL 被挡住了"**，不证明放行之后能做对什么。 */
        check_rc(catcher_ui_destroy(NULL), CATCHER_ERR_INVALID_ARG, "catcher_ui_destroy：NULL");
        check_rc(catcher_ui_request_quit(NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_request_quit：NULL");
        check_rc(catcher_ui_set_event_cb(NULL, NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_set_event_cb：NULL");
        check_rc(catcher_ui_set_title(NULL, "x"), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_set_title：NULL 句柄");
        check_rc(catcher_ui_set_size(NULL, 800, 600), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_set_size：NULL 句柄");
        check_rc(catcher_ui_set_position(NULL, 0, 0), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_set_position：NULL 句柄");
        check_rc(catcher_ui_set_fullscreen(NULL, 1), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_set_fullscreen：NULL 句柄");
        check_rc(catcher_ui_get_fullscreen(NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_get_fullscreen：NULL");
        check_rc(catcher_ui_get_client_size(NULL, NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_get_client_size：NULL");
        check_rc(catcher_ui_get_hwnd(NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_get_hwnd：NULL");

        /* ── 6.3 会话与探针（P2 新增）─────────────────────────────────────── */
        check_rc(catcher_ui_start(NULL), CATCHER_ERR_INVALID_ARG, "catcher_ui_start：NULL");
        check_rc(catcher_ui_stop(NULL), CATCHER_ERR_INVALID_ARG, "catcher_ui_stop：NULL");
        check(catcher_ui_is_running(NULL) == 0, "catcher_ui_is_running(NULL) = 0");
        check_rc(catcher_ui_set_video_cb(NULL, NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_set_video_cb：NULL");
        check_rc(catcher_ui_set_audio_cb(NULL, NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_set_audio_cb：NULL");
        check(catcher_ui_get_client(NULL) == NULL, "catcher_ui_get_client(NULL) = NULL");

        /* 呈现取证：只验参数校验。⚠️ `size` 那一条**测不到** —— 它在句柄校验
         * **之后**，而没有真窗口就拿不到句柄（本用例刻意不建窗，见文件头）。
         * 如实登记，不假装覆盖了。 */
        check_rc(catcher_ui_get_render_info(NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_get_render_info：两个参数都是 NULL");
    }

    /* ── 6.4 输入策略（P4）───────────────────────────────────────────────── */
    {
        check_rc(catcher_ui_set_cursor_captured(NULL, 1), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_set_cursor_captured：NULL");
        check_rc(catcher_ui_get_cursor_captured(NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_get_cursor_captured：NULL");
        check_rc(catcher_ui_set_mouse_mode(NULL, 1), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_set_mouse_mode：NULL");
        check_rc(catcher_ui_get_mouse_mode(NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_get_mouse_mode：NULL");

        /* 串流质量浮层（2026-11-16）：只验参数校验（成功路径要真窗口）。 */
        check_rc(catcher_ui_set_stats_overlay(NULL, 1), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_set_stats_overlay：NULL");
        check_rc(catcher_ui_get_stats_overlay(NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_ui_get_stats_overlay：NULL");

        /* 热键编号：五个必须互不相同 —— 它们要经同一个事件载荷报出去，
         * 撞号会让宿主把"C"当成"Q"（静默且难查）。 */
        const int hk[5] = { (int)CATCHER_UI_HOTKEY_FULLSCREEN, (int)CATCHER_UI_HOTKEY_QUIT,
                            (int)CATCHER_UI_HOTKEY_CURSOR, (int)CATCHER_UI_HOTKEY_MOUSE_MODE,
                            (int)CATCHER_UI_HOTKEY_STATS };
        for (int i = 0; i < 5; ++i) {
            for (int j = i + 1; j < 5; ++j) {
                check(hk[i] != hk[j], "五个热键编号互不相同");
            }
        }
    }

    /* ── 7. 透传段：本层的 kind 必须**逐字**等于 catcher_event_kind_t ──────
     * 本 DLL 把 libcatcher 的事件原样转给宿主，靠的就是这两套取值相同。
     * 这里用**运行期断言**而不是 `static_assert`：本文件是 C，而这段镜像关系
     * 恰恰是"编得过也可能错"的那一类 —— 编译期的检查在 DLL 里（catcher_ui_api.cpp），
     * 这里再独立核一遍，两边都不依赖对方记得。 */
    {
        const int pairs[][2] = {
            { (int)CATCHER_UI_EV_STAGE_STARTING, (int)CATCHER_EV_STAGE_STARTING },
            { (int)CATCHER_UI_EV_STAGE_FAILED,   (int)CATCHER_EV_STAGE_FAILED   },
            { (int)CATCHER_UI_EV_CONNECTED,      (int)CATCHER_EV_CONNECTED      },
            { (int)CATCHER_UI_EV_DISCONNECTED,   (int)CATCHER_EV_DISCONNECTED   },
            { (int)CATCHER_UI_EV_DEGRADED,       (int)CATCHER_EV_DEGRADED       },
        };
        const size_t n = sizeof(pairs) / sizeof(pairs[0]);
        for (size_t i = 0; i < n; ++i) {
            check(pairs[i][0] == pairs[i][1],
                  "透传段的 kind 与 catcher_event_kind_t 逐字相同");
        }
    }

    if (g_failures == 0) {
        printf("catcher_ui_contract: 全部通过\n");
    }
    else {
        printf("\n%d 个 FAIL\n", g_failures);
    }
    return g_failures == 0 ? 0 : 1;
}
