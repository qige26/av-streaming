/*
 * test_machine_id - 跨项目指纹契约比对（S5③）
 *
 * 契约：fingerprint == sha256("<uuid>|<serial>|<mac1>,<mac2>,...")[:32]
 * 对端：diskless-system/agent-host/identity.py
 *
 * 用法：
 *   test_machine_id                 打印本机指纹与分量（供与平台 agent 手工比对）
 *   test_machine_id <expected>      与期望值比对，一致退出 0，不一致退出 1
 *
 * 真机验收流程（每次改动 machine_id.c 或 identity.py 都要重跑）：
 *   1. 平台侧取基准（在 agent-host 下，需其 .venv 有 psutil）：
 *        .venv/Scripts/python.exe -c "import identity; print(identity.collect_identity()['fingerprint'])"
 *   2. 本机取我方值：
 *        build/tests/Release/test_machine_id
 *   3. 比对。不一致时看两边的 blob 分量，定位是 uuid / serial / MAC 集合哪一项偏差。
 */
#include "machine_id.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    char blob[2048];
    char fp[64];

    nt_machine_id_dump_blob(blob, sizeof(blob));

    if (nt_machine_id_get_or_create(fp, sizeof(fp)) != 0) {
        printf("[FAIL] 硬件取证失败，无法生成指纹（不会退回随机值）\n");
        return 1;
    }

    printf("blob        : %s\n", blob);
    printf("fingerprint : %s\n", fp);

    if (argc > 1) {
        if (strcmp(argv[1], fp) == 0) {
            printf("[PASS] 与期望值一致\n");
            return 0;
        }
        printf("[FAIL] 与期望值不一致\n");
        printf("       期望: %s\n", argv[1]);
        printf("       实际: %s\n", fp);
        return 1;
    }

    return 0;
}
