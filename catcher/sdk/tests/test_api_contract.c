/*
 * test_api_contract.c — libcatcher 的 C ABI 契约测试（2026-10-09）。
 *
 * 测什么：三处版本一致、`catcher_strerror` 逐码覆盖、所有公开结构体的
 *         `size` 契约、以及**新增的手柄/触摸 API 的参数校验**。
 *
 * ⚠️ **不测什么（如实登记，别把这当成"全测过了"）**：
 *   1. **掩码闸门**（`catcher_set_input` 未置位的类别 ⇒ `CATCHER_ERR_UNSUPPORTED`）。
 *      它排在 `!started` 之后 ⇒ **没有会话就走不到**，而本用例刻意不起会话
 *      （那要真协调器 + 真主机）。⇒ 这条由真机端到端覆盖。
 *   2. **主机不支持触摸**（`LI_ERR_UNSUPPORTED` → `CATCHER_ERR_UNSUPPORTED`）：
 *      要有对端才谈得上"对端不支持"，同上。
 *   3. **未 start 的返回码**是能测的（见下），但它只证明"半路被挡住"，
 *      不证明"放行之后能发出去"。
 *   4. **三个回调 setter 在 start 之后的守卫**（`CATCHER_ERR_ALREADY_STARTED`）：
 *      与第 1 条同因 —— 要 start 过才走得到。本用例只覆盖 pre-start 那一半。
 *   5. **硬解失败回退软解的那条 `CATCHER_EV_DEGRADED`**：要真起解码器。
 *      ⇒ **必须真跑一次**（做法：临时让 `create_device()` 直接 return false 编一版，
 *      跑一把，确认宿主日志里出现「降级：硬解不可用…」）。**不要**因为这条
 *      在自动化里测不了就当成"验过了"。
 *
 * 🔴 判据是**退出码**：非 0 = 有 FAIL。ctest 据此判通过与否。
 */

#include "catcher.h"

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
               what, want, catcher_strerror(want), got, catcher_strerror(got));
        ++g_failures;
    }
}

/* 运行时算一个 NaN。**不用字面量**：那会给 MSVC 一条 C4756（常量算术溢出），
 * 而 volatile 中间量既压住告警、又保证是运行期算出来的。 */
static float make_nan(void)
{
    volatile float zero = 0.0f;
    return zero / zero;
}

int main(void)
{
    /* ── 1. 版本：三处必须一致 ──────────────────────────────────────────
     * 三处 = 本文件引用的 CATCHER_ABI_VERSION（头文件）、
     *        catcher_abi_version()（实现返回的宏）、
     *        catcher_version()（人读的字符串）。
     * 前两者的"一致"由这里断言；字符串与数字的一致性靠维护（没有靠谱的自动判据，
     * 如实说明：改了 ABI 版本宏的时候要记得同时改那三个数字）。 */
    check(catcher_abi_version() == CATCHER_ABI_VERSION,
          "catcher_abi_version() 等于头文件的 CATCHER_ABI_VERSION");
    check(catcher_version() != NULL && catcher_version()[0] != '\0',
          "catcher_version() 返回非空字符串");

    /* ── 2. catcher_strerror：逐码覆盖 + 互不相同 + 永不 NULL ─────────────
     * 这一批的问题是「声明了却认不出」：码返回了、字符串是 "unknown error"
     * ⇒ 宿主拿着一个数字什么都做不了。与 nat_traverse 的 api_contract 同一处置。 */
    {
        static const int codes[] = {
            CATCHER_OK,
            CATCHER_ERR_INVALID_ARG,
            CATCHER_ERR_ALREADY_STARTED,
            CATCHER_ERR_NOT_STARTED,
            CATCHER_ERR_NO_DECODER,
            CATCHER_ERR_COORDINATOR,
            CATCHER_ERR_HOST_NOT_FOUND,
            CATCHER_ERR_TIMEOUT,
            CATCHER_ERR_UNSUPPORTED,
            CATCHER_ERR_INTERNAL,
            /* 2026-10-19 新增的三个：**漏加 strerror 分支的后果是静默的**
             * （宿主拿到 "unknown error"，分不清"没有可用机器"与"机器没开起来"），
             * 所以这里逐个登记，让"加了码忘了加 case"当场变红。 */
            CATCHER_ERR_BUSY,
            CATCHER_ERR_NO_MACHINE,
            CATCHER_ERR_MACHINE_NOT_READY,
        };
        const int n = (int) (sizeof(codes) / sizeof(codes[0]));
        int i, j;

        for (i = 0; i < n; ++i) {
            const char* s = catcher_strerror(codes[i]);
            check(s != NULL, "catcher_strerror 永不返回 NULL");
            check(s != NULL && s[0] != '\0', "catcher_strerror 的字符串非空");
            check(s != NULL && strcmp(s, "unknown error") != 0,
                  "每个已登记的错误码都有自己的字符串（不是兜底的那句）");
        }
        /* 互不相同：两个码映射到同一句话时，宿主分不出是哪一种。 */
        for (i = 0; i < n; ++i) {
            for (j = i + 1; j < n; ++j) {
                check(strcmp(catcher_strerror(codes[i]), catcher_strerror(codes[j])) != 0,
                      "任意两个错误码的字符串不重复");
            }
        }
        check(strcmp(catcher_strerror(-12345), "unknown error") == 0,
              "未登记的码返回稳定的 " "unknown error");
        check(catcher_strerror(-12345) != NULL, "未知码也不返回 NULL");
    }

    /* ── 3. 公开结构体：首字段必须是 size（C ABI 的硬约定）───────────────
     * 判据是 offsetof 而不是 sizeof —— 它测的正是那句约定本身，
     * 且不依赖编译器的填充规则（sizeof 换个编译器就可能不一样）。 */
    check(offsetof(catcher_config_t, size) == 0, "catcher_config_t 的首字段是 size");
    check(offsetof(catcher_frame_t,  size) == 0, "catcher_frame_t 的首字段是 size");
    check(offsetof(catcher_pcm_t,    size) == 0, "catcher_pcm_t 的首字段是 size");
    check(offsetof(catcher_stats_t,  size) == 0, "catcher_stats_t 的首字段是 size");
    check(offsetof(catcher_event_t,  size) == 0, "catcher_event_t 的首字段是 size");
    check(offsetof(catcher_touch_t,  size) == 0, "catcher_touch_t 的首字段是 size");
    check(offsetof(catcher_video_info_t, size) == 0, "catcher_video_info_t 的首字段是 size");
    check(offsetof(catcher_stream_stats_t, size) == 0, "catcher_stream_stats_t 的首字段是 size");
    check(offsetof(catcher_coordinator_info_t, size) == 0,
          "catcher_coordinator_info_t 的首字段是 size");
    /* 🔴 `catcher_machine_entry_t` **刻意没有 size 字段**（它是数组元素，
     *    `size` 对**步长**无意义 —— 库仍不知道调用方的数组步长）。所以这里钉的是
     *    另一件事：它的布局**冻结**，任何字段增删都会让这一条编译失败。
     *    判据 = 逐字段偏移 + 总大小，两者一起才挡得住"改了字段类型但总大小没变"。 */
    check(offsetof(catcher_machine_entry_t, machine_id) == 0, "machine_entry 首字段是 machine_id");
    check(offsetof(catcher_machine_entry_t, occupied) == 64 + 128 + 16,
          "machine_entry 的 occupied 紧跟在三个字符串之后（没有意外的填充）");
    check(sizeof(catcher_machine_entry_t) == 64 + 128 + 16 + 4 * 3 + 64,
          "machine_entry 的大小 = 三个字符串 + 三个 int32 + request_id");
    /* 触摸结构体是**本轮新加**的：顺便钉住它是可平凡复制的 POD
     * （C ABI 不允许里面有非 POD 成员，而"C 里编得过"已经证明了这一点；
     *  这里再确认一次大小是稳定的 —— 36 = 4+4+4 + 5*4 + 2+2）。 */
    check(sizeof(catcher_touch_t) == 36, "catcher_touch_t 的大小是 36 字节");

    /* ── 4. catcher_create 的参数校验 ─────────────────────────────────── */
    {
        catcher_client_t* c = NULL;
        catcher_config_t cfg;

        memset(&cfg, 0, sizeof(cfg));
        cfg.size            = sizeof(cfg);
        cfg.coordinator_url = "ws://127.0.0.1:1";
        cfg.host_id         = "contract-test-host";

        check_rc(catcher_create(NULL, &c), CATCHER_ERR_INVALID_ARG,
                 "catcher_create(NULL, &c)");
        check_rc(catcher_create(&cfg, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_create(&cfg, NULL)");

        /* size 比 sizeof 小 1 ⇒ 拒绝，且**一个字段都不读**（out 保持 NULL）。
         * 这是"从旧头文件编出来的宿主"那条前向兼容契约。 */
        c = NULL;
        cfg.size = sizeof(cfg) - 1;
        check_rc(catcher_create(&cfg, &c), CATCHER_ERR_INVALID_ARG,
                 "cfg.size 比 sizeof 小 1");
        check(c == NULL, "被拒的 catcher_create 不写 out");
        cfg.size = sizeof(cfg);

        cfg.coordinator_url = NULL;
        check_rc(catcher_create(&cfg, &c), CATCHER_ERR_INVALID_ARG, "没有 coordinator_url");
        cfg.coordinator_url = "";
        check_rc(catcher_create(&cfg, &c), CATCHER_ERR_INVALID_ARG, "coordinator_url 是空串");
        cfg.coordinator_url = "ws://127.0.0.1:1";

        /* 🔴 **host_id 不再是必填**（2026-10-19）：空 = 交给协调器分配。
         * 这条判据是**反向**的 —— 以前它断言"必须被拒"，现在断言"必须被接受"，
         * 否则"不想关心是哪台机器"的宿主完全无路可走（协调器的自动分配本来就
         * 支持空 target）。语义见 catcher.h 的字段注释。 */
        cfg.host_id = NULL;
        check_rc(catcher_create(&cfg, &c), CATCHER_OK, "没有 host_id（= 交给协调器分配）应被接受");
        if (c != NULL) {
            catcher_destroy(c);
            c = NULL;
        }
        cfg.host_id = "contract-test-host";

        /* connection_timeout_ms：0/负 = 用库默认（350 s）；只拒明显不合理的值。 */
        cfg.connection_timeout_ms = 3600001;
        check_rc(catcher_create(&cfg, &c), CATCHER_ERR_INVALID_ARG,
                 "connection_timeout_ms 超过上限");
        cfg.connection_timeout_ms = -1;
        check_rc(catcher_create(&cfg, &c), CATCHER_OK, "connection_timeout_ms = -1（用默认）");
        if (c != NULL) {
            catcher_destroy(c);
            c = NULL;
        }
        cfg.connection_timeout_ms = 0;

        cfg.audio_channels = 3;   /* 只接受 0/2/6 */
        check_rc(catcher_create(&cfg, &c), CATCHER_ERR_INVALID_ARG, "audio_channels = 3");
        cfg.audio_channels = 0;

        cfg.log_level = 1;        /* 本库没有 debug 级调用点，1 是够不着的值 */
        check_rc(catcher_create(&cfg, &c), CATCHER_ERR_INVALID_ARG, "log_level = 1");
        cfg.log_level = 0;

        /* 最小合法配置：**不建连**，所以不需要网络。 */
        check_rc(catcher_create(&cfg, &c), CATCHER_OK, "最小合法配置应创建成功");
        check(c != NULL, "catcher_create 成功时写出句柄");
        if (c == NULL) {
            printf("（句柄为空，后面的用例全部跳过）\n");
            printf("\n%d 个 FAIL\n", g_failures);
            return g_failures == 0 ? 0 : 1;
        }

        /* ── 5. 输入 API：参数校验 vs 会话状态 ───────────────────────────
         *
         * 🔴 这两类错误的**优先级**是本轮刻意定下的：
         *    参数越界是宿主的**编程错误**，与"会话在不在"无关 ⇒ 先说它。
         *    所以下面"参数非法"的用例在**没 start** 的情况下也必须报 INVALID_ARG。
         *    顺序反过来的话，这些错**永远报不出来**（会被 NOT_STARTED 盖住），
         *    宿主只能拿到一个误导性的提示。 */
        const uint32_t buttons = CATCHER_GAMEPAD_A | CATCHER_GAMEPAD_DPAD_UP;

        check_rc(catcher_send_gamepad(NULL, 0, buttons, 0, 0, 0, 0, 0, 0),
                 CATCHER_ERR_INVALID_ARG, "gamepad：客户端为 NULL");
        check_rc(catcher_send_gamepad(c, -1, buttons, 0, 0, 0, 0, 0, 0),
                 CATCHER_ERR_INVALID_ARG, "gamepad：controller_index = -1");
        check_rc(catcher_send_gamepad(c, 16, buttons, 0, 0, 0, 0, 0, 0),
                 CATCHER_ERR_INVALID_ARG, "gamepad：controller_index = 16（上限是 15）");
        check_rc(catcher_send_gamepad(c, CATCHER_GAMEPAD_MAX_INDEX, buttons, 0, 0, 0, 0, 0, 0),
                 CATCHER_ERR_NOT_STARTED, "gamepad：controller_index = 15 是合法的");

        check_rc(catcher_send_gamepad_arrival(NULL, 0, CATCHER_GAMEPAD_TYPE_XBOX, 0, 0),
                 CATCHER_ERR_INVALID_ARG, "arrival：客户端为 NULL");
        check_rc(catcher_send_gamepad_arrival(c, 99, CATCHER_GAMEPAD_TYPE_XBOX, 0, 0),
                 CATCHER_ERR_INVALID_ARG, "arrival：controller_index = 99");
        check_rc(catcher_send_gamepad_arrival(c, 0, 0x7F, 0, 0),
                 CATCHER_ERR_INVALID_ARG, "arrival：未知的手柄类型");
        check_rc(catcher_send_gamepad_arrival(c, 0, CATCHER_GAMEPAD_TYPE_NINTENDO, 0, 0),
                 CATCHER_ERR_NOT_STARTED, "arrival：参数合法时的返回码");

        check_rc(catcher_send_gamepad_departure(NULL, 0), CATCHER_ERR_INVALID_ARG,
                 "departure：客户端为 NULL");
        check_rc(catcher_send_gamepad_departure(c, 99), CATCHER_ERR_INVALID_ARG,
                 "departure：controller_index = 99");
        check_rc(catcher_send_gamepad_departure(c, 0), CATCHER_ERR_NOT_STARTED,
                 "departure：参数合法时的返回码");

        /* 触摸：结构体版本 */
        {
            catcher_touch_t t;

            check_rc(catcher_send_touch(NULL, NULL), CATCHER_ERR_INVALID_ARG,
                     "touch：两个参数都是 NULL");
            check_rc(catcher_send_touch(c, NULL), CATCHER_ERR_INVALID_ARG,
                     "touch：结构体为 NULL");

            memset(&t, 0, sizeof(t));
            t.size = sizeof(t) - 1;
            check_rc(catcher_send_touch(c, &t), CATCHER_ERR_INVALID_ARG,
                     "touch：size 比 sizeof 小 1（ABI 契约破了）");

            /* event_type = 0（= CATCHER_TOUCH_HOVER）是**合法**的，
             * 所以这一条期望 NOT_STARTED 而不是 INVALID_ARG —— HOVER 的 0
             * 与"结构体零初始化"的 0 撞在一起，是一个容易看错的地方。 */
            t.size = sizeof(t);
            t.x = 0.5f;
            t.y = 0.5f;
            check_rc(catcher_send_touch(c, &t), CATCHER_ERR_NOT_STARTED,
                     "touch：event_type = HOVER(0) 合法，未 start ⇒ NOT_STARTED");

            t.event_type = 0x7F;
            check_rc(catcher_send_touch(c, &t), CATCHER_ERR_INVALID_ARG,
                     "touch：未知的 event_type");

            t.event_type = CATCHER_TOUCH_DOWN;
            t.x = make_nan();
            t.y = 0.5f;
            check_rc(catcher_send_touch(c, &t), CATCHER_ERR_INVALID_ARG,
                     "touch：NaN 坐标（夹不住，只能拒）");

            t.x = 0.5f;
            check_rc(catcher_send_touch(c, &t), CATCHER_ERR_NOT_STARTED,
                     "touch：参数合法但没 start ⇒ NOT_STARTED");

            /* 越界坐标**不是**错误（库会夹到 [0,1]），所以返回码与合法坐标相同。 */
            t.x = 2.0f;
            t.y = -1.0f;
            check_rc(catcher_send_touch(c, &t), CATCHER_ERR_NOT_STARTED,
                     "touch：越界坐标不算参数错误（库夹住它）");

            /* 🔴 CANCEL / CANCEL_ALL：除 size/event_type 外**所有字段都被对端忽略**
             * ⇒ 本库也**不校验**它们。一个用来收尾的取消动作，不该因为一个
             * 本来就不会被读的坐标值而失败（那样主机侧会留下卡住的触点）。 */
            t.event_type = CATCHER_TOUCH_CANCEL_ALL;
            t.x = make_nan();
            t.y = make_nan();
            check_rc(catcher_send_touch(c, &t), CATCHER_ERR_NOT_STARTED,
                     "touch：CANCEL_ALL 不因 NaN 坐标被拒（那些字段被忽略）");

            t.event_type = CATCHER_TOUCH_CANCEL;
            check_rc(catcher_send_touch(c, &t), CATCHER_ERR_NOT_STARTED,
                     "touch：CANCEL 同样不因 NaN 坐标被拒");

            /* 但 size / event_type 这两条**永远**要过 —— 它们是 ABI 契约本身。 */
            t.event_type = 0x7F;
            check_rc(catcher_send_touch(c, &t), CATCHER_ERR_INVALID_ARG,
                     "touch：CANCEL_ALL 之外仍要校验 event_type");
            t.size = sizeof(t) - 1;
            t.event_type = CATCHER_TOUCH_CANCEL_ALL;
            check_rc(catcher_send_touch(c, &t), CATCHER_ERR_INVALID_ARG,
                     "touch：CANCEL_ALL 也要过 size 校验");
        }

        /* 文本 API（catcher_send_text）：参数校验先于门控（同手柄）。 */
        {
            check_rc(catcher_send_text(NULL, "x", 1), CATCHER_ERR_INVALID_ARG,
                     "text：客户端为 NULL");
            check_rc(catcher_send_text(c, "x", CATCHER_TEXT_MAX_BYTES + 1),
                     CATCHER_ERR_INVALID_ARG, "text：len 超过上限");
            check_rc(catcher_send_text(c, NULL, 1), CATCHER_ERR_INVALID_ARG,
                     "text：len>0 但 utf8 为 NULL");

            /* 非法 UTF-8：截断、过长编码、代理项、超范围、孤立续字节 */
            check_rc(catcher_send_text(c, "\xE4\xB8", 2),
                     CATCHER_ERR_INVALID_ARG, "text：截断的三字节序列");
            check_rc(catcher_send_text(c, "\xC0\x80", 2),
                     CATCHER_ERR_INVALID_ARG, "text：过长编码 C0 80");
            check_rc(catcher_send_text(c, "\xE0\x80\x80", 3),
                     CATCHER_ERR_INVALID_ARG, "text：过长三字节 E0 80 80");
            check_rc(catcher_send_text(c, "\xED\xA0\x80", 3),
                     CATCHER_ERR_INVALID_ARG, "text：UTF-16 代理项 ED A0 80");
            check_rc(catcher_send_text(c, "\xED\xBF\xBF", 3),
                     CATCHER_ERR_INVALID_ARG, "text：代理项末端 ED BF BF");
            check_rc(catcher_send_text(c, "\xF4\x90\x80\x80", 4),
                     CATCHER_ERR_INVALID_ARG, "text：超过 U+10FFFF");
            check_rc(catcher_send_text(c, "\xF0\x80\x80\x80", 4),
                     CATCHER_ERR_INVALID_ARG, "text：过长四字节 F0 80 80 80");
            check_rc(catcher_send_text(c, "\x80", 1),
                     CATCHER_ERR_INVALID_ARG, "text：孤立续字节");
            check_rc(catcher_send_text(c, "\xFF", 1),
                     CATCHER_ERR_INVALID_ARG, "text：0xFF 不是合法首字节");

            /* 合法 1/2/3/4 字节与混合串通过参数校验，未 start ⇒ NOT_STARTED */
            check_rc(catcher_send_text(c, "A", 1), CATCHER_ERR_NOT_STARTED,
                     "text：1 字节 ASCII 合法但未 start");
            check_rc(catcher_send_text(c, "\xC2\xA2", 2), CATCHER_ERR_NOT_STARTED,
                     "text：2 字节（U+00A2）合法但未 start");
            check_rc(catcher_send_text(c, "\xE4\xB8\xAD", 3), CATCHER_ERR_NOT_STARTED,
                     "text：3 字节（中）合法但未 start");
            check_rc(catcher_send_text(c, "\xF0\x9F\x98\x80", 4), CATCHER_ERR_NOT_STARTED,
                     "text：4 字节（emoji）合法但未 start");
            check_rc(catcher_send_text(c, "A\xC2\xA2\xE4\xB8\xAD\xF0\x9F\x98\x80", 10),
                     CATCHER_ERR_NOT_STARTED, "text：混合串合法但未 start");

            /* 门控先于空串：未 start 时 utf8=NULL,len=0 也报 NOT_STARTED */
            check_rc(catcher_send_text(c, NULL, 0), CATCHER_ERR_NOT_STARTED,
                     "text：utf8=NULL,len=0 未 start ⇒ NOT_STARTED（门控先于空串）");
            check_rc(catcher_send_text(c, "x", 0), CATCHER_ERR_NOT_STARTED,
                     "text：非空指针 len=0 未 start ⇒ NOT_STARTED");
        }

        /* ── 6. 其它入口的 NULL / size 处置 ───────────────────────────── */
        check_rc(catcher_set_input(NULL, CATCHER_INPUT_NONE), CATCHER_ERR_INVALID_ARG,
                 "catcher_set_input：客户端为 NULL");
        check_rc(catcher_set_input(c, CATCHER_INPUT_NONE), CATCHER_OK,
                 "catcher_set_input：未 start 也能设置（它是配置，不是动作）");
        check_rc(catcher_start(NULL), CATCHER_ERR_INVALID_ARG, "catcher_start：客户端为 NULL");
        check_rc(catcher_stop(NULL), CATCHER_ERR_INVALID_ARG, "catcher_stop：客户端为 NULL");
        check_rc(catcher_stop(c), CATCHER_ERR_NOT_STARTED, "catcher_stop：没 start 过");
        check_rc(catcher_destroy(NULL), CATCHER_ERR_INVALID_ARG, "catcher_destroy：客户端为 NULL");

        {
            catcher_stats_t st;
            memset(&st, 0xAB, sizeof(st));
            st.size = sizeof(st) - 1;
            check_rc(catcher_get_stats(c, &st), CATCHER_ERR_INVALID_ARG,
                     "catcher_get_stats：size 比 sizeof 小 1");
            /* 👆 判据沿用 nat_traverse 的 api_contract：被拒的调用**不能**
             *    往调用方的结构体里写东西（写了就是踩了别人的内存）。 */
            check(st.received_frames == 0xABABABABABABABABULL,
                  "被拒的 catcher_get_stats 不写调用方的结构体");

            st.size = sizeof(st);
            check_rc(catcher_get_stats(c, &st), CATCHER_OK, "catcher_get_stats：正常路径");
            check(st.size == sizeof(st), "catcher_get_stats 回写 size");
            check(st.rtt_ms == 0,
                  "未 start 时 rtt_ms = 0（按 catcher.h 的约定：0 = 尚不可用）");

            check_rc(catcher_get_stats(c, NULL), CATCHER_ERR_INVALID_ARG,
                     "catcher_get_stats：out 为 NULL");
            check_rc(catcher_get_stats(NULL, &st), CATCHER_ERR_INVALID_ARG,
                     "catcher_get_stats：客户端为 NULL");
        }

        /* ── 6.1 catcher_get_video_info（2026-10-10 新增）───────────────────── */
        {
            catcher_video_info_t vi;
            memset(&vi, 0xAB, sizeof(vi));
            vi.size = sizeof(vi) - 1;
            check_rc(catcher_get_video_info(c, &vi), CATCHER_ERR_INVALID_ARG,
                     "catcher_get_video_info：size 比 sizeof 小 1");
            check(vi.hardware_decode == 0xABABABAB,
                  "被拒的 catcher_get_video_info 不写调用方的结构体");

            vi.size = sizeof(vi);
            check_rc(catcher_get_video_info(c, &vi), CATCHER_OK,
                     "catcher_get_video_info：正常路径");
            check(vi.size == sizeof(vi), "catcher_get_video_info 回写 size");
            /* 未 start ⇒ 解码器还没建。口径与 rtt_ms 的「0 = 尚不可用」一致：
             * **不是**一个"软解"的读数 —— 把它读成软解是本字段最容易犯的错。 */
            check(vi.hardware_decode == 0,
                  "未 start 时 hardware_decode = 0（尚不可用，不是软解）");

            check_rc(catcher_get_video_info(c, NULL), CATCHER_ERR_INVALID_ARG,
                     "catcher_get_video_info：out 为 NULL");
            check_rc(catcher_get_video_info(NULL, &vi), CATCHER_ERR_INVALID_ARG,
                     "catcher_get_video_info：客户端为 NULL");
        }

        /* ── 6.1b catcher_get_stream_stats（2026-11-16 新增）─────────────────── */
        {
            catcher_stream_stats_t ss;
            memset(&ss, 0xAB, sizeof(ss));
            ss.size = sizeof(ss) - 1;
            check_rc(catcher_get_stream_stats(c, &ss), CATCHER_ERR_INVALID_ARG,
                     "catcher_get_stream_stats：size 比 sizeof 小 1");
            check(ss.width == 0xABABABAB,
                  "被拒的 catcher_get_stream_stats 不写调用方的结构体（width）");
            check(ss.video_bytes == 0xABABABABABABABABULL,
                  "被拒的 catcher_get_stream_stats 不写调用方的结构体（video_bytes）");

            ss.size = sizeof(ss);
            check_rc(catcher_get_stream_stats(c, &ss), CATCHER_OK,
                     "catcher_get_stream_stats：正常路径");
            check(ss.size == sizeof(ss), "catcher_get_stream_stats 回写 size");
            check(ss.width == 0 && ss.height == 0 && ss.fps == 0 &&
                      ss.video_format == 0,
                  "未 start 时协商参数全为 0（尚未协商，不是 0x0@0）");
            check(ss.video_bytes == 0 && ss.decode_seconds == 0.0,
                  "未 start 时原始计数器为 0");

            check_rc(catcher_get_stream_stats(c, NULL), CATCHER_ERR_INVALID_ARG,
                     "catcher_get_stream_stats：out 为 NULL");
            check_rc(catcher_get_stream_stats(NULL, &ss), CATCHER_ERR_INVALID_ARG,
                     "catcher_get_stream_stats：客户端为 NULL");
        }

        /* ── 6.2 三个回调 setter 在 start 之前都要能用 ───────────────────────
         * ⚠️ **只覆盖了 pre-start 这一半**：`start` 之后必须返回
         *    `CATCHER_ERR_ALREADY_STARTED` 的那一半，本用例**走不到** ——
         *    它不起会话（要真协调器 + 真主机，见文件头"不测什么"）。
         *    这三条断言在这里的价值是钉住"NULL 检查还在"这类回归。 */
        check_rc(catcher_set_video_cb(c, NULL, NULL), CATCHER_OK,
                 "catcher_set_video_cb：start 之前可用");
        check_rc(catcher_set_audio_cb(c, NULL, NULL), CATCHER_OK,
                 "catcher_set_audio_cb：start 之前可用");
        check_rc(catcher_set_event_cb(c, NULL, NULL), CATCHER_OK,
                 "catcher_set_event_cb：start 之前可用（2026-10-10 起与上面两条同规格）");
        check_rc(catcher_set_event_cb(NULL, NULL, NULL), CATCHER_ERR_INVALID_ARG,
                 "catcher_set_event_cb：客户端为 NULL");

        check_rc(catcher_destroy(c), CATCHER_OK, "catcher_destroy：正常路径");
    }

    /* ── 7. 一条**未使用**的公开枚举值的守卫 ────────────────────────────
     * `CATCHER_INPUT_TOUCH` 等四个位必须互不相同 —— 它们是被 OR 起来用的，
     * 撞位会让"开触摸"顺带把别的东西也打开。 */
    check(CATCHER_INPUT_NONE == 0, "CATCHER_INPUT_NONE 必须是 0（结构体零初始化 = 全关）");
    {
        const uint32_t bits = CATCHER_INPUT_KEYBOARD | CATCHER_INPUT_MOUSE |
                              CATCHER_INPUT_GAMEPAD  | CATCHER_INPUT_TOUCH;
        check(bits == (1u | 2u | 4u | 8u), "四个输入类别位互不重叠");
    }
    check(CATCHER_ACTION_RELEASE == 0, "CATCHER_ACTION_RELEASE 是 0");

    if (g_failures == 0) {
        printf("catcher_api_contract: 全部通过\n");
    }
    else {
        printf("\n%d 个 FAIL\n", g_failures);
    }
    return g_failures == 0 ? 0 : 1;
}
