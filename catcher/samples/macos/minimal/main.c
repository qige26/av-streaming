/*
 * catcher-sample — macOS 最小骨架（只链 catcher_ui；开窗一路）
 *
 * 用法：catcher-sample --coordinator ws://<地址>:<端口> [--host <machine_id>] [--seconds N]
 * 七步：填配置 → 装回调 → create → start → run（主线程事件循环）→ stop → destroy。
 */
#include "catcher_ui.h"
#include "catcher_ui_macos.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void usage(const char* argv0)
{
    printf("用法：%s --coordinator ws://<地址>:<端口> [--host <machine_id>] [--seconds N]\n", argv0);
    printf("  --host    不写 = 让协调器分配一台\n");
    printf("  --seconds 不写或 0 = 一直跑，直到关窗或 Ctrl+Option+Shift+Q\n");
}

static void on_event(catcher_ui_t* ui, const catcher_ui_event_t* ev, void* user)
{
    (void)user;
    switch (ev->kind) {
    case CATCHER_UI_EV_STARTED:
        printf("[sample] 会话已启动\n");
        break;
    case CATCHER_UI_EV_START_FAILED: {
        const int code = ev->data ? *(const int*)ev->data : 0;
        printf("[sample] 🔴 会话启动失败（%d）：%s\n", code, catcher_ui_strerror(code));
        catcher_ui_stop(ui);
        catcher_ui_request_quit(ui);
        break;
    }
    case CATCHER_UI_EV_DISCONNECTED: {
        const int code = ev->data ? *(const int*)ev->data : 0;
        printf("[sample] 已断开（errorCode=%d）\n", code);
        break;
    }
    case CATCHER_UI_EV_WINDOW_CLOSED:
        printf("[sample] 收到关闭请求，准备收工\n");
        catcher_ui_stop(ui);
        catcher_ui_request_quit(ui);
        break;
    case CATCHER_UI_EV_QUIT_REQUESTED:
        printf("[sample] 收到退出请求，准备收工\n");
        break;
    case CATCHER_UI_EV_AUDIO_FAILED:
        printf("[sample] 🔴 音频打不开：%s（画面不受影响）\n",
               ev->data ? (const char*)ev->data : "?");
        break;
    default:
        break;
    }
}

struct TimerArg {
    catcher_ui_t* ui;
    int seconds;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int cancel;
};
static void* timer_thread(void* p)
{
    struct TimerArg* a = (struct TimerArg*)p;
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += a->seconds;

    int fire = 0;
    pthread_mutex_lock(&a->mu);
    while (!a->cancel) {
        int rc = pthread_cond_timedwait(&a->cv, &a->mu, &deadline);
        if (rc == ETIMEDOUT) {
            if (!a->cancel) fire = 1;
            break;
        }
    }
    pthread_mutex_unlock(&a->mu);
    if (fire) catcher_ui_request_quit(a->ui);
    return NULL;
}

int main(int argc, char** argv)
{
    const char* coordinator = NULL;
    const char* host = NULL;
    int seconds = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
        else if (strcmp(argv[i], "--coordinator") == 0 && i + 1 < argc) coordinator = argv[++i];
        else if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) host = argv[++i];
        else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) seconds = atoi(argv[++i]);
        else {
            fprintf(stderr, "🔴 不认识的选项或缺少值：%s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }
    if (coordinator == NULL) {
        fprintf(stderr, "🔴 缺少 --coordinator\n");
        usage(argv[0]);
        return 2;
    }
    if (seconds < 0) {
        fprintf(stderr, "🔴 --seconds 不能为负\n");
        return 2;
    }

    catcher_config_t cc;
    memset(&cc, 0, sizeof(cc));
    cc.size = sizeof(cc);
    cc.coordinator_url = coordinator;
    cc.host_id = host;

    catcher_ui_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.size = sizeof(cfg);
    cfg.title = "catcher-sample";
    cfg.window_width = 1280;
    cfg.window_height = 720;
    cfg.window_x = INT32_MIN;
    cfg.window_y = INT32_MIN;
    cfg.client_config = &cc;

    catcher_ui_t* ui = NULL;
    int rc = catcher_ui_create(&cfg, &ui);
    if (rc != CATCHER_OK) {
        fprintf(stderr, "🔴 catcher_ui_create 失败：%s（%d）\n", catcher_ui_strerror(rc), rc);
        return 1;
    }
    catcher_ui_set_event_cb(ui, on_event, NULL);
    catcher_ui_start(ui);

    struct TimerArg targ;
    memset(&targ, 0, sizeof(targ));
    targ.ui = ui;
    targ.seconds = seconds;
    pthread_t th;
    int timer_started = 0;
    if (seconds > 0) {
        pthread_mutex_init(&targ.mu, NULL);
        pthread_cond_init(&targ.cv, NULL);
        if (pthread_create(&th, NULL, timer_thread, &targ) == 0) {
            timer_started = 1;
        }
        else {
            pthread_cond_destroy(&targ.cv);
            pthread_mutex_destroy(&targ.mu);
        }
    }

    catcher_ui_run(ui);
    if (timer_started) {
        pthread_mutex_lock(&targ.mu);
        targ.cancel = 1;
        pthread_cond_broadcast(&targ.cv);
        pthread_mutex_unlock(&targ.mu);
        pthread_join(th, NULL);
        pthread_cond_destroy(&targ.cv);
        pthread_mutex_destroy(&targ.mu);
    }
    catcher_ui_stop(ui);
    catcher_ui_destroy(ui);
    return 0;
}
