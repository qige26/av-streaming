/*
 * heartbeat.c - Independent heartbeat module (Phase B)
 *
 * Singleton heartbeat thread. Sends periodic heartbeats via the signaling
 * WebSocket connection using callback-injected data from the upper layer.
 * RTT is measured by registering a heartbeat_ack callback with the
 * signaling client and tracking send→ack round-trip time.
 */
#include "heartbeat.h"
#include "signaling_client.h"
#include "pal/pal.h"
#include "nat_traverse_internal.h"
#include <stdlib.h>
#include <string.h>

/* ── Module-level singleton state ── */

static struct {
    pal_thread_t      thread;
    pal_mutex_t       mutex;
    volatile int      running;
    nt_heartbeat_config_t config;
    char             *machine_id_copy;  /* strdup'd copy — survives caller stack */

    /* RTT measurement (written by ack callback from any recv thread) */
    volatile uint32_t rtt_ms;
    volatile int      rtt_pending;  /* 1 = waiting for ack */
} g_hb;

/* SB-08：`g_hb.mutex` 是**进程级单例**，只初始化一次、永不销毁。
 * 见 nt_heartbeat_stop() 里那段说明 —— 销毁它会让"收尾瞬间仍在 recv 的线程"
 * 有机会在已销毁的 mutex 上加锁（UB）。 */
static int g_hb_mutex_inited = 0;

/* ── RTT ack callback (called from signaling_client recv loops) ── */

static void on_heartbeat_ack(uint32_t rtt, void *user_data) {
    (void)user_data;
    pal_mutex_lock(&g_hb.mutex);
    g_hb.rtt_ms = rtt;
    g_hb.rtt_pending = 0;
    pal_mutex_unlock(&g_hb.mutex);
}

/* ── Heartbeat thread ── */

/* 睡眠分片粒度（ms）。见 hb_sleep_interruptible() 里那段说明。 */
#define HB_SLEEP_SLICE_MS 100

/*
 * 可中断的睡眠：分片睡，每片前后各看一次 running。
 *
 * 🔴 **不能直接 `pal_sleep_ms(interval)`。** `nt_heartbeat_stop()` 只做两件事：
 *    置 `running = 0`、然后 `pal_thread_join`。整段睡满的话，join 必须等它把
 *    当前这一段睡完 —— 而 interval 默认 **10 s**，于是**每一次**会话收尾 /
 *    进程退出都被硬拖 0–10 s（均匀）。
 *
 *    2026-10-19 隔离实测（临时驱动直接链接 libnat_traverse.a 调 stop）：
 *      interval=10000，已睡 3000 ms → stop 阻塞 7000 ms
 *      interval=10000，已睡 8000 ms → stop 阻塞 2000 ms
 *      interval=10000，已睡 1000 ms → stop 阻塞 9000 ms
 *    逐点等于 `interval − 已睡时长`，即"等它睡完"。
 *
 *    两端都走这条路径（catcher 的 `teardown()`、pitcher 的
 *    `nat_server::shutdown()`），所以这条也是 pitcher 按 Ctrl+C 要等好几秒的
 *    主因之一。同日端到端实测（本机回环，本机协调器 + 两 demo）：
 *      · catcher 收尾整段 12.39 s → 3.32 s（其中这一段 9.07 s → 0.06 s）
 *      · pitcher 收尾（同一相位，D=41）9.53 s → 0.49 s；（D=45）5.20 s → 0.62 s
 *
 * 写法与本仓 `channel.c` 的 keepalive 线程同一套路（`keepalive_sleep_interruptible()`；
 * 2026-10-19 起也是 100 ms 一片并按实际流逝扣减，此前是 1 s 一片、收尾最多拖 1 s）。
 * 分片 100 ms ⇒ stop 最坏 ~100 ms，代价是每 100 ms 醒一次（可忽略）。
 *
 * 🔴 **按实际流逝时间扣减，不能按名义片长扣。** Windows 的 `Sleep(100)` 实际睡
 *    ~109 ms（系统计时器粒度 ~10 ms），按名义扣的话 100 片累积出 **~9% 的漂移**：
 *    实测按名义扣时 interval=10000 的首拍落在 +10938 ms；改成按实际流逝扣之后
 *    回到 +10000 / +1000 / +500（节拍实测见上面那份隔离驱动的输出）。
 *    不这么写的话，修完 stop 会顺手把心跳周期整体拉长 —— 那是**另一个**静默偏差。
 */
static void hb_sleep_interruptible(uint32_t ms) {
    uint32_t remaining = ms;
    while (remaining > 0 && g_hb.running) {
        uint32_t slice = (remaining > HB_SLEEP_SLICE_MS) ? HB_SLEEP_SLICE_MS : remaining;
        uint32_t before = pal_get_tick_ms();
        pal_sleep_ms(slice);
        /* 无符号相减对 32 位回绕是安全的（间隔远小于 49 天）。 */
        uint32_t slept = pal_get_tick_ms() - before;
        if (slept >= remaining) {
            break;   /* 睡够了（含被系统多睡掉的那部分） */
        }
        remaining -= slept;
    }
}

static void *heartbeat_thread_func(void *arg) {
    (void)arg;

    NT_LOG_INFO("heartbeat: thread started (interval=%ums)", g_hb.config.interval_ms);

    /* Wait initial interval before first heartbeat */
    hb_sleep_interruptible(g_hb.config.interval_ms);

    while (1) {
        /* Check running flag */
        pal_mutex_lock(&g_hb.mutex);
        if (!g_hb.running) {
            pal_mutex_unlock(&g_hb.mutex);
            break;
        }
        pal_mutex_unlock(&g_hb.mutex);

        /* Gather data via callbacks */
        const char *display_name = NULL;
        if (g_hb.config.get_display_name) {
            display_name = g_hb.config.get_display_name(g_hb.config.user_data);
        }

        const char *status = g_hb.config.get_status(g_hb.config.user_data);
        if (!status) status = "idle";

        float cpu = 0.0f, gpu = 0.0f, mem = 0.0f;
        if (g_hb.config.get_resources) {
            g_hb.config.get_resources(&cpu, &gpu, &mem, g_hb.config.user_data);
        }

        /* Build heartbeat struct */
        nt_heartbeat_t hb;
        memset(&hb, 0, sizeof(hb));
        hb.machine_id = g_hb.config.machine_id;
        hb.display_name = display_name;
        hb.status = status;
        hb.cpu_usage = cpu;
        hb.gpu_usage = gpu;
        hb.mem_usage = mem;

        /* Read latest RTT (cleared after each measurement) */
        pal_mutex_lock(&g_hb.mutex);
        int rtt = (int)g_hb.rtt_ms;
        pal_mutex_unlock(&g_hb.mutex);
        hb.network_rtt_ms = rtt;

        /* Mark send time for RTT measurement, then send */
        nt_signaling_mark_heartbeat_sent(g_hb.config.sig);
        nt_signaling_send_heartbeat(g_hb.config.sig, &hb);

        /* Sleep for the next interval */
        hb_sleep_interruptible(g_hb.config.interval_ms);
    }

    NT_LOG_INFO("heartbeat: thread exiting");
    return NULL;
}

/* ── Public API ── */

int nt_heartbeat_start(const nt_heartbeat_config_t *config) {
    if (!config || !config->sig || !config->machine_id || !config->get_status) {
        NT_LOG("heartbeat: invalid config");
        return -1;
    }

    /* Initialize mutex on first use (zero-init is invalid for CRITICAL_SECTION).
     * SB-08：只初始化一次、永不销毁 —— 重复 init 一个仍可能被 recv 线程持有的
     * mutex 同样是 UB，且 stop 不再 destroy（见 nt_heartbeat_stop）。 */
    if (!g_hb_mutex_inited) {
        pal_mutex_init(&g_hb.mutex);
        g_hb_mutex_inited = 1;
    }

    pal_mutex_lock(&g_hb.mutex);
    if (g_hb.running) {
        pal_mutex_unlock(&g_hb.mutex);
        NT_LOG("heartbeat: already running");
        return -1;
    }

    /* Free previous copy (if stop-then-start cycle) */
    free(g_hb.machine_id_copy);
    g_hb.machine_id_copy = NULL;

    g_hb.config = *config;
    if (g_hb.config.interval_ms == 0) {
        g_hb.config.interval_ms = 10000; /* default 10s */
    }

    /* Deep-copy machine_id so the pointer survives caller stack unwinding.
     * The config struct stores a const char* which would dangle if the
     * caller's string (e.g. a C++ std::string::c_str()) goes out of scope. */
    if (g_hb.config.machine_id) {
        size_t len = strlen(g_hb.config.machine_id) + 1;
        g_hb.machine_id_copy = (char *)malloc(len);
        if (g_hb.machine_id_copy) {
            memcpy(g_hb.machine_id_copy, g_hb.config.machine_id, len);
            g_hb.config.machine_id = g_hb.machine_id_copy;
        }
    }

    g_hb.rtt_ms = 0;
    g_hb.rtt_pending = 0;
    g_hb.running = 1;

    /* Register RTT callback with signaling client */
    nt_signaling_set_heartbeat_ack_callback(config->sig, on_heartbeat_ack, NULL);

    pal_mutex_unlock(&g_hb.mutex);

    /* Create the heartbeat thread */
    if (pal_thread_create(&g_hb.thread, heartbeat_thread_func, NULL) != 0) {
        g_hb.running = 0;
        NT_LOG("heartbeat: failed to create thread");
        return -1;
    }

    NT_LOG_INFO("heartbeat: started (machine=%s, interval=%ums)",
               config->machine_id, config->interval_ms);
    return 0;
}

void nt_heartbeat_stop(void) {
    /* Early return if never started — avoids touching uninitialized mutex */
    if (!g_hb.running) {
        return;
    }

    pal_mutex_lock(&g_hb.mutex);
    if (!g_hb.running) {
        pal_mutex_unlock(&g_hb.mutex);
        return;
    }
    g_hb.running = 0;
    pal_mutex_unlock(&g_hb.mutex);

    NT_LOG_INFO("heartbeat: stopping...");
    pal_thread_join(&g_hb.thread);

    /* T-06 + SB-08: unregister the RTT ack callback.
     * The callback (on_heartbeat_ack) locks g_hb.mutex.  A recv loop that gets
     * a heartbeat_ack while sig->heartbeat_send_time > 0 will call it — and it
     * may have already loaded the old pointer before this unregister runs.
     * Reachable in practice: pitcher shutdown() stops the heartbeat before it
     * joins the worker thread (nat_server.cpp), so recv is still running.
     *
     * T-06 only ordered the unregister before the destroy; that is not enough,
     * because the load/call is not synchronized with the store.  SB-08 closes
     * it by never destroying the mutex: it is a process-lifetime singleton
     * (initialized once in nt_heartbeat_start), so a late callback locks a
     * valid, unlocked mutex, writes rtt_ms/rtt_pending, and returns.  The
     * unregister is kept to stop new callbacks. */
    nt_signaling_set_heartbeat_ack_callback(g_hb.config.sig, NULL, NULL);

    free(g_hb.machine_id_copy);
    g_hb.machine_id_copy = NULL;
    g_hb.config.machine_id = NULL;
    NT_LOG_INFO("heartbeat: stopped");
}

int nt_heartbeat_is_running(void) {
    /* volatile read is sufficient for a simple status check */
    return g_hb.running;
}
