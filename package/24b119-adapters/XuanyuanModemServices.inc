// SPDX-License-Identifier: BSD-2-Clause-Patent

enum : uint32_t {
    kAppsNode = 1, kMpssNode = 0, kBroadcast = UINT32_MAX, kControl = 0xfffffffe,
    kData = 1, kHello = 2, kBye = 3, kNewServer = 4, kDelServer = 5, kDelClient = 6,
    kResumeTx = 7, kNewLookup = 10,
    kPdPort = 0x4010, kRmtfsPort = 0x4011, kDhmsPort = 0x4012, kLicPort = 0x4013,
    kImssPort = 0x4014, kImssService = 18u,
    kLocPort = 0x4015, kLocService = 16u, kLocVersion = 2u,
    kTftpPortBase = 0x4020, kTftpPortCount = 16,
};
constexpr uint32_t kLicService = 0x423;
struct QrtrHeader { uint32_t version, type, srcNode, srcPort, confirm, size, dstNode, dstPort; };
struct QrtrControl { uint32_t type, fields[4]; };
static_assert(sizeof(QrtrHeader) == 32 && sizeof(QrtrControl) == 20);

uint16_t read16(const uint8_t *p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
uint32_t read32(const uint8_t *p) { return read16(p) | (uint32_t(read16(p + 2)) << 16); }
void write16(uint8_t *p, uint16_t n) { p[0] = n; p[1] = n >> 8; }

bool queueQrtr(Modem &m, uint32_t type, uint32_t src, uint32_t node, uint32_t dst,
               const void *data, unsigned length)
{
    if (length > kQrtrPacket - sizeof(QrtrHeader) || m.txCount == kTxSlots) return false;
    auto &entry = m.tx[(m.txHead + m.txCount) % kTxSlots];
    const QrtrHeader header = {1, type, kAppsNode, src, 0, length, node, dst};
    const unsigned payload = (length + 3u) & ~3u;
    memcpy(entry.bytes, &header, sizeof(header));
    if (length) memcpy(entry.bytes + sizeof(header), data, length);
    memset(entry.bytes + sizeof(header) + length, 0, payload - length);
    entry.length = sizeof(header) + payload;
    ++m.txCount;
    if (type == kData && src == kPdPort && !m.pdReplyLogged) {
        m.pdReplyLogged = true;
        kprintf("XGPU XBB PD first reply\n");
    }
    return true;
}

bool controlTo(Modem &m, uint32_t node, uint32_t type,
               uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, uint32_t d = 0)
{
    const QrtrControl msg = {type, {a, b, c, d}};
    return queueQrtr(m, type, kControl, node, kControl, &msg, sizeof(msg));
}

void sendQmi(uint32_t src, uint32_t node, uint32_t port, const void *data, uint32_t length)
{
    if (gModem && gModem->channel && gModem->channel->up && node != kAppsNode)
        (void)queueQrtr(*gModem, kData, src, node, port, data, length);
}

bool sendIpaQmi(void *context, uint32_t node, uint32_t port, const void *data, unsigned length)
{
    auto &m = *static_cast<Modem *>(context);
    return m.channel && m.channel->up && node != kAppsNode &&
        queueQrtr(m, kData, kXuanyuanIpaPort, node, port, data, length);
}

bool sendLocQmi(void *context, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length)
{
    auto &m = *static_cast<Modem *>(context);
    return m.channel && m.channel->up && node == kMpssNode &&
        queueQrtr(m, kData, kLocPort, node, port, data, length);
}

bool isLocServer(uint32_t service, uint32_t node, uint32_t instance)
{
    return service == kLocService && node == kMpssNode && (instance & 0xffu) == kLocVersion;
}

void deleteClient(uint32_t port)
{
    if (gModem && gModem->channel && gModem->channel->up)
        (void)controlTo(*gModem, kMpssNode, kDelClient, kAppsNode, port);
}

#include "XuanyuanModemQmi.inc"
#include "XuanyuanModemTftp.inc"

void updateStage(Modem &m)
{
    uint32_t mask = 0;
    for (unsigned i = 0; i < m.serverCount; ++i) {
        switch (m.servers[i].service) {
        case 2: mask |= 1; break;
        case 3: mask |= 2; break;
        case 11: mask |= 4; break;
        }
    }
    const uint32_t stage = mask == 7 ? 2 : 1;
    const bool stageChanged = __atomic_exchange_n(&gBootStage, stage, __ATOMIC_ACQ_REL) != stage;
    if (stageChanged) coachz_baseband_set_bootstage(stage);
    const bool firstDiscovery = m.serverCount && !m.qrtrDiscovered;
    if (firstDiscovery) m.qrtrDiscovered = true;
    if (stageChanged || firstDiscovery)
        kprintf("XGPU XBB QRTR ready svcs=%u mask=0x%x bootstage=%u\n", m.serverCount, mask, stage);
}

void removeServer(Modem &m, unsigned index)
{
    const auto server = m.servers[index];
    m.servers[index] = m.servers[--m.serverCount];
    if (server.service == kXuanyuanIpaService && server.instance == kXuanyuanIpaRemoteInstance)
        xuanyuan_ipa_server(server.node, server.port, false);
    if (server.service == kImssService && server.node == m.imss.node && server.port == m.imss.port) {
        imssEndpoint(m, 0, 0);
        for (unsigned i = 0; i < m.serverCount; ++i) {
            if (m.servers[i].service == kImssService && m.servers[i].node == kMpssNode) {
                imssEndpoint(m, m.servers[i].node, m.servers[i].port);
                break;
            }
        }
    }
    if (isLocServer(server.service, server.node, server.instance)) {
        xuanyuan_gps_server(server.node, server.port, server.instance, false);
        for (unsigned i = 0; i < m.serverCount; ++i) {
            const auto &candidate = m.servers[i];
            if (isLocServer(candidate.service, candidate.node, candidate.instance)) {
                xuanyuan_gps_server(candidate.node, candidate.port, candidate.instance, true);
                break;
            }
        }
    }
    coachz_baseband_del_server(server.service, server.node, server.port);
    __atomic_store_n(&gServerCount, m.serverCount, __ATOMIC_RELEASE);
}

void forgetServers(Modem &m, const uint32_t *node = nullptr)
{
    for (unsigned i = m.serverCount; i > 0; --i)
        if (!node || m.servers[i - 1].node == *node) removeServer(m, i - 1);
    if (!node || *node == kMpssNode) imssEndpoint(m, 0, 0);
    for (auto &file : m.efs)
        if (!node || file.node == *node) file.open = false;
    resetRmtfsAllocationIfClosed(m);
    tftpForget(m, node);
}

void announce(Modem &m, uint32_t service = 0, uint32_t dstNode = kBroadcast)
{
    if (!service || service == 64) (void)controlTo(m, dstNode, kNewServer, 64, 0x101, kAppsNode, kPdPort);
    if ((!service || service == kXuanyuanIpaService) && xuanyuan_ipa_available()) {
        const bool sent = controlTo(m, dstNode, kNewServer, kXuanyuanIpaService, kXuanyuanIpaInstance,
                                    kAppsNode, kXuanyuanIpaPort);
        if (dstNode == kBroadcast || dstNode == kMpssNode) m.ipaAnnounced |= sent;
    }
    if (!service || service == 14) (void)controlTo(m, dstNode, kNewServer, 14, 1, kAppsNode, kRmtfsPort);
    if (!service || service == 52) (void)controlTo(m, dstNode, kNewServer, 52, 0x101, kAppsNode, kDhmsPort);
    if (!service || service == kLicService) (void)controlTo(m, dstNode, kNewServer, kLicService, 1, kAppsNode, kLicPort);
    if (!service || service == 4096)
        for (uint32_t i = 0; i < kTftpPortCount; ++i)
            (void)controlTo(m, dstNode, kNewServer, 4096, i + 1, kAppsNode, kTftpPortBase + i);
}

bool remoteServerControl(const QrtrControl &msg, unsigned size)
{
    return size >= 16 && msg.fields[2] != kAppsNode && msg.fields[0] && msg.fields[3];
}

void traceQrtr(const QrtrHeader &h, const QrtrControl &msg)
{
    char entry[64];
    int count;
    if (h.type == kData) {
        count = snprintf(entry, sizeof(entry), "D:%u:%x->%x/s%u ", h.srcNode, h.srcPort, h.dstPort, h.size);
    } else if (h.type == msg.type && (h.type == kNewServer || h.type == kDelServer) && h.size >= sizeof(msg)) {
        count = snprintf(entry, sizeof(entry), "C%u:%u/%u:%x@%u:%x ",
                         h.type, msg.fields[0], msg.fields[1], h.srcPort, msg.fields[2], msg.fields[3]);
    } else if (h.type == kNewLookup && h.type == msg.type && h.size >= 8) {
        count = snprintf(entry, sizeof(entry), "C%u:%u/%u:%x@%u:%x ",
                         h.type, msg.fields[0], msg.fields[1], h.srcPort, h.srcNode, h.srcPort);
    } else {
        count = snprintf(entry, sizeof(entry), "C%u:%u:%x/%u ", h.type, h.srcNode, h.srcPort, h.size);
    }
    const unsigned length = __atomic_load_n(&gQrtrTraceLen, __ATOMIC_RELAXED);
    if (count <= 0 || unsigned(count) >= sizeof(entry) || unsigned(count) >= sizeof(gQrtrTrace) - length)
        return;
    // The published prefix is immutable. The reader provides its own terminator.
    memcpy(gQrtrTrace + length, entry, count + 1);
    __atomic_store_n(&gQrtrTraceLen, length + count, __ATOMIC_RELEASE);
}

void receiveQrtr(void *context, QcomGlinkChannel *channel, const uint8_t *data, uint32_t length)
{
    auto &m = *static_cast<Modem *>(context);
    const auto received = __atomic_fetch_add(&gQrtrRx, 1u, __ATOMIC_RELAXED);
    QrtrHeader h;
    if (length < sizeof(h)) {
        __atomic_fetch_add(&gQrtrDrop, 1u, __ATOMIC_RELAXED);
        return;
    }
    memcpy(&h, data, sizeof(h));
    if (h.version != 1 || h.size > length - sizeof(h)) {
        __atomic_fetch_add(&gQrtrDrop, 1u, __ATOMIC_RELAXED);
        return;
    }
    data += sizeof(h);
    QrtrControl msg = {};
    if (h.type != kResumeTx && (h.type != kData || h.dstPort == kControl) && h.size >= sizeof(msg.type))
        memcpy(&msg, data, h.size < sizeof(msg) ? h.size : sizeof(msg));
    if (received < 16) traceQrtr(h, msg);

    if (h.type == kResumeTx) return;
    if (h.confirm) {
        const uint32_t localNode = h.dstNode == kBroadcast ? kAppsNode : h.dstNode;
        const QrtrControl resume = {kResumeTx, {localNode, h.dstPort, 0, 0}};
        (void)queueQrtr(m, kResumeTx, h.dstPort, h.srcNode, h.srcPort, &resume, sizeof(resume));
    }
    if (h.type == kData && h.dstPort != kControl) {
        if (h.dstPort == kLocPort) {
            if (h.srcNode == kMpssNode) xuanyuan_gps_receive(h.srcPort, data, h.size);
            return;
        }
        if (h.dstPort == kImssPort) {
            imssReceive(m, h, data);
            return;
        }
        if (h.dstPort == kXuanyuanIpaPort) {
            xuanyuan_ipa_qmi(h.srcNode, h.srcPort, data, h.size);
            return;
        }
        if (h.dstPort >= kTftpPortBase && h.dstPort < kTftpPortBase + kTftpPortCount) {
            tftpRequest(m, h, data, h.size);
            return;
        }
        if (h.dstPort == kPdPort || h.dstPort == kRmtfsPort || h.dstPort == kDhmsPort || h.dstPort == kLicPort) {
            if (h.size < 7 || data[0] != 0 || read16(data + 5) != h.size - 7) return;
            if (h.dstPort == kPdPort) pdRequest(m, h, data, h.size - 7);
            else if (h.dstPort == kDhmsPort) dhmsRequest(m, h, data, h.size - 7);
            else if (h.dstPort == kLicPort) licRequest(m, h, data, h.size - 7);
            else rmtfsRequest(m, h, data, h.size - 7);
        } else {
            (void)coachz_baseband_qrtr(h.dstPort, h.srcNode, h.srcPort, data, h.size);
        }
        return;
    }
    switch (msg.type) {
    case kHello:
        __atomic_fetch_add(&gQrtrHello, 1u, __ATOMIC_RELAXED);
        if (channel->up && !m.hello && controlTo(m, h.srcNode, kHello)) m.hello = true;
        announce(m, 0, h.srcNode);
        break;
    case kBye:
        forgetServers(m, &h.srcNode);
        updateStage(m);
        if (!m.serverCount) {
            xuanyuan_ipa_link_down();
            m.hello = false;
        }
        break;
    case kNewLookup:
        __atomic_fetch_add(&gQrtrLookups, 1u, __ATOMIC_RELAXED);
        if (h.size >= 8) announce(m, msg.fields[0], h.srcNode);
        break;
    case kDelClient:
        if (h.size < 12) break;
        // An RMTFS caller ID belongs to the remote node and can outlive this port.
        for (auto &t : m.tftp)
            if (t.peer.peerNode == msg.fields[0] && t.peer.port == msg.fields[1]) tftpReset(m, t);
        break;
    case kNewServer:
    case kDelServer: {
        if (!remoteServerControl(msg, h.size)) break;
        const auto service = msg.fields[0], instance = msg.fields[1], node = msg.fields[2], port = msg.fields[3];
        unsigned i = 0;
        while (i < m.serverCount &&
               (m.servers[i].service != service || m.servers[i].node != node || m.servers[i].port != port)) ++i;
        if (msg.type == kDelServer) {
            if (i < m.serverCount) removeServer(m, i);
        } else if (i < m.serverCount) {
            if (m.servers[i].instance != instance) {
                if (service == kXuanyuanIpaService && m.servers[i].instance == kXuanyuanIpaRemoteInstance)
                    xuanyuan_ipa_server(node, port, false);
                if (isLocServer(service, node, m.servers[i].instance))
                    xuanyuan_gps_server(node, port, m.servers[i].instance, false);
                m.servers[i].instance = instance;
                coachz_baseband_new_server(service, instance, node, port);
            }
        } else if (i < sizeof(m.servers) / sizeof(m.servers[0])) {
            m.servers[m.serverCount++] = {service, instance, node, port};
            __atomic_store_n(&gServerCount, m.serverCount, __ATOMIC_RELEASE);
            if (m.serverCount > __atomic_load_n(&gQrtrSrvPeak, __ATOMIC_RELAXED))
                __atomic_store_n(&gQrtrSrvPeak, m.serverCount, __ATOMIC_RELAXED);
            coachz_baseband_new_server(service, instance, node, port);
        }
        if (msg.type == kNewServer && service == kImssService && node == kMpssNode &&
            !m.imss.port && i < m.serverCount)
            imssEndpoint(m, node, port);
        if (msg.type == kNewServer && service == kXuanyuanIpaService &&
            instance == kXuanyuanIpaRemoteInstance)
            xuanyuan_ipa_server(node, port, true);
        if (msg.type == kNewServer)
            for (unsigned j = 0; j < m.serverCount; ++j) {
                const auto &candidate = m.servers[j];
                if (isLocServer(candidate.service, candidate.node, candidate.instance)) {
                    xuanyuan_gps_server(candidate.node, candidate.port, candidate.instance, true);
                    break;
                }
            }
        updateStage(m);
        break;
    }
    }
}

void qrtrChannel(void *context, QcomGlinkChannel *, int up)
{
    auto &m = *static_cast<Modem *>(context);
    const auto previous = __atomic_exchange_n(&gGlinkUp, uint32_t(up != 0), __ATOMIC_ACQ_REL);
    if (up && !previous) kprintf("XGPU XBB GLINK ipcrtr up\n");
    if (!up) {
        m.ipaAnnounced = false;
        xuanyuan_ipa_link_down();
        forgetServers(m);
        updateStage(m);
        m.hello = false;
        m.txHead = m.txCount = 0;
    }
}

int setupSmp(Modem &m)
{
    auto *out = reinterpret_cast<volatile uint32_t *>(reserveItem(m, kSmpOut, QCOM_SMP2P_ITEM_BYTES));
    if (!out) return ENOMEM;
    auto *previous = m.smp.in;
    qcom_smp2p_init_out(&m.smp, out, QCOM_SMEM_HOST_APPS, kRemote);
    m.smp.in = previous;
    // AP publishes master-kernel. MPSS publishes slave-kernel in item 435.
    if (qcom_smp2p_add_entry(&m.smp, "master-kernel") < 0) return ENOSPC;
    m.ipaSmpOut = qcom_smp2p_add_entry(&m.smp, "ipa");
    m.ipcc.write(QCOM_IPCC_RECV_ENABLE, kSmpBell);
    m.ipcc.write(QCOM_IPCC_RECV_ENABLE, kGlinkBell);
    return 0;
}

void updateIpaSmp(Modem &m, bool notify)
{
    if (m.ipaSmpOut < 0) return;
    const uint32_t outgoing = xuanyuan_ipa_smp2p(m.ipaSmpIn, m.ipaSmpSeen);
    const bool changed = qcom_smp2p_update(&m.smp, m.ipaSmpOut, 3, outgoing);
    if (notify && (changed || m.ipaSmpSeen)) m.ipcc.write(QCOM_IPCC_SEND, kSmpBell);
}

int setupGlink(Modem &m, volatile uint8_t *rx, uint32_t rxBytes)
{
    auto *descriptor = reinterpret_cast<volatile uint32_t *>(reserveItem(m, kGlinkDesc, 32));
    constexpr uint32_t fifoBytes = 0x4000;
    auto *tx = reserveItem(m, kGlinkTx, fifoBytes);
    if (!descriptor || !tx) return ENOMEM;

    // SMEM zeros new items. On an existing descriptor, GLINK resets only our TX head and RX tail.
    qcom_glink_init(&m.glink, {descriptor + 1, descriptor, tx, fifoBytes},
                    {descriptor + 3, descriptor + 2, rx, rxBytes}, ringGlink, &m);
    const QcomGlinkClient client = {qrtrChannel, receiveQrtr};
    // The ipcrtr transport advertises its case-sensitive GLINK channel as IPCRTR.
    m.channel = qcom_glink_channel(&m.glink, "IPCRTR", kQrtrPacket, kQrtrIntents, m.rxIntents, &client, &m, 1);
    if (!m.channel) return ENOMEM;
    m.glinkReady = true;
    __atomic_store_n(&gGlinkInit, 1u, __ATOMIC_RELEASE);
    kprintf("XGPU XBB GLINK init rx=%u smp2p=0x%x\n", rxBytes, m.slave);
    return 0;
}

void logIpaSummary(thread_call_param_t, thread_call_param_t param)
{
    xuanyuan_ipa_log_summary();
    thread_call_free(static_cast<thread_call_t>(param));
}

void scheduleIpaSummary()
{
    uint64_t deadline;
    // Use boot uptime so the summary falls after launchd's initial log burst.
    nanoseconds_to_absolutetime(40ull * NSEC_PER_SEC, &deadline);
    const auto call = thread_call_allocate(logIpaSummary, nullptr);
    thread_call_enter1_delayed(call, call, deadline);
}

int flushQrtr(Modem &m)
{
    int sentCount = 0;
    for (unsigned i = 0; m.channel->up && m.txCount && i < kTxSlots; ++i) {
        auto &packet = m.tx[m.txHead];
        const int sent = qcom_glink_send(&m.glink, m.channel, packet.bytes, packet.length);
        if (sent == QcomGlinkAgain) break;
        if (sent != 0) return -EIO;
        m.txHead = (m.txHead + 1) % kTxSlots;
        --m.txCount;
        ++sentCount;
    }
    return sentCount;
}

int pollLink(Modem &m)
{
    // Acknowledge only the modem client. ADSP and other clients own their signals.
    for (unsigned i = 0; i < 8; ++i) {
        const auto id = m.ipcc.read(QCOM_IPCC_RECV_ID);
        if (id != kSmpBell && id != kGlinkBell) break;
        m.ipcc.write(QCOM_IPCC_RECV_CLEAR, id);
    }
    if (!m.smp.in)
        m.smp.in = reinterpret_cast<volatile uint32_t *>(findItem(m, kSmpIn, QCOM_SMP2P_ITEM_BYTES));
    uint32_t changed = 0;
    if (m.smp.in && qcom_smp2p_service(&m.smp, "slave-kernel", &m.slave, &changed))
        m.ipcc.write(QCOM_IPCC_SEND, kSmpBell);
    if (m.smp.in && !qcom_smp2p_check_in(m.smp.in, QCOM_SMEM_HOST_APPS, kRemote)) {
        const int ipaEntry = qcom_smp2p_find_in(&m.smp, "ipa");
        if (ipaEntry < 0 && m.ipaSmpSeen) {
            m.ipaSmpSeen = false;
            m.ipaSmpIn = 0;
            xuanyuan_ipa_smp2p(0, false);
        } else if (ipaEntry >= 0) {
            const auto current = qcom_smp2p_in_value(&m.smp, ipaEntry);
            if (!m.ipaSmpSeen || current != m.ipaSmpIn) {
                m.ipaSmpSeen = true;
                m.ipaSmpIn = current;
                updateIpaSmp(m, true);
            }
        }
    }
    if (changed & kSmpMask)
        __atomic_store_n(&gSmpState, m.slave & kSmpMask, __ATOMIC_RELEASE);
    if (changed) kprintf("XGPU XBB SMP2P state=0x%x\n", m.slave);
    if (m.slave & kFatal) {
        captureCrashReason(m);
        return -EIO;
    }
    if (!m.glinkReady) {
        if (!(m.slave & kReady)) return 5;
        uint32_t rxBytes = 0;
        auto *rx = findItem(m, kGlinkRx, 1024, &rxBytes);
        if (!rx) return 5;
        if (setupGlink(m, rx, rxBytes)) return -ENOMEM;
    }
    const int work = qcom_glink_poll(&m.glink);
    __atomic_store_n(&gGlinkVer, uint32_t(m.glink.version_agreed), __ATOMIC_RELEASE);
    __atomic_store_n(&gGlinkRxMsgs, m.glink.rx_messages, __ATOMIC_RELEASE);
    __atomic_store_n(&gGlinkTxMsgs, m.glink.tx_messages, __ATOMIC_RELEASE);
    __atomic_store_n(&gGlinkRxData, m.glink.rx_data, __ATOMIC_RELEASE);
    if (work < 0) return -EIO;
    if (m.channel->up && !m.hello && controlTo(m, kBroadcast, kHello)) {
        m.hello = true;
        announce(m);
    }
    if (m.channel->up && !m.ipaAnnounced && xuanyuan_ipa_available()) announce(m, kXuanyuanIpaService);
    const bool ipaWork = xuanyuan_ipa_poll(__atomic_load_n(&gReceiveIp, __ATOMIC_ACQUIRE));
    if (m.channel->up) imssPoll(m);
    xuanyuan_gps_poll(__atomic_load_n(&gBootStage, __ATOMIC_RELAXED));
    // The bridge hands off at most 16 sends plus 16 DEL_CLIENT records per poll.
    if (m.channel->up && !m.txCount) coachz_baseband_poll();
    const int sentCount = flushQrtr(m);
    if (sentCount < 0) return sentCount;
    if (work || changed || sentCount || ipaWork) m.idleMs = 0;
    const unsigned delay = ipaWork || m.idleMs < 100 ? 1 : (xuanyuan_ipa_busy() ? 4 : 10);
    if (m.idleMs < 100) m.idleMs += delay;
    tftpReap(m, delay);
    return delay;
}
