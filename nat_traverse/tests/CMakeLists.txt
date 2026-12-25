cmake_minimum_required(VERSION 3.16)

# nat_traverse tests.
#
# 📌 **2026-09-30 P1.5：这 19 个用例是从 `game-anywhere/tests/` 搬回来的**
#    （现全部注册；连同 P1 就在本树的那几个，CTest 注册**合计 20**）。
# 📌 **2026-10-19：新增 `test_signaling_last_error`（本树新写，不是搬回来的）**
# 📌 **2026-10-23（S2）：新增 `test_pairing_state`（同上，非搬运）**
# 📌 **2026-10-27（ST-23）：新增 `test_candidate_cache_seed`（同上，非搬运）**
# 📌 **2026-10-29（SB-01/SB-02）：新增 `test_wait_deadline`（同上，非搬运）**
# 📌 **2026-10-29（SB-03）：新增 `test_pending_session_msg`（同上，非搬运）**
# 📌 **2026-10-29（SB-07）：新增 `test_json_payload_bounds`（同上，非搬运）**
# 📌 **2026-10-29（SB-05）：新增 `test_ws_connect_timeout`（同上，非搬运）**
# 📌 **2026-10-30（SO-02）：新增 `test_deferred_remote_candidates`（同上，非搬运）**
# 📌 **2026-10-30（SO-01）：新增 `test_coordinator_stun`（同上，非搬运）**
# 📌 **2026-10-30（SO-01b）：新增 `test_deferred_gather_client`（同上，非搬运）**
#    ⇒ **合计 30**（其中 1 条带 `known-red` 标签，门禁口径仍是 `-LE known-red`）。
#
# 为什么：P1 冻结 API 时发现有 17 个公开函数在 av-streaming 里零调用方，
# 一度看起来像"该删的死接口"。逐个查原项目才发现 —— 它们的调用方在
# `game-anywhere/tests/` 与 `game-anywhere/tools/`，而 P0 只带了 6 个源码目录，
# **这两个目录没跟过来**。⇒ 「这个接口没用」和「这个接口的测试没跟过来」
# 在树里长得一模一样，只看本仓分不出来。
#
# 搬回来之后它们同时是两样东西：
#   1. P1/P1.5 改动的**回归网**（在此之前 nat_traverse 只有 3 个用例）；
#   2. "某个接口该不该删"的判据来源 —— **删了会不会有人喊**。
#
# ⚠️ 与上游的差异：这里的 `NT_SRC_DIR` / `NT_INC_DIR` 用
# `${CMAKE_CURRENT_SOURCE_DIR}/..` 而不是上游的 `${CMAKE_SOURCE_DIR}/nat_traverse/...`
# —— 后者假设 CMAKE_SOURCE_DIR 是仓库根，而本树既可能独立构建
# （`cmake -S nat_traverse`）也可能作为 sunshine 的子目录，只有相对本文件才是稳的。
#
# 运行：ctest --test-dir <build>/nat_traverse -C Release --output-on-failure

set(NT_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../src)
set(NT_INC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../include)

# ── 公共装配 ──
#
# 🔴 **每个用例都把 nat_traverse/src 加进 include 路径**，不是按需开。
#    理由是这些用例**本来就该看得到内部件**：T-09/T-10 测的是 PAL 线程句柄、
#    T-00/T-02 靠 mock WS 服务端、T-16 要问 mock STUN —— 没有一个能只靠公开头
#    写成。逐个标注 SRC_FIRST 只会制造一种"某个用例是公开 API 用例"的假象
#    （真正只吃公开头的是 api_contract，而它也没必要因此少一个 include 路径）。
#    公开/内部的边界该由**头文件的声明**守住，不是由测试的 include 路径。
#
# 注意**测试不受 /W4 /WX 约束**（那是 nat_traverse target 自己的闸），
# 但 MSVC 下所有用例都要 /utf-8：这些文件带中文注释与字符串字面量，
# 不加的话 MSVC 按系统代码页（936）读，字面量会烂掉。
function(nt_add_test name)
    cmake_parse_arguments(T "" "" "SOURCES;LIBS" ${ARGN})

    add_executable(${name} ${T_SOURCES})
    target_link_libraries(${name} PRIVATE nat_traverse ${T_LIBS})
    target_include_directories(${name} PRIVATE ${NT_SRC_DIR} ${NT_INC_DIR})

    if(WIN32)
        target_link_libraries(${name} PRIVATE ws2_32)
    endif()
    if(MSVC)
        # /we4013 = 「隐式函数声明」当错误。🔴 这条不是洁癖，是 2026-09-30 实测踩出来的：
        #   把裸 ICE 原语移入内部头之后，漏 include 的用例**照样编得过** ——
        #   MSVC 的 C 前端按下 "undefined; assuming extern returning int" 放行，
        #   于是 `nt_connection_t *a = nt_create_connection();` 被截成 int，
        #   症状是**段错误**（test_recv_truncation）而不是编译失败。
        #   ⇒ 这正是本项目反复出现的「命令返回成功 ≠ 事情做成」，只是换了层皮。
        target_compile_options(${name} PRIVATE /utf-8 /we4013)
    else()
        target_compile_options(${name} PRIVATE -Werror=implicit-function-declaration)
    endif()

    add_test(NAME ${name} COMMAND ${name})
endfunction()

# ═══════════════════════════════════════════════════════════════════
#  P1 新增的公开契约用例（2026-09-29）
# ═══════════════════════════════════════════════════════════════════

# 公开契约：nt_strerror 逐码覆盖、版本三处一致、nt_channel_info_t.size 的四种情形。
nt_add_test(api_contract SOURCES test_api_contract.c)
# 这条测的是公开契约，不需要内部头；名字沿用 P1 那次的 CTest 名（api_contract），
# 与下面从上游搬来的一批（test_ 前缀）刻意区分开。

# ═══════════════════════════════════════════════════════════════════
#  从 game-anywhere/tests/ 搬回的用例
# ═══════════════════════════════════════════════════════════════════

# 候选收集：本机网卡上能不能采到 IPv6 / IPv4 local。
nt_add_test(test_candidate SOURCES test_candidate.c)

# STUN 客户端。⚠️ **依赖公网**（stun.l.google.com:19302），离线会失败 ——
# 与 test_candidate_nat_type 的差别正在这里：那条挂在 mock 上，是纯逻辑判据。
nt_add_test(test_stun SOURCES test_stun.c)

# NAT 类型判定（T-16）——「判不了的时候有没有不下结论」。
# 挂 mock_stun_server.c：candidate.c 要真拿到 srflx 就必须问一个真的 STUN 端点，
# 而这条判据**本来就是离线的纯逻辑**，不该依赖公网。
nt_add_test(test_candidate_nat_type
    SOURCES test_candidate_nat_type.c mock_stun_server.c
)

# 本机回环 ICE（用到内部 PAL 头）。
nt_add_test(test_loopback SOURCES test_loopback.c)

# 硬件指纹（跨项目契约；本树没有期望值 —— 真正的对照是与同机平台代理比对）。
nt_add_test(test_machine_id SOURCES test_machine_id.c)

# TURN 凭证解析的不变量：「消息没带凭证」=「没有凭证」，不是上一次的值。
nt_add_test(test_turn_parse SOURCES test_turn_parse.c)

# 信令分发（T-00）——「两个等待者共用一个 WebSocket 时，消息会不会被吃掉」。
# 起一个真的 mock WebSocket 服务端：ws_client.c 只有 ws_connect(url) 一个入口，
# 喂不了内存里的假报文。
#
# 🔴 **这一个二进制是"故意红的"**：它的退出码 = 失败条数，而那 1 条失败
#    正是**未修复的缺陷 A1**（list_machines 会吃掉 session_assigned）。
#    用例自己打印「退出码 = 失败条数（1）；T-01 完成后应为 0」。
#    ⇒ 它不是回归门禁，是 **T-01 的验收判据**。
#    所以它带 `known-red` 标签，门禁命令排除它：
#
#        ctest --test-dir <build>/nat_traverse -C Release -LE known-red --output-on-failure
#
#    ⚠️ 不要因为它红就删掉它，也不要给它套 WILL_FAIL —— 后者会在**A1 被修好**
#       的那一刻转红，把"修好了"报成"坏了"。修好 T-01 之后，这里的正确动作是
#       删掉 label、把它并回门禁。
nt_add_test(test_signaling_dispatch
    SOURCES test_signaling_dispatch.c mock_ws_server.c
)
set_tests_properties(test_signaling_dispatch PROPERTIES LABELS "known-red")

# session_start 直发口的线上契约（2026-11-13 续播段记账）：帧形态 + best-effort 语义。
# 该 API 从 nt_api_internal.h 升公开头时仍是零测试 —— 本用例补上。
nt_add_test(test_signaling_session_start
    SOURCES test_signaling_session_start.c mock_ws_server.c
)

# 信令等待可取消 / 销毁收口（T-02）。
# 🔴 同时钉住一条**平台假设**：ws_shutdown() 能打断阻塞中的读 —— Windows 上
#    阻塞的是 recv_exact 里的 select(0, …, NULL) 而不是 recv，
#    「SD_BOTH 会不会唤醒 select」只能实测。
nt_add_test(test_signaling_cancel
    SOURCES test_signaling_cancel.c mock_ws_server.c
)

# PAL 线程句柄契约（T-09 create 失败后 join；T-10 detach 自退出的线程）。
nt_add_test(test_pal_thread SOURCES test_pal_thread.c)

# 进程级候选缓存（T-12）——「并发建连只采一轮」。
# 判据是「夹具被问了**几次**」，所以必须有个能数请求的 STUN 端点。
nt_add_test(test_channel_cache
    SOURCES test_channel_cache.c mock_stun_server.c
)

# 销毁收口（T-03）——「销毁时在飞的调用必须被叫醒、且销毁方等它走光」。
# 🔴 **2026-10-09 补注册**：本文件在 P1.5（`5ea0d07`）随 19 个用例一起搬回，
#    但当时漏了这条装配 —— 该提交的说明自己写的是「19 个用例 → 18 个注册进
#    CTest」，而 `git log -S test_channel_cancel -- .../CMakeLists.txt` **零命中**
#    ⇒ 它在本仓**从未被跑过**。易混点：已注册的是 `test_signaling_cancel`（T-02），
#    漏的是本条（T-03），两者名字接近、容易互相遮蔽。
# 与其它信令类用例一样要真的连一次 mock WebSocket 服务端。
nt_add_test(test_channel_cancel
    SOURCES test_channel_cancel.c mock_ws_server.c
)

# 接收槽位截断（T-13 收尾）——「发得出去、对端拿到的是砍短的、而且有日志」。
nt_add_test(test_recv_truncation SOURCES test_recv_truncation.c)
nt_add_test(test_recv_discard SOURCES test_recv_discard.c)

# SO-02（2026-10-30）：answerer 的"元数据 → gather → 补候选"拆分。
# 判据见文件头：字符串件逐字正确 + 拆分路径建出的 ICE 对双向收发通。
nt_add_test(test_deferred_remote_candidates SOURCES test_deferred_remote_candidates.c)

# SO-01（2026-10-30）：协调器下发的 STUN 地址，显式配置优先。
nt_add_test(test_coordinator_stun SOURCES test_coordinator_stun.c)

# 单读者探针（2026-09-25）——「两个线程同读一条连接时，日志里有没有痕迹」。
# 🔴 它测的**只有一行日志**，所以用例自己会抓 stderr。
nt_add_test(test_ws_single_reader
    SOURCES test_ws_single_reader.c mock_ws_server.c
)

# 客户端等连接 × 推送事件（J1）——「drain 有没有吞掉 peer_disconnected」。
# 🔴 必须在 channel 层测：signaling 层已有用例证明 poll_events 认得推送事件，
#    本条的题目是「调用方有没有把它调对」。
nt_add_test(test_channel_wait_push
    SOURCES test_channel_wait_push.c mock_ws_server.c
)

# 协调器 error 的 code 不再被丢掉（2026-10-19）—— 6 处 error 分支原来一律
# `return NT_ERR_INVALID`，而 404（该重试）/ 504（**不该**重试）/ resume 失效
# （该退回全量 ICE）三者在调用方那里长得一样。libcatcher 就是因此读不出来的。
nt_add_test(test_signaling_last_error
    SOURCES test_signaling_last_error.c mock_ws_server.c
)

# S2（2026-10-23）：pairing_state 被消费、但**不打断**阻塞等待（三态 check_push_event）；
# peer_disconnected / 显式 false 清 reserved，session_stop_notify 不清。
nt_add_test(test_pairing_state
    SOURCES test_pairing_state.c mock_ws_server.c
)

# ST-22（2026-10-27）：pitcher 在**进入等待前**宣告就绪（`pitcher_ready`），
# 且只在协调器的 register_ack 声明支持时才发（老 LC 一个字节都不多发）；
# 同时钉住 recv_sdp 的**绝对截止**（心跳 ack 连续到达也不能把等待无限延长）。
nt_add_test(test_pitcher_ready
    SOURCES test_pitcher_ready.c mock_ws_server.c
)

# ST-23（2026-10-27）：`nt_signaling_open()` 收到的那份候选（= register 里发出去的）
# 同时灌进 channel 的进程级缓存 ⇒ 紧接着的 `nt_channel_connect()` **不再采集第二遍**。
# 判据是哨兵候选原样保留（真采集必然覆盖它），不依赖计时。
nt_add_test(test_candidate_cache_seed
    SOURCES test_candidate_cache_seed.c mock_ws_server.c
)

# SO-01b（2026-10-30）：client 的候选在 register_ack 之后才采集 —— 这样用的就是
# 协调器下发的 `stun_addr`，而不是默认公网 STUN（本机 187 ms；封 STUN 环境 5 s）。
# 判据是"采集问的是 mock STUN"，不依赖计时。
nt_add_test(test_deferred_gather_client
    SOURCES test_deferred_gather_client.c mock_ws_server.c mock_stun_server.c
)

# 对端没有可用 IPv4 时的候选解析（T-19 / K1-H1）—— Go 侧 omitempty 吃掉
# ipv4_local 键会连带 has_ipv6 读成 0 ⇒ channel.c 误判成 session_resume。
nt_add_test(test_candidates_no_ipv4
    SOURCES test_candidates_no_ipv4.c mock_ws_server.c
)

# SB-01 / SB-02（2026-10-29，`docs/串流启动优化方案.md` §5）：
#   ① 心跳 ack 连续到达时，`wait_candidates_locked` 仍必须按**绝对截止**超时
#      （否则默认 350 s 的兜底永远到不了 —— ST-22 只修了三处 SDP 等待，主等待漏了）；
#   ② 连接被**复位**时必须报 NT_ERR_NETWORK 而不是 NT_ERR_TIMEOUT
#      （现场：`recv returned -1 (err=10054)` 被记成 `wait_candidates timeout`）。
# 撤销对应修复 ⇒ 对应那条断言变红（见用例头部）。
nt_add_test(test_wait_deadline
    SOURCES test_wait_deadline.c mock_ws_server.c
)

# SB-03（2026-10-29）：`poll_events_locked` 是"读到就 free"的排空循环，而它挂在
# 两个 `*_wait_connection` 的**入口** ⇒ `session_assigned` / `candidates_exchange` /
# `session_resume` 只要落在那一刻就被丢掉（`TODO.md` §E 第 1 条："第二个 catcher
# 连不上"）。判据：排空时截获 → 下一次 `wait_candidates` 立刻取到，且只取一次；
# 非会话消息（heartbeat_ack）不得被误判。
nt_add_test(test_pending_session_msg
    SOURCES test_pending_session_msg.c mock_ws_server.c
)

# SB-05（2026-10-29）：`ws_connect()` 的解析 / connect / 握手三段都要有界（各 5 s）。
# 主判据用"只 listen 不 accept"的夹具 —— 确定性，且不依赖黑洞地址这种环境。
# 撤销修复（握手读回裸 recv）⇒ 用例**永久挂住**（那就是缺陷形态）。
nt_add_test(test_ws_connect_timeout
    SOURCES test_ws_connect_timeout.c mock_ws_server.c
)

# SB-07（2026-10-29）：`json_escape_string` 溢出不写 NUL，而四个 `json_build_*`
# 都不检查返回值 ⇒ 栈越界读。判据：超长 id / 超长 display_name 必须**拒绝发送**
# （返回错误、一个字节都不发），且正常长度照发（对照）。
nt_add_test(test_json_payload_bounds
    SOURCES test_json_payload_bounds.c mock_ws_server.c
)

# channel 配置的字符串存活期契约（BUG-001：照抄指针导致 catcher 崩）。
# 它也要 mock WS 服务端：金丝雀那条用例（case_canary_survives）会真的建一次连。
nt_add_test(test_channel_config_lifetime
    SOURCES test_channel_config_lifetime.c mock_ws_server.c
)

# ═══════════════════════════════════════════════════════════════════
#  RTSP over KCP（P0 起就在本树的 2 条）
# ═══════════════════════════════════════════════════════════════════
#
# 这两条**单独装配**（CTest 名不带 `test_` 前缀，沿用 P0 起的名字），
# 但**链 nat_traverse 而不是把 rtsp_over_udp.c 再编一遍**：
# 该文件的 `NT_LOG_*` 宏要调 `nt_log_lock/unlock`（定义在 `src/nat_core.c`，
# 2026-12-02 日志串行化引入）。只链 kcp + 私有编译源码 ⇒ 链接期缺符号，
# `./build.sh` 从那天起就断在 nat_traverse(GCC)。链库还让用例与产品用同一份
# 编译产物（`add_subdirectory(tests)` 在 `add_library(nat_traverse)` 之后，
# 不存在循环依赖）。
#
# 🔴 别把 `target_sources(... rtsp_over_udp.c)` 加回来：会和库里的同一份
# 目标文件重复定义 `rtsp_*` 符号。

add_executable(test_rtsp_over_udp test_rtsp_over_udp.c)
target_link_libraries(test_rtsp_over_udp PRIVATE nat_traverse)
target_include_directories(test_rtsp_over_udp PRIVATE
    ${NT_SRC_DIR}
    ${NT_INC_DIR}
)
if(MSVC)
    target_compile_options(test_rtsp_over_udp PRIVATE /utf-8)
endif()
add_test(NAME rtsp_over_udp COMMAND test_rtsp_over_udp)

add_executable(test_rtsp_over_udp_e2e test_rtsp_over_udp_e2e.c)
target_link_libraries(test_rtsp_over_udp_e2e PRIVATE nat_traverse)
target_include_directories(test_rtsp_over_udp_e2e PRIVATE
    ${NT_SRC_DIR}
    ${NT_INC_DIR}
)
if(WIN32)
    target_link_libraries(test_rtsp_over_udp_e2e PRIVATE ws2_32)
endif()
if(MSVC)
    target_compile_options(test_rtsp_over_udp_e2e PRIVATE /utf-8)
endif()
add_test(NAME rtsp_over_udp_e2e COMMAND test_rtsp_over_udp_e2e)
