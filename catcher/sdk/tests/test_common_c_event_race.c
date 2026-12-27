/*
 * test_common_c_event_race.c — C2 POSIX PLT_EVENT 竞态门禁（2026-12-14）。
 *
 * 背景：N-R5 的 C2（上游 a84a69a）修的是 `PltSetEvent` / `PltClearEvent` /
 * `PltWaitForEvent` 在 POSIX 分支上的 mutex/cond 竞态。Windows 走 Win32
 * event，不编译这段代码，所以本用例**只进 Android/POSIX 构建**，不加入
 * PC 的 ctest。
 *
 * 判据：一个 waiter 与一个 setter 跑 ROUNDS 轮；setter 每轮 set 后必须看到
 * waiter 消费计数前进，否则说明唤醒丢失。整个进程挂 alarm 超时兜底 ——
 * 丢唤醒时 waiter 永远阻塞，退出码非 0 即 FAIL。
 *
 * 负向对照：把 Platform.c 里 PltSetEvent 的 mutex/signal 顺序改坏（或删掉
 * set/clear 的 mutex），在高轮数下会挂到 alarm；本文件不提供运行时开关，
 * 负向对照通过临时改源码/重编完成，不留在仓库。
 *
 * 运行：Android 真机（arm64）：
 *   adb push common-c-event-race-test /data/local/tmp/
 *   adb shell chmod +x /data/local/tmp/common-c-event-race-test
 *   adb shell /data/local/tmp/common-c-event-race-test
 */

#include "Limelight-internal.h"

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

#define ROUNDS 100000

static PLT_EVENT event;
static atomic_uint consumed;

static void on_alarm(int sig)
{
    static const char message[] = "FAIL C2 POSIX event race: timeout (lost wakeup)\n";

    (void)sig;
    write(STDOUT_FILENO, message, sizeof(message) - 1);
    _exit(1);
}

static void* waiter_thread(void* context)
{
    unsigned int i;

    (void)context;
    for (i = 0; i < ROUNDS; ++i) {
        PltWaitForEvent(&event);
        PltClearEvent(&event);
        atomic_store_explicit(&consumed, i + 1, memory_order_release);
    }
    return NULL;
}

static void* setter_thread(void* context)
{
    unsigned int i;

    (void)context;
    for (i = 0; i < ROUNDS; ++i) {
        PltSetEvent(&event);
        while (atomic_load_explicit(&consumed, memory_order_acquire) <= i) {
            sched_yield();
        }
    }
    return NULL;
}

int main(void)
{
    pthread_t waiter;
    pthread_t setter;
    int rc;

    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGALRM, on_alarm);
    // 100000 轮在慢速虚拟化 runner（尤其 Intel Mac VM）上可能超过 30s；只做死锁兜底。
    alarm(120);

    rc = PltCreateEvent(&event);
    if (rc != 0) {
        fprintf(stderr, "FAIL C2: PltCreateEvent failed (%d)\n", rc);
        return 2;
    }

    rc = pthread_create(&waiter, NULL, waiter_thread, NULL);
    if (rc != 0) {
        fprintf(stderr, "FAIL C2: pthread_create(waiter) failed (%d)\n", rc);
        return 2;
    }
    rc = pthread_create(&setter, NULL, setter_thread, NULL);
    if (rc != 0) {
        fprintf(stderr, "FAIL C2: pthread_create(setter) failed (%d)\n", rc);
        return 2;
    }

    pthread_join(setter, NULL);
    pthread_join(waiter, NULL);

    alarm(0);
    PltCloseEvent(&event);

    printf("C2 POSIX event race: %u rounds passed\n", (unsigned int)ROUNDS);
    return 0;
}
