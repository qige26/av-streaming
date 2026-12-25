/*
 * mock_stun_server.h - 最小 STUN Binding 应答器夹具（仅用于单元测试）
 *
 * 🔴 **它存在的唯一理由**：`candidate.c` 的 NAT 类型判定要么去问一个真 STUN 服务器
 *   （`test_stun.c` 现在就是这么干的 —— 所以它标着"需要联网"），要么就**没法测**。
 *   而 T-16 这条缺陷恰恰只在"第二个 STUN 服务器没配"时现形，属于**离线可判**的纯逻辑 ——
 *   把它挂在公网 `stun.l.google.com` 上测，等于用不可控的外部状态去判一条本地逻辑。
 *   所以：在 127.0.0.1 上起一个只会回 Binding Success 的 UDP 端点。
 *
 * 范围（刻意不做的事）：
 *   - 不实现认证（MESSAGE-INTEGRITY / USERNAME / REALM）。libjuice 的
 *     `agent_verify_stun_binding` 只在报文**带** integrity 时才校验，不带就跳过
 *     （`agent.c:1353` / `:1259-1264`）—— 而我们这个端点就是"公网上的匿名 STUN 服务器"，
 *     本来就该裸回。
 *   - 不实现 TURN（Allocate / Refresh / ChannelBind / Data）。
 *   - 不实现 IPv6。只应答 IPv4 Binding Request。
 *   - **不做退避/重传**。每个新事务只答一次；重传（同 transaction id）不再回答，
 *     但**不会**被计入请求数 —— 见 mock_stun_request_count() 的口径。
 *
 * 应答里的 mapped 地址**是编造的**：固定返回 `203.0.113.7:<观测到的源端口>`。
 *   为什么不用观测到的源地址：那个地址是 127.0.0.1，等于本机回环候选，
 *   会让"是否真的采到了 srflx 候选"这件事取决于 libjuice 对回环 mapped 地址的处理
 *   （`agent_add_local_reflexive_candidate` 会拿它去和已有本地候选比对）。
 *   用 TEST-NET-3（RFC 5737 的文档用网段，语法是全局单播、实际不可路由）
 *   把两个问题彻底解耦：mapped 地址一定是"外网地址"，而且**可断言**。
 */
#ifndef MOCK_STUN_SERVER_H
#define MOCK_STUN_SERVER_H

#include <stddef.h>
#include <stdint.h>
#include "pal/pal.h"   /* pal_thread_t / pal_thread_join —— 测试已按此路径引用 src/ */

#ifdef __cplusplus
extern "C" {
#endif

/** 应答里编造的 mapped IP（TEST-NET-3）。用例可直接按这个字面量断言。 */
#define MOCK_STUN_MAPPED_IP "203.0.113.7"

typedef struct mock_stun_server mock_stun_server_t;

/**
 * 起一个 STUN 应答器，绑定 127.0.0.1 的一个临时端口，并在后台线程里循环应答。
 *
 * @param response_delay_ms  收到新事务后**故意**等这么久再回。
 *                           0 = 立刻回。并发用例靠它把竞争窗口撑开
 *                           （不然第一个采集可能在别人还没进临界区时就做完了）。
 * @param out_addr           出参：写成 "127.0.0.1:<端口>"，直接喂给
 *                           nt_config_t.stun_server / nt_stun_probe()。
 * @return 句柄；失败返回 NULL。
 */
mock_stun_server_t *mock_stun_start(uint32_t response_delay_ms,
                                    char *out_addr, size_t out_addr_len);

/**
 * 收到过多少个**不同的** Binding 事务。
 *
 * 🔴 口径：按 transaction id 去重。libjuice 的 STUN 事务会按自己的节奏重传
 *    （同一 transaction id 再发一遍），去重计数才不会把"重传"读成"又采了一轮"。
 *    所以这个数 = **真正发起过几次 STUN 探测**，与 T-12 的"候选缓存有没有生效"
 *    一一对应。
 */
int mock_stun_request_count(mock_stun_server_t *s);

/**
 * 停线程、关套接字、释放。可重复调用。
 *
 * 🔴 **必须在 nt_cleanup() 之前调用**：nt_cleanup() 会 `WSACleanup()`，
 * 而本夹具用的是裸套接字（`pal_socket_*` 查不出实际绑定的端口，故选了裸的）。
 * 顺序反了不会崩，只是把拆卸顺序交给了未定义行为 —— 别赌。
 */
void mock_stun_stop(mock_stun_server_t *s);

#ifdef __cplusplus
}
#endif

#endif /* MOCK_STUN_SERVER_H */
