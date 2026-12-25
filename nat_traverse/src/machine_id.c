/*
 * machine_id.c - Hardware fingerprint generation
 *
 * 无盘平台指纹**契约**的 C 端对等实现（《跨项目接口对齐》§3.4）：
 *
 *   fingerprint = sha256("<system_uuid>|<board_serial>|<mac1>,<mac2>,...")[:32]
 *
 * 对端实现：diskless-system/agent-host/identity.py
 *
 * 两边必须**逐位一致**：平台以 hardware_fingerprint 为 join key 绑定 host_id，
 * 我方用同一个值注册。对不上时的表现是"机器永远绑不上"，且日志里什么都没有
 * —— 这正是本项目反复出现的 silent degradation 模式（见 D17）。
 *
 * ⚠️ 改动本文件任何一个分量、任何一处过滤规则，都必须在真机上重跑比对测试：
 *    同一台机上 pitcher 算出的值 == 平台 agent 上报的 hardware_fingerprint。
 */
#include "machine_id.h"
#include "nat_traverse_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <winsock2.h>
#include <iphlpapi.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "iphlpapi.lib")
#else
#include <sys/socket.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <unistd.h>
#ifdef __APPLE__
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#endif
#endif

/* ── SHA-256 using platform-native APIs ── */

#ifdef _WIN32
static int sha256_hash(const uint8_t *data, size_t len, uint8_t digest[32]) {
    BCRYPT_ALG_HANDLE hAlg = NULL;
    BCRYPT_HASH_HANDLE hHash = NULL;
    int ok = -1;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0)
        goto done;
    if (BCryptCreateHash(hAlg, &hHash, NULL, 0, NULL, 0, 0) != 0)
        goto done;
    if (BCryptHashData(hHash, (PUCHAR)data, (ULONG)len, 0) != 0)
        goto done;
    if (BCryptFinishHash(hHash, digest, 32, 0) != 0)
        goto done;
    ok = 0;
done:
    if (hHash) BCryptDestroyHash(hHash);
    if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}
#else
/* Minimal public-domain SHA-256 implementation for POSIX */
#include <stdint.h>

static uint32_t sha256_rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static uint32_t sha256_ch(uint32_t x, uint32_t y, uint32_t z) { return (x & y) ^ (~x & z); }
static uint32_t sha256_maj(uint32_t x, uint32_t y, uint32_t z) { return (x & y) ^ (x & z) ^ (y & z); }
static uint32_t sha256_bsig0(uint32_t x) { return sha256_rotr(x, 2) ^ sha256_rotr(x, 13) ^ sha256_rotr(x, 22); }
static uint32_t sha256_bsig1(uint32_t x) { return sha256_rotr(x, 6) ^ sha256_rotr(x, 11) ^ sha256_rotr(x, 25); }
static uint32_t sha256_ssig0(uint32_t x) { return sha256_rotr(x, 7) ^ sha256_rotr(x, 18) ^ (x >> 3); }
static uint32_t sha256_ssig1(uint32_t x) { return sha256_rotr(x, 17) ^ sha256_rotr(x, 19) ^ (x >> 10); }

static const uint32_t sha256_k[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cd3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

static void sha256_transform(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64], a, b, c, d, e, f, g, h, t1, t2;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((uint32_t)block[i*4] << 24) | ((uint32_t)block[i*4+1] << 16) |
               ((uint32_t)block[i*4+2] << 8) | (uint32_t)block[i*4+3];
    for (i = 16; i < 64; i++)
        w[i] = sha256_ssig1(w[i-2]) + w[i-7] + sha256_ssig0(w[i-15]) + w[i-16];
    a = state[0]; b = state[1]; c = state[2]; d = state[3];
    e = state[4]; f = state[5]; g = state[6]; h = state[7];
    for (i = 0; i < 64; i++) {
        t1 = h + sha256_bsig1(e) + sha256_ch(e,f,g) + sha256_k[i] + w[i];
        t2 = sha256_bsig0(a) + sha256_maj(a,b,c);
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static int sha256_hash(const uint8_t *data, size_t len, uint8_t digest[32]) {
    uint32_t state[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                         0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    uint8_t block[64];
    size_t pos = 0, i;
    uint64_t bitlen = (uint64_t)len * 8;

    while (pos + 64 <= len) {
        sha256_transform(state, data + pos);
        pos += 64;
    }
    memset(block, 0, 64);
    memcpy(block, data + pos, len - pos);
    block[len - pos] = 0x80;
    if (len - pos >= 56) {
        sha256_transform(state, block);
        memset(block, 0, 64);
    }
    for (i = 0; i < 8; i++) {
        block[56 + i] = (uint8_t)(bitlen >> (56 - i * 8));
    }
    sha256_transform(state, block);
    for (i = 0; i < 8; i++) {
        digest[i*4]   = (uint8_t)(state[i] >> 24);
        digest[i*4+1] = (uint8_t)(state[i] >> 16);
        digest[i*4+2] = (uint8_t)(state[i] >> 8);
        digest[i*4+3] = (uint8_t)(state[i]);
    }
    return 0;
}
#endif

/* ══════════════════════════════════════════════════════════════════════════
 * 指纹分量采集
 *
 * 以下实现是 diskless-system/agent-host/identity.py 的逐条对照移植。
 * 每个函数上方标注了它在 Python 侧的对应物，便于改一边时同步另一边。
 * ══════════════════════════════════════════════════════════════════════════ */

/* 虚拟/非物理网卡名字特征（identity.py: _VIRTUAL_IF_HINTS）。
 * 注意：这是**子串**匹配，且列表本身是 ASCII —— 中文 Windows 上常见的
 * "本地连接* 1"/"以太网* 10"（Microsoft Wi-Fi Direct 虚拟适配器）**不命中**这里，
 * 它们靠 isup 判定被排除。改动本表会直接改变哪些 MAC 参与指纹。 */
static const char *const k_virtual_if_hints[] = {
    "loopback", "hyper-v", "vethernet", "virtualbox", "vmware", "virtual",
    "bluetooth", "tap-", "tun", "wireguard", "openvpn", "zerotier",
    "wan miniport", "wi-fi direct", "microsoft wi-fi", "npcap", "teredo",
    "isatap", "6to4", "docker", "br-", "veth",
};

static const char *const kWsChars = " \t\n\r\f\v";

static char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

/* ASCII 小写化到 out（UTF-8 多字节序列的高位字节不受影响）。 */
static void ascii_lower_copy(char *out, size_t out_len, const char *in) {
    size_t i = 0;
    if (out_len == 0) return;
    for (; in[i] && i + 1 < out_len; i++)
        out[i] = ascii_lower(in[i]);
    out[i] = '\0';
}

static const char *skip_ws(const char *s) {
    while (*s && strchr(kWsChars, *s)) s++;
    return s;
}

/* s 以 kw 开头（忽略大小写）⇒ 返回 kw 之后的指针；否则 NULL */
static const char *match_kw(const char *s, const char *kw) {
    size_t i;
    for (i = 0; kw[i]; i++) {
        if (ascii_lower(s[i]) != kw[i]) return NULL;
    }
    return s + i;
}

/* identity.py: _PLACEHOLDER_RE 的**全匹配**判定（输入须已小写化）。
 * 正则：^(to\s*be\s*filled.*|none|null|n/?a|not\s*specified|unknown|default\s*string|
 *        system\s*serial\s*number|filled\s*by\s*oem|o\.?e\.?m\.?|0+|f+|x+|\.+|-+)$ */
static int matches_placeholder_pattern(const char *s) {
    const char *p;
    size_t n = strlen(s), i;

    if (n == 0) return 0;

    /* to\s*be\s*filled.* —— 末尾 .* 使其成为前缀匹配 */
    if ((p = match_kw(s, "to")) != NULL) {
        p = skip_ws(p);
        if ((p = match_kw(p, "be")) != NULL) {
            p = skip_ws(p);
            if (match_kw(p, "filled") != NULL) return 1;
        }
    }
    if (strcmp(s, "none") == 0 || strcmp(s, "null") == 0 || strcmp(s, "na") == 0 ||
        strcmp(s, "n/a") == 0 || strcmp(s, "unknown") == 0)
        return 1;
    if ((p = match_kw(s, "not")) != NULL) {
        p = skip_ws(p);
        if (*p && strcmp(p, "specified") == 0) return 1;
    }
    if ((p = match_kw(s, "default")) != NULL) {
        p = skip_ws(p);
        if (*p && strcmp(p, "string") == 0) return 1;
    }
    if ((p = match_kw(s, "system")) != NULL) {
        p = skip_ws(p);
        if ((p = match_kw(p, "serial")) != NULL) {
            p = skip_ws(p);
            if (*p && strcmp(p, "number") == 0) return 1;
        }
    }
    if ((p = match_kw(s, "filled")) != NULL) {
        p = skip_ws(p);
        if ((p = match_kw(p, "by")) != NULL) {
            p = skip_ws(p);
            if (*p && strcmp(p, "oem") == 0) return 1;
        }
    }
    /* o\.?e\.?m\.?  —— 必须整串匹配，末尾可选 '.' */
    if (s[0] == 'o') {
        p = s + 1;
        if (*p == '.') p++;
        if (*p == 'e') {
            p++;
            if (*p == '.') p++;
            if (*p == 'm') {
                p++;
                if (*p == '.') p++;
                if (*p == '\0') return 1;
            }
        }
    }
    for (i = 0; i < n && s[i] == '0'; i++) {}
    if (i == n) return 1;
    for (i = 0; i < n && s[i] == 'f'; i++) {}
    if (i == n) return 1;
    for (i = 0; i < n && s[i] == 'x'; i++) {}
    if (i == n) return 1;
    for (i = 0; i < n && s[i] == '.'; i++) {}
    if (i == n) return 1;
    for (i = 0; i < n && s[i] == '-'; i++) {}
    if (i == n) return 1;

    return 0;
}

/* identity.py: is_placeholder()
 *
 * 比较前先剥分隔符再复判一次 —— 占位值形态很杂：
 * `FFFFFFFF-FFFF-...`（UUID 带横线）、`00:00:00:00:00:00`（MAC 带冒号）、裸串等，不归一就漏判。 */
static int is_placeholder(const char *value) {
    char lower[512];
    char compact[512];
    const char *v = value;
    size_t n, i, cn = 0;

    if (value == NULL) return 1;

    v = skip_ws(v);
    n = strlen(v);
    while (n > 0 && strchr(kWsChars, v[n - 1])) n--;
    while (n > 0 && *v == '.') { v++; n--; }
    while (n > 0 && v[n - 1] == '.') n--;

    if (n == 0) return 1;
    if (n >= sizeof(lower)) n = sizeof(lower) - 1;
    for (i = 0; i < n; i++) lower[i] = ascii_lower(v[i]);
    lower[n] = '\0';

    if (matches_placeholder_pattern(lower)) return 1;

    /* compact = re.sub(r"[\s:_.-]", "", v) */
    for (i = 0; i < n && cn + 1 < sizeof(compact); i++) {
        char c = lower[i];
        if (strchr(kWsChars, c) || c == ':' || c == '_' || c == '.' || c == '-') continue;
        compact[cn++] = c;
    }
    compact[cn] = '\0';

    return (cn > 0) && matches_placeholder_pattern(compact);
}

/* identity.py: is_physical_interface() */
static int is_physical_interface(const char *name) {
    char lower[512];
    size_t i;
    ascii_lower_copy(lower, sizeof(lower), name);
    for (i = 0; i < sizeof(k_virtual_if_hints) / sizeof(k_virtual_if_hints[0]); i++) {
        if (strstr(lower, k_virtual_if_hints[i]) != NULL) return 0;
    }
    return 1;
}

/* identity.py: _valid_mac() —— 恰好 6 组两位十六进制〔输入须已小写化〕且非全零。 */
static int is_valid_mac(const char *mac) {
    size_t i;
    for (i = 0; i < 17; i++) {
        if (i % 3 == 2) {
            if (mac[i] != ':') return 0;
        } else {
            char c = mac[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
        }
    }
    if (mac[17] != '\0') return 0;
    return strcmp(mac, "00:00:00:00:00:00") != 0;
}

#ifdef _WIN32

/* ── 有界地跑一条命令并取第一行（identity.py: _run）
 *
 * 与 Python 的对应关系：
 *   subprocess.run([...], timeout=10, check=False) → CreateProcess + 10s 截止
 *   FileNotFoundError                              → CreateProcess 失败（如 wmic 已被移除）
 *   returncode != 0 → None                         → 返回 -1
 *   stdout 首行，跳过 wmic 的列名行                 → 见下方 lines[0] 处理
 *
 * 用 CreateProcess 而非 _popen：不走 cmd.exe（避免引号/括号二次解析），
 * 且 CREATE_NO_WINDOW 不闪黑框。
 */
#define RUN_TIMEOUT_MS 10000

static int run_first_line(const char *cmdline, char *out, size_t out_len) {
    SECURITY_ATTRIBUTES sa;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    HANDLE hRead = NULL, hWrite = NULL, hNul = NULL;
    char *cmdbuf = NULL;
    char *buf = NULL;
    size_t cap = 0;
    DWORD exit_code = 0;
    DWORD deadline;
    int done = 0, failed = 0;

    if (!out || out_len == 0) return -1;
    out[0] = '\0';

    cmdbuf = (char *)malloc(strlen(cmdline) + 1);
    if (!cmdbuf) return -1;
    strcpy(cmdbuf, cmdline);

    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;

    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        free(cmdbuf);
        return -1;
    }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    hNul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, OPEN_EXISTING, 0, NULL);

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    si.hStdInput = hNul;

    memset(&pi, 0, sizeof(pi));
    if (!CreateProcessA(NULL, cmdbuf, NULL, NULL, TRUE,
                        CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        /* 命令不存在（如 Win11 24H2 已移除 wmic）—— 与 Python 的 FileNotFoundError 等价 */
        CloseHandle(hWrite);
        CloseHandle(hRead);
        if (hNul) CloseHandle(hNul);
        free(cmdbuf);
        return -1;
    }
    free(cmdbuf);
    CloseHandle(hWrite);
    if (hNul) CloseHandle(hNul);

    deadline = GetTickCount() + RUN_TIMEOUT_MS;
    while (!done) {
        DWORD avail = 0;
        if (PeekNamedPipe(hRead, NULL, 0, NULL, &avail, NULL) && avail > 0) {
            DWORD got = 0;
            char chunk[512];
            DWORD want = avail < sizeof(chunk) ? avail : (DWORD)sizeof(chunk);
            if (ReadFile(hRead, chunk, want, &got, NULL) && got > 0) {
                char *nb = (char *)realloc(buf, cap + got + 1);
                if (!nb) { failed = 1; break; }
                buf = nb;
                memcpy(buf + cap, chunk, got);
                cap += got;
                buf[cap] = '\0';
                continue;
            }
        }
        if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) {
            /* 进程已退出；把管道里剩下的读干净 */
            DWORD got = 0;
            char chunk[512];
            while (ReadFile(hRead, chunk, sizeof(chunk), &got, NULL) && got > 0) {
                char *nb = (char *)realloc(buf, cap + got + 1);
                if (!nb) { failed = 1; break; }
                buf = nb;
                memcpy(buf + cap, chunk, got);
                cap += got;
                buf[cap] = '\0';
            }
            done = 1;
            break;
        }
        if ((DWORD)GetTickCount() > deadline) {
            TerminateProcess(pi.hProcess, 1);
            failed = 1;
            break;
        }
    }

    if (!failed) {
        GetExitCodeProcess(pi.hProcess, &exit_code);
        if (exit_code != 0) failed = 1;
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(hRead);

    if (failed) {
        free(buf);
        return -1;
    }

    /* 取第一个非空行（identity.py: lines = [l.strip() for l in stdout.splitlines() if l.strip()]） */
    {
        char *line = buf;
        char *first = NULL;
        int first_is_header = 0;
        while (line && *line) {
            char *nl = strpbrk(line, "\r\n");
            char *end = nl ? nl : line + strlen(line);
            *end = '\0';
            while (*line == ' ' || *line == '\t') line++;
            {
                char *tail = line + strlen(line);
                while (tail > line && (tail[-1] == ' ' || tail[-1] == '\t')) *--tail = '\0';
            }
            if (*line) {
                if (first == NULL) {
                    first = line;
                    first_is_header = (_stricmp(line, "uuid") == 0 ||
                                       _stricmp(line, "serialnumber") == 0);
                } else {
                    /* 第二行：若首行是 wmic 列名，则丢弃首行改用本行 */
                    if (first_is_header) first = line;
                    break;
                }
            }
            if (!nl) break;
            line = nl + 1;
            if (first && !first_is_header) break;
        }
        if (first == NULL) {
            free(buf);
            return -1; /* 输出为空（命令可用但没给值） */
        }
        snprintf(out, out_len, "%s", first);
    }

    free(buf);
    return 0;
}

/* identity.py: _read_windows_field() —— 先 wmic，失败再回退 PowerShell CIM。
 *
 * 为什么必须回退：Windows 11 24H2 起 wmic 改为"按需功能"默认不装，
 * 只调 wmic 会取不到值 ⇒ 指纹**静默**退化为纯 MAC（平台侧 2026-09-11 真机踩过）。
 * Get-CimInstance 是官方替代，读的是同一批固件 SMBIOS 表。 */
static int read_windows_field(const char *wmic_cmd, const char *cim_class,
                              const char *cim_prop, char *out, size_t out_len) {
    char cmd[512];
    char raw[512];

    out[0] = '\0';

    if (run_first_line(wmic_cmd, raw, sizeof(raw)) == 0 && raw[0]) {
        snprintf(out, out_len, "%s", raw);
        return 0;
    }

    snprintf(cmd, sizeof(cmd),
             "powershell.exe -NoProfile -NonInteractive -Command "
             "\"(Get-CimInstance %s).%s\"",
             cim_class, cim_prop);
    if (run_first_line(cmd, raw, sizeof(raw)) == 0 && raw[0]) {
        snprintf(out, out_len, "%s", raw);
        return 0;
    }
    return -1;
}

/* identity.py: collect_mac_addresses() —— 全部物理网卡 MAC，去重后**排序**、小写冒号分隔。
 *
 * 排序是必须的：NIC 枚举顺序随 BIOS 设置/驱动/插槽变化，不排序同一台机会算出不同指纹。
 */
static int collect_macs_sorted(char *out, size_t out_len) {
    IP_ADAPTER_ADDRESSES *adapters = NULL;
    ULONG size = 0;
    DWORD ret;
    char macs[64][18];
    size_t count = 0, i, j;
    char *w;

    if (!out || out_len == 0) return -1;
    out[0] = '\0';

    ret = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_PREFIX, NULL, NULL, &size);
    if (ret != ERROR_BUFFER_OVERFLOW || size == 0) return -1;

    adapters = (IP_ADAPTER_ADDRESSES *)malloc(size);
    if (!adapters) return -1;

    ret = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_PREFIX, NULL, adapters, &size);
    if (ret != NO_ERROR) {
        free(adapters);
        return -1;
    }

    for (IP_ADAPTER_ADDRESSES *a = adapters; a != NULL; a = a->Next) {
        char name[512];
        char mac[18];

        /* Python: if_stats[name].isup —— 网卡未启用则不计入。
         * 这一条在实际机器上承担了大部分过滤工作（中文 Windows 上
         * 虚拟适配器名字不含英文特征串，靠名字过滤挡不住）。 */
        if (a->OperStatus != IfOperStatusUp) continue;

        if (a->FriendlyName == NULL) continue;
        if (WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1,
                                name, sizeof(name), NULL, NULL) == 0)
            continue;

        if (!is_physical_interface(name)) continue;

        /* Python: _valid_mac 要求恰好 6 组 ⇒ 只认 6 字节物理地址 */
        if (a->PhysicalAddressLength != 6) continue;

        for (i = 0; i < 6; i++) {
            static const char hex[] = "0123456789abcdef";
            mac[i * 3 + 0] = hex[(a->PhysicalAddress[i] >> 4) & 0x0F];
            mac[i * 3 + 1] = hex[a->PhysicalAddress[i] & 0x0F];
            mac[i * 3 + 2] = (i == 5) ? '\0' : ':';
        }
        if (!is_valid_mac(mac)) continue;

        /* 去重（Python 用 set） */
        for (j = 0; j < count; j++) {
            if (strcmp(macs[j], mac) == 0) break;
        }
        if (j < count) continue;

        if (count >= sizeof(macs) / sizeof(macs[0])) continue;
        snprintf(macs[count], sizeof(macs[count]), "%s", mac);
        count++;
    }

    free(adapters);

    /* 排序（Python: sorted(set(macs))，等长小写十六进制串 ⇒ 与字节序一致） */
    for (i = 1; i < count; i++) {
        char key[18];
        snprintf(key, sizeof(key), "%s", macs[i]);
        j = i;
        while (j > 0 && strcmp(macs[j - 1], key) > 0) {
            snprintf(macs[j], sizeof(macs[j]), "%s", macs[j - 1]);
            j--;
        }
        snprintf(macs[j], sizeof(macs[j]), "%s", key);
    }

    w = out;
    for (i = 0; i < count; i++) {
        int n = snprintf(w, (size_t)(out + out_len - w), "%s%s",
                         i ? "," : "", macs[i]);
        if (n < 0 || w + n >= out + out_len) break;
        w += n;
    }
    return 0;
}

/* identity.py: _fingerprint_from() 的前两个分量 —— uuid 与 board_serial，
 * 各自过滤占位值后返回；无可用值则返回空串。 */
static void collect_smbios_components(char *uuid_out, size_t uuid_len,
                                      char *serial_out, size_t serial_len) {
    char raw[512];

    uuid_out[0] = '\0';
    serial_out[0] = '\0';

    if (read_windows_field("wmic csproduct get uuid",
                           "Win32_ComputerSystemProduct", "UUID",
                           raw, sizeof(raw)) == 0) {
        if (!is_placeholder(raw)) snprintf(uuid_out, uuid_len, "%s", raw);
    }

    if (read_windows_field("wmic baseboard get serialnumber",
                           "Win32_BaseBoard", "SerialNumber",
                           raw, sizeof(raw)) == 0) {
        if (!is_placeholder(raw)) snprintf(serial_out, serial_len, "%s", raw);
    }
}

/* 组装指纹原像（identity.py: _fingerprint_from 的 blob 部分）：
 *   "<uuid>|<serial>|<mac1>,<mac2>,..."
 * 三分量全空时追加哨兵 "no-hardware-identity"（**仍是确定值**，绝不引入随机）。 */
static int build_hw_blob(char *buf, size_t buf_len) {
    char uuid[512];
    char serial[512];
    char macs[1280];

    collect_smbios_components(uuid, sizeof(uuid), serial, sizeof(serial));
    if (collect_macs_sorted(macs, sizeof(macs)) != 0) macs[0] = '\0';

    if (!uuid[0] && !serial[0] && !macs[0]) {
        snprintf(buf, buf_len, "%s|%s|%s|no-hardware-identity", uuid, serial, macs);
    } else {
        snprintf(buf, buf_len, "%s|%s|%s", uuid, serial, macs);
    }
    return 0;
}

#else /* !_WIN32 */

#ifdef __APPLE__

/* Apple 分支（2026-12-25）：macOS 没有 /etc/machine-id，退回 "en0" 会让所有 Mac
 * 撞同一个 client_id。按以下顺序取一个**唯一且稳定**的值：
 *   1. IOKit IOPlatformUUID（硬件派生，每次现算不落盘）；
 *   2. 失败时生成 32 位 hex（UUIDv4 位型），持久化到
 *      ~/Library/Application Support/TerryStudio/catcher/client_id（0600，原子 rename）；
 *   3. 连文件都读写不了时，用本进程随机值并打 WARN（不静默复用 en0）。
 *
 * 测试钩子（仅测试使用，不在公开头暴露）：
 *   CATCHER_MACHINE_ID_TEST_FALLBACK=1   跳过 IOKit，强制走回退分支
 *   CATCHER_MACHINE_ID_TEST_PATH=<path>  覆盖回退文件路径（便于隔离）
 */

static int apple_hex32(const char *s) {
    if (!s || strlen(s) != 32) return 0;
    for (int i = 0; i < 32; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
    }
    return 1;
}

static void apple_gen_hex32(char out[33]) {
    static const char hex[] = "0123456789abcdef";
    uint8_t b[16];
    arc4random_buf(b, sizeof(b));
    /* UUIDv4 位型：仅为了可读/可辨，不改变随机性。 */
    b[6] = (uint8_t)((b[6] & 0x0F) | 0x40);
    b[8] = (uint8_t)((b[8] & 0x3F) | 0x80);
    for (int i = 0; i < 16; i++) {
        out[i * 2]     = hex[b[i] >> 4];
        out[i * 2 + 1] = hex[b[i] & 0x0F];
    }
    out[32] = '\0';
}

static int apple_mkdir_p(const char *path) {
    char tmp[1024];
    if (!path || strlen(path) >= sizeof(tmp)) return -1;
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int apple_parent_dir(char *dir, size_t dir_len, const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) { dir[0] = '\0'; return -1; }
    size_t n = (size_t)(slash - path);
    if (n == 0) n = 1; /* "/file" */
    if (n >= dir_len) return -1;
    memcpy(dir, path, n);
    dir[n] = '\0';
    return 0;
}

static int apple_read_id_file(const char *path, char out[33]) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char buf[128];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                     buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
        n--;
    }
    if (n != 32) return -1;
    buf[32] = '\0';
    if (!apple_hex32(buf)) return -1;
    memcpy(out, buf, 33);
    return 0;
}

static int apple_write_id_file(const char *path, const char id[33]) {
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    char line[34];
    memcpy(line, id, 32);
    line[32] = '\n';
    line[33] = '\0';
    ssize_t wr = write(fd, line, 33);
    if (wr == 33) (void)fsync(fd);
    close(fd);
    if (wr != 33) { unlink(tmp); return -1; }
    chmod(tmp, 0600);
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

static int apple_platform_uuid(char *out, size_t out_len) {
    io_service_t service = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("IOPlatformExpertDevice"));
    if (!service) return -1;
    CFTypeRef value = IORegistryEntryCreateCFProperty(
        service, CFSTR("IOPlatformUUID"), kCFAllocatorDefault, 0);
    IOObjectRelease(service);
    if (!value) return -1;
    if (CFGetTypeID(value) != CFStringGetTypeID()) { CFRelease(value); return -1; }
    char buf[128];
    buf[0] = '\0';
    Boolean ok = CFStringGetCString((CFStringRef)value, buf, sizeof(buf),
                                    kCFStringEncodingUTF8);
    CFRelease(value);
    if (!ok || buf[0] == '\0') return -1;
    snprintf(out, out_len, "%s", buf);
    return 0;
}

static void apple_client_id_path(char *path, size_t path_len) {
    const char *override_path = getenv("CATCHER_MACHINE_ID_TEST_PATH");
    if (override_path && override_path[0]) {
        snprintf(path, path_len, "%s", override_path);
        return;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = "/tmp";
    snprintf(path, path_len, "%s/Library/Application Support/TerryStudio/catcher/client_id",
             home);
}

static int build_hw_blob(char *buf, size_t buf_len) {
    const char *force_fallback = getenv("CATCHER_MACHINE_ID_TEST_FALLBACK");
    char uuid[128];
    if (!(force_fallback && force_fallback[0] == '1') &&
        apple_platform_uuid(uuid, sizeof(uuid)) == 0) {
        snprintf(buf, buf_len, "apple|%s", uuid);
        return 0;
    }

    char path[1024];
    char dir[1024];
    char id[33];
    apple_client_id_path(path, sizeof(path));

    if (apple_read_id_file(path, id) == 0) {
        snprintf(buf, buf_len, "apple-fallback|%s", id);
        return 0;
    }

    apple_gen_hex32(id);
    int persisted = 0;
    if (apple_parent_dir(dir, sizeof(dir), path) == 0 &&
        apple_mkdir_p(dir) == 0 &&
        apple_write_id_file(path, id) == 0) {
        persisted = 1;
    } else if (apple_read_id_file(path, id) == 0) {
        /* 另一个进程可能刚写好；以文件为准 */
        persisted = 1;
    }
    if (!persisted) {
        NT_LOG("machine_id: macOS client_id 文件不可读/不可写（%s），使用本进程随机值"
               "（不唯一，请检查应用支持目录权限）", path);
        apple_gen_hex32(id);
    }
    snprintf(buf, buf_len, "apple-fallback|%s", id);
    return 0;
}

#else /* !__APPLE__ */

/* POSIX 分支：**未与平台契约对齐**（无盘平台为 Windows-only，此处仅保证确定性）。
 * 采集失败返回 -1，由调用方显式失败 —— 不再退回随机串。 */
static int collect_hw_attrs(char *buf, size_t buf_len) {
    size_t total = 0;
    buf[0] = '\0';

    /* 1. /etc/machine-id (systemd) or /var/lib/dbus/machine-id */
    FILE *f = fopen("/etc/machine-id", "r");
    if (!f) f = fopen("/var/lib/dbus/machine-id", "r");
    if (f) {
        size_t n = fread(buf, 1, buf_len - 2, f);
        fclose(f);
        if (n > 0) {
            /* Strip trailing newline */
            while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r')) n--;
            total = n;
            buf[total++] = '|';
        }
    }

    /* 2. First non-loopback interface name via getifaddrs */
    struct ifaddrs *ifaddr;
    if (getifaddrs(&ifaddr) == 0) {
        for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET &&
                !(ifa->ifa_flags & IFF_LOOPBACK) && (ifa->ifa_flags & IFF_UP)) {
                size_t n = strlen(ifa->ifa_name);
                if (total + n < buf_len) {
                    memcpy(buf + total, ifa->ifa_name, n);
                    total += n;
                }
                break;
            }
        }
        freeifaddrs(ifaddr);
    }

    buf[total] = '\0';
    return (total > 0) ? 0 : -1;
}

static int build_hw_blob(char *buf, size_t buf_len) {
    return collect_hw_attrs(buf, buf_len);
}

#endif /* !__APPLE__ */
#endif /* _WIN32 */

/* ── Public API ── */

/* 暴露指纹原像，供跨项目比对测试（tests/test_machine_id.c）。
 *
 * 为什么需要：指纹不一致时，只看最终 32 位十六进制无法定位是 uuid、serial
 * 还是 MAC 集合出了偏差。而"两边各自以为一致"正是本项目反复出现的失败模式，
 * 所以比对测试必须能直接对照分量。 */
void nt_machine_id_dump_blob(char *out, size_t out_len) {
    if (!out || out_len == 0) return;
    out[0] = '\0';
    build_hw_blob(out, out_len);
}

int nt_machine_id_get_or_create(char *out, size_t out_len) {
    char blob[2048];
    uint8_t digest[32];
    int i;

    if (!out || out_len < 33) return -1;

    /* 每次现算，不落盘缓存 —— 与平台 agent 行为一致。
     *
     * 无盘架构下"配置文件"是雷区：agent 二进制 baked 进 golden、全机共用一份，
     * 靠缓存记住身份会让所有克隆机自称同一台（identity.py 头部已就此专门说明）。
     * 算法是确定性派生，缓存不带来正确性收益；且旧版本（MachineGuid 算法）
     * 留下的缓存会让本函数永远返回错误的历史值。 */
    if (build_hw_blob(blob, sizeof(blob)) != 0) {
        NT_LOG("machine_id: hardware probe failed, refusing to fabricate a random identity");
        return -1;
    }

    sha256_hash((const uint8_t *)blob, strlen(blob), digest);

    for (i = 0; i < 16; i++) {
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    }
    out[32] = '\0';

    return 0;
}
