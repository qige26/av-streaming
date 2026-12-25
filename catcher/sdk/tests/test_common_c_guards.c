/*
 * test_common_c_guards.c — N-R5 backport 的可自动化判据（2026-12-13）。
 *
 * 覆盖：
 *   - ROUND_TO_PKCS7_PADDED_LEN 的 16 字节整块边界；
 *   - RTP 音频零载荷包拒绝（队列入口）；
 *   - RTP 视频 FEC 分片总数 >255 拒绝；
 *   - RTSP 解析器重复 option、负 payload 长度 serialize 拒绝；
 *   - LiStringifyPortFlags 空缓冲/负长度/截断/非法 flag；
 *   - LiGetStageName 范围、LiGetHdrMetadata(NULL)；
 *   - 输入 API 的 keyboard action / UTF-8 / motionType 校验；
 *   - C1 ENet DISCONNECT 来源过滤（正常/跨网/伪造来源/错误 peer/session）；
 *   - C4 重复建流复位（RTSP encryptionSequenceNumber、视频 consecutiveFrameDrops）。
 *
 * ⚠️ 不在本文件覆盖（静态函数或需要真实会话/硬件）：
 *   - VideoDepacketizer 的帧重组上限（bf71226）；
 *   - 周期 ping 载荷初始化（e2722dc）；
 *   - POSIX PLT_EVENT 竞态（a84a69a）：见 test_common_c_event_race.c，
 *     该文件只进 Android/POSIX 构建，Windows 不编译该分支；
 *   - 终止回调竞态（需要真实 LiStartConnection/LiStopConnection 压测）。
 *   这些按实施单 §5.4 做静态审查/真机回归，不当成“已自动验证”。
 *
 * 判据是退出码：非 0 = 有 FAIL。
 */

#include "Limelight-internal.h"
#include "PlatformCrypto.h"
#include "RtpAudioQueue.h"
#include "RtpVideoQueue.h"
#include "Rtsp.h"

#include <enet/protocol.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_failures;

static void check(int cond, const char* what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        ++g_failures;
    }
}

static void set_app_version(int major, int minor, int patch)
{
    AppVersionQuad[0] = major;
    AppVersionQuad[1] = minor;
    AppVersionQuad[2] = patch;
    AppVersionQuad[3] = 0;
}

static void test_pkcs7(void)
{
    check(ROUND_TO_PKCS7_PADDED_LEN(0) == 16, "PKCS7 0 -> 16");
    check(ROUND_TO_PKCS7_PADDED_LEN(1) == 16, "PKCS7 1 -> 16");
    check(ROUND_TO_PKCS7_PADDED_LEN(15) == 16, "PKCS7 15 -> 16");
    check(ROUND_TO_PKCS7_PADDED_LEN(16) == 32, "PKCS7 16 -> 32");
    check(ROUND_TO_PKCS7_PADDED_LEN(17) == 32, "PKCS7 17 -> 32");
    check(ROUND_TO_PKCS7_PADDED_LEN(31) == 32, "PKCS7 31 -> 32");
    check(ROUND_TO_PKCS7_PADDED_LEN(32) == 48, "PKCS7 32 -> 48");
}

static void test_audio_zero_payload(void)
{
    RTP_AUDIO_QUEUE queue;
    RTP_PACKET packet;
    int rc;

    set_app_version(7, 1, 415); /* 让音频 FEC 队列走现代路径 */
    RtpaInitializeQueue(&queue);

    memset(&packet, 0, sizeof(packet));
    packet.packetType = 97; /* RTP_PAYLOAD_TYPE_AUDIO */
    rc = RtpaAddPacket(&queue, &packet, (uint16_t)sizeof(packet));

    check(rc == 0, "零载荷音频包被拒绝（返回 0）");
    check(queue.stats.packetCountInvalid == 1, "零载荷音频包计入 packetCountInvalid");

    RtpaCleanupQueue(&queue);
}

static void test_video_fec_limit(void)
{
    RTP_VIDEO_QUEUE queue;
    unsigned char buffer[128];
    PRTP_PACKET packet = (PRTP_PACKET)buffer;
    PNV_VIDEO_PACKET nvPacket;
    RTPV_QUEUE_ENTRY entry;
    int rc;

    set_app_version(7, 1, 431);
    RtpvInitializeQueue(&queue);

    memset(buffer, 0, sizeof(buffer));
    memset(&entry, 0, sizeof(entry));

    packet->header = FLAG_EXTENSION;
    packet->packetType = 0x60;
    packet->sequenceNumber = 1;

    nvPacket = (PNV_VIDEO_PACKET)(buffer + sizeof(RTP_PACKET) + 4);
    nvPacket->frameIndex = 1;
    nvPacket->flags = FLAG_EOF;
    /* data shards = 200, FEC percentage = 50 => parity = 100; 200+100 > 255 */
    nvPacket->fecInfo = (200u << 22) | (50u << 4);

    rc = RtpvAddPacket(&queue, packet, (int)sizeof(buffer), &entry);

    check(rc == RTPF_RET_REJECTED, "FEC 分片总数 >255 被拒绝");
    check(queue.stats.packetCountFecInvalid == 1,
          "FEC 分片总数 >255 计入 packetCountFecInvalid");

    RtpvCleanupQueue(&queue);
}

static void test_rtsp_parser(void)
{
    char message[] =
        "RTSP/1.0 200 OK\r\n"
        "CSeq: 1\r\n"
        "X-Test: first\r\n"
        "X-Test: second\r\n"
        "\r\n";
    RTSP_MESSAGE parsed;
    POPTION_ITEM opt;
    int optionCount = 0;
    const char* seenContent = NULL;
    int rc;

    memset(&parsed, 0, sizeof(parsed));
    rc = parseRtspMessage(&parsed, message, (int)strlen(message));
    check(rc == RTSP_ERROR_SUCCESS, "RTSP 响应解析成功");
    check(parsed.type == TYPE_RESPONSE, "RTSP 解析结果为 TYPE_RESPONSE");
    check(parsed.message.response.statusCode == 200, "RTSP 状态码为 200");

    for (opt = parsed.options; opt != NULL; opt = opt->next) {
        if (strcmp(opt->option, "X-Test") == 0) {
            ++optionCount;
            seenContent = opt->content;
        }
    }
    check(optionCount == 1, "重复 RTSP option 只保留一个节点");
    check(seenContent != NULL && strcmp(seenContent, "second") == 0,
          "重复 RTSP option 内容被后一个替换");

    freeMessage(&parsed);

    {
        RTSP_MESSAGE bad;
        int serializedLength = 0;
        char* out;

        memset(&bad, 0, sizeof(bad));
        bad.type = TYPE_RESPONSE;
        bad.protocol = "RTSP/1.0";
        bad.message.response.statusCode = 200;
        bad.message.response.statusString = "OK";
        bad.payload = "x";
        bad.payloadLength = -1;

        out = serializeRtspMessage(&bad, &serializedLength);
        check(out == NULL, "负 payloadLength 的 RTSP 消息拒绝序列化");
    }
}

static void test_port_flags_and_stage(void)
{
    char output[256];
    struct {
        char buffer[4];
        char guard;
    } small;
    const char* stage;

    memset(output, 0, sizeof(output));
    LiStringifyPortFlags(ML_PORT_FLAG_ALL, ",", output, (int)sizeof(output));
    check(output[0] != '\0', "LiStringifyPortFlags 对 ML_PORT_FLAG_ALL 输出非空");
    check(strlen(output) < sizeof(output), "LiStringifyPortFlags 输出不越界");

    memset(&small, 0x5A, sizeof(small));
    LiStringifyPortFlags(ML_PORT_FLAG_ALL, ",", small.buffer, (int)sizeof(small.buffer));
    check(small.guard == 0x5A, "LiStringifyPortFlags 截断时不写越界");
    check(memchr(small.buffer, '\0', sizeof(small.buffer)) != NULL,
          "LiStringifyPortFlags 截断时保持 NUL 结尾");

    memset(output, 0x5A, sizeof(output));
    LiStringifyPortFlags(ML_PORT_FLAG_ALL, ",", NULL, 16);
    LiStringifyPortFlags(ML_PORT_FLAG_ALL, ",", output, 0);
    LiStringifyPortFlags(ML_PORT_FLAG_ALL, ",", output, -1);
    check((unsigned char)output[0] == 0x5A, "空缓冲/非正长度时 LiStringifyPortFlags 不写");

    stage = LiGetStageName(-1);
    check(stage != NULL && strcmp(stage, "unknown") == 0, "LiGetStageName(-1) 返回 unknown");
    stage = LiGetStageName(STAGE_MAX);
    check(stage != NULL && strcmp(stage, "unknown") == 0, "LiGetStageName(STAGE_MAX) 返回 unknown");
    stage = LiGetStageName(STAGE_NONE);
    check(stage != NULL && strcmp(stage, "none") == 0, "LiGetStageName(STAGE_NONE) 返回 none");

    check(LiGetHdrMetadata(NULL) == false, "LiGetHdrMetadata(NULL) 返回 false");
}

static void set_test_address(ENetAddress* address, uint16_t port)
{
    struct sockaddr_in* sin;

    memset(address, 0, sizeof(*address));
    address->addressLength = sizeof(*sin);
    sin = (struct sockaddr_in*)&address->address;
    sin->sin_family = AF_INET;
    sin->sin_port = htons(port);
    sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

static enet_uint32 test_checksum(const ENetBuffer* buffers, size_t bufferCount)
{
    (void)buffers;
    (void)bufferCount;
    return 0;
}

static size_t build_disconnect_packet(unsigned char* buffer, size_t bufferSize,
                                      bool sentTime, uint16_t peerID, uint8_t sessionID,
                                      uint8_t command, bool checksum)
{
    ENetProtocolHeader* header;
    ENetProtocolDisconnect* disconnect;
    enet_uint16 wirePeerID;
    size_t headerSize;

    memset(buffer, 0, bufferSize);
    header = (ENetProtocolHeader*)buffer;
    wirePeerID = (enet_uint16)((peerID & ~(ENET_PROTOCOL_HEADER_FLAG_MASK | ENET_PROTOCOL_HEADER_SESSION_MASK)) |
                               ((sessionID << ENET_PROTOCOL_HEADER_SESSION_SHIFT) & ENET_PROTOCOL_HEADER_SESSION_MASK) |
                               (sentTime ? ENET_PROTOCOL_HEADER_FLAG_SENT_TIME : 0));
    header->peerID = ENET_HOST_TO_NET_16(wirePeerID);

    headerSize = sentTime ? sizeof(ENetProtocolHeader) :
                            sizeof(ENetProtocolHeader) - sizeof(header->sentTime);
    if (checksum) {
        headerSize += sizeof(enet_uint32);
    }

    disconnect = (ENetProtocolDisconnect*)(buffer + headerSize);
    disconnect->header.command = command;
    return headerSize + sizeof(*disconnect);
}

static void test_enet_disconnect_filter(void)
{
    ENetHost host;
    ENetPeer peer;
    ENetAddress otherAddress;
    unsigned char buffer[64];
    size_t length;

    memset(&host, 0, sizeof(host));
    memset(&peer, 0, sizeof(peer));
    peer.incomingPeerID = 7;
    peer.incomingSessionID = 2;
    set_test_address(&peer.address, 12345);
    host.receivedPeerAddress = peer.address;

    length = build_disconnect_packet(buffer, sizeof(buffer), true,
                                     peer.incomingPeerID, peer.incomingSessionID,
                                     ENET_PROTOCOL_COMMAND_DISCONNECT, false);
    host.receivedData = buffer;
    host.receivedDataLength = length;
    check(LiIsDisconnectPacketForPeer(&host, &peer, false),
          "C1 合法断开(来源/peer/session 匹配)被接受");

    otherAddress = peer.address;
    set_test_address(&otherAddress, 12346);
    host.receivedPeerAddress = otherAddress;
    check(!LiIsDisconnectPacketForPeer(&host, &peer, false),
          "C1 正常模式伪造来源被忽略");
    check(LiIsDisconnectPacketForPeer(&host, &peer, true),
          "C1 跨网模式不比较 loopback 来源地址");
    host.receivedPeerAddress = peer.address;

    length = build_disconnect_packet(buffer, sizeof(buffer), true,
                                     peer.incomingPeerID + 1, peer.incomingSessionID,
                                     ENET_PROTOCOL_COMMAND_DISCONNECT, false);
    host.receivedData = buffer;
    host.receivedDataLength = length;
    check(!LiIsDisconnectPacketForPeer(&host, &peer, false),
          "C1 错误 peerID 被忽略");
    check(!LiIsDisconnectPacketForPeer(&host, &peer, true),
          "C1 跨网模式仍校验 peerID");

    length = build_disconnect_packet(buffer, sizeof(buffer), true,
                                     peer.incomingPeerID, peer.incomingSessionID + 1,
                                     ENET_PROTOCOL_COMMAND_DISCONNECT, false);
    host.receivedData = buffer;
    host.receivedDataLength = length;
    check(!LiIsDisconnectPacketForPeer(&host, &peer, false),
          "C1 错误 sessionID 被忽略");
    check(!LiIsDisconnectPacketForPeer(&host, &peer, true),
          "C1 跨网模式仍校验 sessionID");

    length = build_disconnect_packet(buffer, sizeof(buffer), true,
                                     peer.incomingPeerID, peer.incomingSessionID,
                                     ENET_PROTOCOL_COMMAND_DISCONNECT, false);
    host.receivedData = buffer;
    host.receivedDataLength = length - 1;
    check(!LiIsDisconnectPacketForPeer(&host, &peer, false),
          "C1 非单 DISCONNECT 长度的报文被忽略");

    length = build_disconnect_packet(buffer, sizeof(buffer), true,
                                     peer.incomingPeerID, peer.incomingSessionID,
                                     ENET_PROTOCOL_COMMAND_ACKNOWLEDGE, false);
    host.receivedData = buffer;
    host.receivedDataLength = length;
    check(!LiIsDisconnectPacketForPeer(&host, &peer, false),
          "C1 非 DISCONNECT command 被忽略");

    length = build_disconnect_packet(buffer, sizeof(buffer), false,
                                     peer.incomingPeerID, peer.incomingSessionID,
                                     ENET_PROTOCOL_COMMAND_DISCONNECT, false);
    host.receivedData = buffer;
    host.receivedDataLength = length;
    check(LiIsDisconnectPacketForPeer(&host, &peer, false),
          "C1 无 sentTime 的断开报文头长度计算正确");

    host.checksum = test_checksum;
    length = build_disconnect_packet(buffer, sizeof(buffer), true,
                                     peer.incomingPeerID, peer.incomingSessionID,
                                     ENET_PROTOCOL_COMMAND_DISCONNECT, true);
    host.receivedData = buffer;
    host.receivedDataLength = length;
    check(LiIsDisconnectPacketForPeer(&host, &peer, false),
          "C1 带 checksum 的断开报文头长度计算正确");
    length = build_disconnect_packet(buffer, sizeof(buffer), true,
                                     peer.incomingPeerID, peer.incomingSessionID,
                                     ENET_PROTOCOL_COMMAND_DISCONNECT, false);
    host.receivedDataLength = length;
    check(!LiIsDisconnectPacketForPeer(&host, &peer, false),
          "C1 checksum 开启但报文缺 checksum 字段时被忽略");
    host.checksum = NULL;

    host.receivedDataLength = sizeof(ENetProtocolCommandHeader) - 1;
    check(!LiIsDisconnectPacketForPeer(&host, &peer, false),
          "C1 短于 command header 的报文被忽略");
    host.receivedDataLength = length;
    check(!LiIsDisconnectPacketForPeer(&host, NULL, false),
          "C1 peer 未建立时不断开");
}

static void test_stream_reinit(void)
{
    SERVER_INFORMATION server;

    memset(&server, 0, sizeof(server));
    set_app_version(7, 1, 431);

    LiTestSetRtspEncryptionSequenceNumber(9);
    check(LiTestGetRtspEncryptionSequenceNumber() == 9,
          "C4 第一场 RTSP 序号可非零");
    LiTestResetRtspHandshakeState(&server);
    check(LiTestGetRtspEncryptionSequenceNumber() == 0,
          "C4 第二场 RTSP encryptionSequenceNumber 复位为 0");
    check(LiTestGetRtspSequenceNumber() == 1,
          "C4 第二场 RTSP currentSeqNumber 复位为 1");

    initializeVideoDepacketizer(1024);
    LiTestSetConsecutiveFrameDrops(5);
    check(LiTestGetConsecutiveFrameDrops() == 5,
          "C4 第一场视频丢帧计数可非零");
    destroyVideoDepacketizer();

    initializeVideoDepacketizer(1024);
    check(LiTestGetConsecutiveFrameDrops() == 0,
          "C4 第二场视频 consecutiveFrameDrops 复位为 0");
    destroyVideoDepacketizer();
}

static void test_input_validation(void)
{
    set_app_version(5, 0, 0);

    check(initializeInputStream() == 0, "initializeInputStream 成功");
    check(startInputStream() == 0, "startInputStream 成功");

    check(LiSendKeyboardEvent2(0, 0, 0, 0) == -3,
          "非法 keyboard action 返回 -3");
    check(LiSendUtf8TextEvent(NULL, 1) == -3,
          "UTF-8 空指针且长度非零返回 -3");
    check(LiSendUtf8TextEvent(NULL, 0) == 0,
          "UTF-8 空指针且长度为零返回 0");
    check(LiSendUtf8TextEvent(NULL, UINT32_MAX) == -3,
          "UTF-8 超大长度返回 -3");
    check(LiSendControllerMotionEvent(0, 0, 0.0f, 0.0f, 0.0f) == -3,
          "motionType=0 返回 -3");

    stopInputStream();
    destroyInputStream();
}

int main(void)
{
    test_pkcs7();
    test_audio_zero_payload();
    test_video_fec_limit();
    test_rtsp_parser();
    test_port_flags_and_stage();
    test_enet_disconnect_filter();
    test_stream_reinit();
    test_input_validation();

    if (g_failures != 0) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }

    printf("common-c guards: all checks passed\n");
    return 0;
}
