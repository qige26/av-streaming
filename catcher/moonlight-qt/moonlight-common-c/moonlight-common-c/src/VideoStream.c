#include "Limelight-internal.h"

// Forward declarations from nat_traverse for cross-network streaming
#ifndef NT_ERR_TIMEOUT
#define NT_ERR_TIMEOUT (-3)
#endif
extern int nt_recv(void* conn, void* buf, size_t buf_len, unsigned int timeout_ms);

#define FIRST_FRAME_MAX 1500
#define FIRST_FRAME_TIMEOUT_SEC 10
#define CROSS_NETWORK_FIRST_FRAME_TIMEOUT_SEC 30
#define CROSS_NETWORK_STARTUP_IDR_RETRY_MS 1000

#define FIRST_FRAME_PORT 47996

static RTP_VIDEO_QUEUE rtpQueue;

static SOCKET rtpSocket = INVALID_SOCKET;
static SOCKET firstFrameSocket = INVALID_SOCKET;

static PPLT_CRYPTO_CONTEXT decryptionCtx;

static PLT_THREAD udpPingThread;
static PLT_THREAD receiveThread;
static PLT_THREAD decoderThread;

// Cross-network mode skips the UDP ping thread (the ICE tunnel is already
// established), so `stopVideoStream()` must not join a thread that was never
// created. PltJoinThread() decrements mcc's global activeThreads counter and
// asserts it stays positive; joining the skipped ping thread consumed a count
// that belonged to a control-stream thread and aborted the process in
// ControlStream.c's 4th join (catcher Android debug builds).
static bool pingThreadStarted;

static bool receivedDataFromPeer;
static uint64_t firstDataTimeMs;
static bool receivedFullFrame;
static uint64_t startupWaitStartMs;
static uint64_t lastStartupIdrRequestMs;
static unsigned int startupIdrRequestCount;

// We can't request an IDR frame until the depacketizer knows
// that a packet was lost. This timeout bounds the time that
// the RTP queue will wait for missing/reordered packets.
#define RTP_QUEUE_DELAY 10

// This is the desired number of video packets that can be
// stored in the socket's receive buffer. 2048 is chosen
// because it should be large enough for all reasonable
// frame sizes (probably 2 or 3 frames) without using too
// much kernel memory with larger packet sizes. It also
// can smooth over transient pauses in network traffic
// and subsequent packet/frame bursts that follow.
#define RTP_RECV_PACKETS_BUFFERED 2048

// Initialize the video stream
void initializeVideoStream(void) {
    initializeVideoDepacketizer(StreamConfig.packetSize);
    RtpvInitializeQueue(&rtpQueue);
    decryptionCtx = PltCreateCryptoContext();
    receivedDataFromPeer = false;
    firstDataTimeMs = 0;
    receivedFullFrame = false;
    startupWaitStartMs = 0;
    lastStartupIdrRequestMs = 0;
    startupIdrRequestCount = 0;
    pingThreadStarted = false;
}

// Bound cross-network startup recovery: keep asking for an IDR at a limited
// rate while waiting for the first complete frame, but give up after a hard
// deadline so a dead session cannot hang forever.
static bool handleCrossNetworkStartup(uint64_t now) {
    if (receivedFullFrame) {
        return true;
    }

    if (startupWaitStartMs == 0) {
        startupWaitStartMs = now;
    }
    if (lastStartupIdrRequestMs == 0) {
        lastStartupIdrRequestMs = now;
    }

    if (now - startupWaitStartMs >= (uint64_t) CROSS_NETWORK_FIRST_FRAME_TIMEOUT_SEC * 1000) {
        Limelog("Cross-network startup failed: no complete video frame after %llu ms (video packets=%u, FEC failed=%u, IDR requests=%u)\n",
                (unsigned long long) (now - startupWaitStartMs),
                (unsigned int) rtpQueue.stats.packetCountVideo,
                (unsigned int) rtpQueue.stats.packetCountFecFailed,
                startupIdrRequestCount);
        ListenerCallbacks.connectionTerminated(ML_ERROR_NO_VIDEO_FRAME);
        return false;
    }

    if (now - lastStartupIdrRequestMs >= CROSS_NETWORK_STARTUP_IDR_RETRY_MS) {
        startupIdrRequestCount++;
        lastStartupIdrRequestMs = now;
        Limelog("Cross-network startup: requesting IDR retry %u after %llu ms (video packets=%u, FEC failed=%u)\n",
                startupIdrRequestCount,
                (unsigned long long) (now - startupWaitStartMs),
                (unsigned int) rtpQueue.stats.packetCountVideo,
                (unsigned int) rtpQueue.stats.packetCountFecFailed);
        LiRequestIdrFrame();
    }

    return true;
}

// Clean up the video stream
void destroyVideoStream(void) {
    PltDestroyCryptoContext(decryptionCtx);
    destroyVideoDepacketizer();
    RtpvCleanupQueue(&rtpQueue);
}

// UDP Ping proc
static void VideoPingThreadProc(void* context) {
    char legacyPingData[] = { 0x50, 0x49, 0x4E, 0x47 };
    LC_SOCKADDR saddr;

    LC_ASSERT(VideoPortNumber != 0);

    memcpy(&saddr, &RemoteAddr, sizeof(saddr));
    SET_PORT(&saddr, VideoPortNumber);

    // We do not check for errors here. Socket errors will be handled
    // on the read-side in ReceiveThreadProc(). This avoids potential
    // issues related to receiving ICMP port unreachable messages due
    // to sending a packet prior to the host PC binding to that port.
    int pingCount = 0;
    while (!PltIsThreadInterrupted(&udpPingThread)) {
        if (VideoPingPayload.payload[0] != 0) {
            pingCount++;
            VideoPingPayload.sequenceNumber = BE32(pingCount);

            sendto(rtpSocket, (char*)&VideoPingPayload, sizeof(VideoPingPayload), 0, (struct sockaddr*)&saddr, AddrLen);
        }
        else {
            sendto(rtpSocket, legacyPingData, sizeof(legacyPingData), 0, (struct sockaddr*)&saddr, AddrLen);
        }

        PltSleepMsInterruptible(&udpPingThread, 500);
    }
}

// Receive thread proc
static void VideoReceiveThreadProc(void* context) {
    int err;
    int bufferSize, receiveSize, decryptedSize, minSize;
    char* buffer;
    char* encryptedBuffer;
    int queueStatus;
    bool useSelect;
    int waitingForVideoMs;
    bool encrypted;

    encrypted = !!(EncryptionFeaturesEnabled & SS_ENC_VIDEO);
    decryptedSize = StreamConfig.packetSize + MAX_RTP_HEADER_SIZE;
    minSize = sizeof(RTP_PACKET) + ((EncryptionFeaturesEnabled & SS_ENC_VIDEO) ? sizeof(ENC_VIDEO_HEADER) : 0);
    receiveSize = decryptedSize + ((EncryptionFeaturesEnabled & SS_ENC_VIDEO) ? sizeof(ENC_VIDEO_HEADER) : 0);
    bufferSize = decryptedSize + sizeof(RTPV_QUEUE_ENTRY);
    buffer = NULL;

    if (!isCrossNetwork && setNonFatalRecvTimeoutMs(rtpSocket, UDP_RECV_POLL_TIMEOUT_MS) < 0) {
        // SO_RCVTIMEO failed, so use select() to wait
        useSelect = true;
    }
    else if (!isCrossNetwork) {
        // SO_RCVTIMEO timeout set for recv()
        useSelect = false;
    }

    // Allocate a staging buffer to use for each received packet
    if (encrypted) {
        encryptedBuffer = (char*)malloc(receiveSize);
        if (encryptedBuffer == NULL) {
            Limelog("Video Receive: malloc() failed\n");
            ListenerCallbacks.connectionTerminated(-1);
            return;
        }
    }
    else {
        encryptedBuffer = NULL;
    }

    waitingForVideoMs = 0;
    while (!PltIsThreadInterrupted(&receiveThread)) {
        PRTP_PACKET packet;

        if (buffer == NULL) {
            buffer = (char*)malloc(bufferSize);
            if (buffer == NULL) {
                Limelog("Video Receive: malloc() failed\n");
                ListenerCallbacks.connectionTerminated(-1);
                break;
            }
        }

        if (isCrossNetwork) {
            err = nt_recv(g_VideoIceConn,
                          encrypted ? encryptedBuffer : buffer,
                          receiveSize, 100);  // 100ms timeout
            if (err == NT_ERR_TIMEOUT) {
                // Timeout is normal; keep waiting, but enforce the bounded
                // cross-network startup recovery deadline.
                if (!handleCrossNetworkStartup(PltGetMillis())) {
                    break;
                }
                continue;
            }
            else if (err < 0) {
                Limelog("Video Receive: nt_recv() failed: %d\n", err);
                ListenerCallbacks.connectionTerminated(-1);
                break;
            }
            else if (err == 0) {
                if (!handleCrossNetworkStartup(PltGetMillis())) {
                    break;
                }
                continue;  // No data, keep waiting
            }
            else {
                // Cross-network: data received via ICE/SCTP
                waitingForVideoMs = -1;  // Mark that we got data via SCTP (bypass UDP timeout)
            }
        } else {
            err = recvUdpSocket(rtpSocket,
                                encrypted ? encryptedBuffer : buffer,
                                receiveSize,
                                useSelect);
            if (err < 0) {
                Limelog("Video Receive: recvUdpSocket() failed: %d\n", (int)LastSocketError());
                ListenerCallbacks.connectionTerminated(LastSocketFail());
                break;
            }
            else if  (err == 0) {
                if (!receivedDataFromPeer) {
                    // If we wait many seconds without ever receiving a video packet,
                    // assume something is broken and terminate the connection.
                    waitingForVideoMs += UDP_RECV_POLL_TIMEOUT_MS;
                    if (waitingForVideoMs >= FIRST_FRAME_TIMEOUT_SEC * 1000) {
                        Limelog("Terminating connection due to lack of video traffic\n");
                        ListenerCallbacks.connectionTerminated(ML_ERROR_NO_VIDEO_TRAFFIC);
                        break;
                    }
                }

                // Receive timed out; try again
                continue;
            }
        }

        if (!receivedDataFromPeer) {
            receivedDataFromPeer = true;
            Limelog("Received first video packet after %d ms\n", waitingForVideoMs);

            firstDataTimeMs = PltGetMillis();
        }

#ifndef LC_FUZZING
        if (!isCrossNetwork && !receivedFullFrame) {
            if (PltGetMillis() - firstDataTimeMs >= FIRST_FRAME_TIMEOUT_SEC * 1000) {
                Limelog("Terminating connection due to lack of a successful video frame\n");
                ListenerCallbacks.connectionTerminated(ML_ERROR_NO_VIDEO_FRAME);
                break;
            }
        }
#endif

        if (err < minSize) {
            // Runt packet
            if (isCrossNetwork && !handleCrossNetworkStartup(PltGetMillis())) {
                break;
            }
            continue;
        }

        // Decrypt the packet into the buffer if encryption is enabled
        if (encrypted) {
            PENC_VIDEO_HEADER encHeader = (PENC_VIDEO_HEADER)encryptedBuffer;

            // If this frame is below our current frame number, discard it before decryption
            // to save CPU cycles decrypting FEC shards for a frame we already reassembled.
            //
            // Since this is happening _before_ decryption, this packet is not trusted yet.
            // It's imperative that we do not mutate any state based on this packet until
            // after it has been decrypted successfully!
            //
            // It's possible for an attacker to inject a fake packet that has any value of
            // header fields they want, however this provides them no benefit because we will
            // simply drop said packet here (if it's below the current frame number) or it
            // will pass this check and be dropped during decryption (if contents is tampered)
            // or after decryption in the RTP queue (if it's a replay of a previous authentic
            // packet from the host).
            //
            // In short, an attacker spoofing this value via MITM or sending malicious values
            // impersonating the host from off-link doesn't gain them anything. If they have
            // a true MITM, they can DoS our connection by just dropping all our traffic, so
            // tampering with packets to fail this check doesn't accomplish anything they
            // couldn't already do. If they're not on-link, we just throw their malicious
            // traffic away (as mentioned in the paragraph above) and continue accepting
            // legitmate video traffic.
            if (encHeader->frameNumber && LE32(encHeader->frameNumber) < RtpvGetCurrentFrameNumber(&rtpQueue)) {
                if (isCrossNetwork && !handleCrossNetworkStartup(PltGetMillis())) {
                    break;
                }
                continue;
            }

            if (!PltDecryptMessage(decryptionCtx, ALGORITHM_AES_GCM, 0,
                                   (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                                   encHeader->iv, sizeof(encHeader->iv),
                                   encHeader->tag, sizeof(encHeader->tag),
                                   ((unsigned char*)(encHeader + 1)), err - sizeof(ENC_VIDEO_HEADER), // The ciphertext is after the header
                                   (unsigned char*)buffer, &err)) {
                Limelog("Failed to decrypt video packet!\n");
                if (isCrossNetwork && !handleCrossNetworkStartup(PltGetMillis())) {
                    break;
                }
                continue;
            }
        }

        // Convert fields to host byte-order
        packet = (PRTP_PACKET)&buffer[0];
        packet->sequenceNumber = BE16(packet->sequenceNumber);
        packet->timestamp = BE32(packet->timestamp);
        packet->ssrc = BE32(packet->ssrc);

        queueStatus = RtpvAddPacket(&rtpQueue, packet, err, (PRTPV_QUEUE_ENTRY)&buffer[decryptedSize]);

        if (queueStatus == RTPF_RET_QUEUED) {
            // The queue owns the buffer
            buffer = NULL;
        }

        // Check after processing this packet so an IDR completed by the
        // boundary datagram is observed before declaring failure.
        if (isCrossNetwork && !handleCrossNetworkStartup(PltGetMillis())) {
            break;
        }
    }

    if (buffer != NULL) {
        free(buffer);
    }

    if (encryptedBuffer != NULL) {
        free(encryptedBuffer);
    }
}

void notifyKeyFrameReceived(void) {
    // Remember that we got a full frame successfully
    if (!receivedFullFrame) {
        receivedFullFrame = true;
        if (firstDataTimeMs != 0) {
            uint64_t now = PltGetMillis();
            Limelog("Received first complete video frame after %llu ms (startup IDR requests=%u, video packets=%u, FEC failed=%u)\n",
                    (unsigned long long) (now - firstDataTimeMs),
                    startupIdrRequestCount,
                    (unsigned int) rtpQueue.stats.packetCountVideo,
                    (unsigned int) rtpQueue.stats.packetCountFecFailed);
        }
    }
}

// Decoder thread proc
static void VideoDecoderThreadProc(void* context) {
    while (!PltIsThreadInterrupted(&decoderThread)) {
        VIDEO_FRAME_HANDLE frameHandle;
        PDECODE_UNIT decodeUnit;

        if (!LiWaitForNextVideoFrame(&frameHandle, &decodeUnit)) {
            return;
        }

        LiCompleteVideoFrame(frameHandle, VideoCallbacks.submitDecodeUnit(decodeUnit));
    }
}

// Read the first frame of the video stream
int readFirstFrame(void) {
    // All that matters is that we close this socket.
    // This starts the flow of video on Gen 3 servers.

    closeSocket(firstFrameSocket);
    firstFrameSocket = INVALID_SOCKET;

    return 0;
}

// Terminate the video stream
void stopVideoStream(void) {
    if (!receivedDataFromPeer) {
        Limelog("No video traffic was ever received from the host!\n");
    }

    VideoCallbacks.stop();

    // Wake up client code that may be waiting on the decode unit queue
    stopVideoDepacketizer();

    if (pingThreadStarted) {
        PltInterruptThread(&udpPingThread);
    }
    PltInterruptThread(&receiveThread);
    if ((VideoCallbacks.capabilities & (CAPABILITY_DIRECT_SUBMIT | CAPABILITY_PULL_RENDERER)) == 0) {
        PltInterruptThread(&decoderThread);
    }

    if (firstFrameSocket != INVALID_SOCKET) {
        shutdownTcpSocket(firstFrameSocket);
    }

    if (pingThreadStarted) {
        PltJoinThread(&udpPingThread);
        pingThreadStarted = false;
    }
    PltJoinThread(&receiveThread);
    if ((VideoCallbacks.capabilities & (CAPABILITY_DIRECT_SUBMIT | CAPABILITY_PULL_RENDERER)) == 0) {
        PltJoinThread(&decoderThread);
    }

    if (firstFrameSocket != INVALID_SOCKET) {
        closeSocket(firstFrameSocket);
        firstFrameSocket = INVALID_SOCKET;
    }
    if (rtpSocket != INVALID_SOCKET) {
        closeSocket(rtpSocket);
        rtpSocket = INVALID_SOCKET;
    }

    VideoCallbacks.cleanup();
}

// Start the video stream
int startVideoStream(void* rendererContext, int drFlags) {
    int err;

    firstFrameSocket = INVALID_SOCKET;

    // This must be called before the decoder thread starts submitting
    // decode units
    LC_ASSERT(NegotiatedVideoFormat != 0);
    err = VideoCallbacks.setup(NegotiatedVideoFormat, StreamConfig.width,
        StreamConfig.height, StreamConfig.fps, rendererContext, drFlags);
    if (err != 0) {
        return err;
    }

    rtpSocket = INVALID_SOCKET;
    if (!isCrossNetwork) {
        rtpSocket = bindUdpSocket(RemoteAddr.ss_family, &LocalAddr, AddrLen,
                                  RTP_RECV_PACKETS_BUFFERED * (StreamConfig.packetSize + MAX_RTP_HEADER_SIZE),
                                  SOCK_QOS_TYPE_VIDEO);
        if (rtpSocket == INVALID_SOCKET) {
            VideoCallbacks.cleanup();
            return LastSocketError();
        }
    }

    VideoCallbacks.start();

    // [GA] Cross-network mode: drain stale packets before starting receiver.
    //
    // The pitcher starts encoding during RTSP ANNOUNCE (session::start()),
    // well before the catcher finishes RTSP handshake. During setup()/start(),
    // video shards accumulate in the ICE/SCTP receive ring buffer (512 slots).
    // If we start receiving immediately, the depacketizer gets flooded with
    // mid-stream packets — the initial VPS/SPS/PPS/IDR were already overwritten
    // by newer data.
    //
    // Drain the buffer to discard stale packets, then request a fresh IDR frame
    // via the control channel (Phase 3 ENet over ICE is now operational, so
    // LiRequestIdrFrame() reaches the host correctly).
    int drained = 0;
    if (isCrossNetwork) {
        uint8_t drainBuf[2048];
        while (nt_recv(g_VideoIceConn, drainBuf, sizeof(drainBuf), 0) > 0) {
            drained++;
        }
        if (drained > 0) {
            Limelog("Drained %d stale video packets from ICE buffer before receiver start\n", drained);
        }
    }

    err = PltCreateThread("VideoRecv", VideoReceiveThreadProc, NULL, &receiveThread);
    if (err != 0) {
        VideoCallbacks.stop();
        closeSocket(rtpSocket);
        VideoCallbacks.cleanup();
        return err;
    }

    if ((VideoCallbacks.capabilities & (CAPABILITY_DIRECT_SUBMIT | CAPABILITY_PULL_RENDERER)) == 0) {
        err = PltCreateThread("VideoDec", VideoDecoderThreadProc, NULL, &decoderThread);
        if (err != 0) {
            VideoCallbacks.stop();
            PltInterruptThread(&receiveThread);
            PltJoinThread(&receiveThread);
            closeSocket(rtpSocket);
            VideoCallbacks.cleanup();
            return err;
        }
    }

    if (!isCrossNetwork) {
        if (AppVersionQuad[0] == 3) {
            // Connect this socket to open port 47998 for our ping thread
            firstFrameSocket = connectTcpSocket(&RemoteAddr, AddrLen,
                                                FIRST_FRAME_PORT, FIRST_FRAME_TIMEOUT_SEC);
            if (firstFrameSocket == INVALID_SOCKET) {
                VideoCallbacks.stop();
                stopVideoDepacketizer();
                PltInterruptThread(&receiveThread);
                if ((VideoCallbacks.capabilities & (CAPABILITY_DIRECT_SUBMIT | CAPABILITY_PULL_RENDERER)) == 0) {
                    PltInterruptThread(&decoderThread);
                }
                PltJoinThread(&receiveThread);
                if ((VideoCallbacks.capabilities & (CAPABILITY_DIRECT_SUBMIT | CAPABILITY_PULL_RENDERER)) == 0) {
                    PltJoinThread(&decoderThread);
                }
                closeSocket(rtpSocket);
                VideoCallbacks.cleanup();
                return LastSocketError();
            }
        }

        // Start pinging before reading the first frame so GFE knows where
        // to send UDP data
        err = PltCreateThread("VideoPing", VideoPingThreadProc, NULL, &udpPingThread);
        if (err == 0) {
            pingThreadStarted = true;
        }
    } else {
        err = 0;  // Cross-network: no ping thread needed

        startupWaitStartMs = PltGetMillis();
        lastStartupIdrRequestMs = startupWaitStartMs;
        startupIdrRequestCount = 0;

        // [GA] The drain above discarded stale packets including the initial IDR
        // frame. Request a fresh IDR via the control channel (now operational)
        // so the decoder gets a keyframe immediately.
        if (drained > 0) {
            Limelog("Requesting IDR frame after draining %d stale packets\n", drained);
            LiRequestIdrFrame();
            startupIdrRequestCount = 1;
            lastStartupIdrRequestMs = PltGetMillis();
        }
    }
    if (err != 0) {
        VideoCallbacks.stop();
        stopVideoDepacketizer();
        PltInterruptThread(&receiveThread);
        if ((VideoCallbacks.capabilities & (CAPABILITY_DIRECT_SUBMIT | CAPABILITY_PULL_RENDERER)) == 0) {
            PltInterruptThread(&decoderThread);
        }
        PltJoinThread(&receiveThread);
        if ((VideoCallbacks.capabilities & (CAPABILITY_DIRECT_SUBMIT | CAPABILITY_PULL_RENDERER)) == 0) {
            PltJoinThread(&decoderThread);
        }
        closeSocket(rtpSocket);
        if (firstFrameSocket != INVALID_SOCKET) {
            closeSocket(firstFrameSocket);
            firstFrameSocket = INVALID_SOCKET;
        }
        VideoCallbacks.cleanup();
        return err;
    }

    if (AppVersionQuad[0] == 3) {
        // Read the first frame to start the flow of video
        err = readFirstFrame();
        if (err != 0) {
            stopVideoStream();
            return err;
        }
    }

    return 0;
}

const RTP_VIDEO_STATS* LiGetRTPVideoStats(void) {
    return &rtpQueue.stats;
}
