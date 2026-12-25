/*
 * test_mac_machine_id.c — macOS client_id 稳定性/唯一性/回退路径测试
 *
 * 1) 正常路径（优先 IOKit；不可用时走持久化回退）：返回 32 位小写 hex，两次调用一致。
 * 2) 强制回退路径（CATCHER_MACHINE_ID_TEST_FALLBACK=1 + TEST_PATH）：
 *    首次生成并落盘，第二次读回一致；文件权限 0600；内容为 32 位 hex。
 */
#include "machine_id.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int is_hex32(const char* s)
{
    if (!s || strlen(s) != 32) return 0;
    for (int i = 0; i < 32; ++i) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
    }
    return 1;
}

int main(void)
{
    int fail = 0;
    char a[64] = {0}, b[64] = {0};

    if (nt_machine_id_get_or_create(a, sizeof(a)) != 0 || !is_hex32(a)) {
        printf("FAIL 正常路径返回非 32 位 hex: %s\n", a);
        ++fail;
    }
    if (nt_machine_id_get_or_create(b, sizeof(b)) != 0 || strcmp(a, b) != 0) {
        printf("FAIL 正常路径两次调用不一致: %s vs %s\n", a, b);
        ++fail;
    }

    char dir[] = "/tmp/catcher_machine_id_test_XXXXXX";
    if (mkdtemp(dir) == NULL) {
        printf("FAIL mkdtemp\n");
        return 1;
    }
    char path[256];
    snprintf(path, sizeof(path), "%s/client_id", dir);
    setenv("CATCHER_MACHINE_ID_TEST_FALLBACK", "1", 1);
    setenv("CATCHER_MACHINE_ID_TEST_PATH", path, 1);

    char f1[64] = {0}, f2[64] = {0};
    if (nt_machine_id_get_or_create(f1, sizeof(f1)) != 0 || !is_hex32(f1)) {
        printf("FAIL 回退路径返回非 32 位 hex: %s\n", f1);
        ++fail;
    }
    if (nt_machine_id_get_or_create(f2, sizeof(f2)) != 0 || strcmp(f1, f2) != 0) {
        printf("FAIL 回退路径两次调用不一致: %s vs %s\n", f1, f2);
        ++fail;
    }

    struct stat st;
    if (stat(path, &st) != 0) {
        printf("FAIL 回退文件未创建: %s\n", path);
        ++fail;
    }
    else {
        if ((st.st_mode & 0777) != 0600) {
            printf("FAIL 回退文件权限应为 0600，实际 %o\n", st.st_mode & 0777);
            ++fail;
        }
        FILE* f = fopen(path, "rb");
        char line[128] = {0};
        if (!f || fread(line, 1, sizeof(line) - 1, f) == 0) {
            printf("FAIL 回退文件不可读\n");
            ++fail;
        }
        else {
            while (strlen(line) > 0 && (line[strlen(line) - 1] == '\n' ||
                                        line[strlen(line) - 1] == '\r')) {
                line[strlen(line) - 1] = '\0';
            }
            if (!is_hex32(line)) {
                printf("FAIL 回退文件内容不是 32 位 hex: %s\n", line);
                ++fail;
            }
        }
        if (f) fclose(f);
    }

    unlink(path);
    rmdir(dir);
    if (fail == 0) {
        printf("PASS\n");
    }
    else {
        printf("FAILURES: %d\n", fail);
    }
    return fail == 0 ? 0 : 1;
}
