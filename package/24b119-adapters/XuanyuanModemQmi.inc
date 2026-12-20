// SPDX-License-Identifier: BSD-2-Clause-Patent

struct Field { const uint8_t *value; uint16_t length; };

bool findField(const uint8_t *p, unsigned length, uint8_t type, Field &field, bool required = true)
{
    field = {};
    while (length >= 3) {
        const unsigned size = read16(p + 1);
        if (size > length - 3) return false;
        if (p[0] == type) {
            if (field.value) return false;
            field = {p + 3, static_cast<uint16_t>(size)};
        }
        p += size + 3;
        length -= size + 3;
    }
    return !length && (!required || field.value);
}

struct QmiResponse {
    uint8_t bytes[192];
    unsigned size;

    void begin(const uint8_t *request, uint16_t error)
    {
        size = 7;
        memcpy(bytes, request, size);
        bytes[0] = 2;
        const uint16_t result[] = {uint16_t(error != 0), error};
        add(2, result, sizeof(result));
    }

    void beginInd(uint16_t message)
    {
        size = 7;
        bytes[0] = 0x04;
        write16(bytes + 1, 0);
        write16(bytes + 3, message);
        write16(bytes + 5, 0);
    }

    void add(uint8_t type, const void *value, uint16_t length)
    {
        if (length + 3u > sizeof(bytes) - size) return;
        bytes[size] = type;
        write16(bytes + size + 1, length);
        memcpy(bytes + size + 3, value, length);
        size += length + 3;
    }

    void send(Modem &m, const QrtrHeader &header)
    {
        write16(bytes + 5, size - 7);
        (void)queueQrtr(m, kData, header.dstPort, header.srcNode, header.srcPort, bytes, size);
    }
};

void licRequest(Modem &m, const QrtrHeader &header, const uint8_t *request, unsigned length)
{
    const uint32_t seq = __atomic_fetch_add(&gLicReqs, 1u, __ATOMIC_RELAXED) + 1u;
    const uint16_t message = read16(request + 3);
    __atomic_store_n(&gLicLastMsg, message, __ATOMIC_RELAXED);

    const uint8_t *tlvs = request + 7;
    uint16_t transactionId = 0, bufLen = 0;
    uint8_t isSecure = 0;
    Field field;
    if (findField(tlvs, length, 0x02, field) && field.length == 2)
        transactionId = read16(field.value);
    if (findField(tlvs, length, 0x03, field) && field.length == 1)
        isSecure = field.value[0];
    if (findField(tlvs, length, 0x04, field) && field.length >= 2)
        bufLen = read16(field.value);
    __atomic_store_n(&gLicLastSec, isSecure, __ATOMIC_RELAXED);
    __atomic_store_n(&gLicLastLen, bufLen, __ATOMIC_RELAXED);
    if (seq <= 4)
        kprintf("XGPU XBB LIC req#%u msg=0x%x tx=%u sec=%u len=%u\n",
                seq, message, transactionId, isSecure, bufLen);

    QmiResponse reply;
    if (message != 0x0020 && message != 0x0021) {
        reply.begin(request, 94);
        reply.send(m, header);
        return;
    }

    reply.begin(request, 0);
    const uint32_t status = 0;
    reply.add(0x10, &status, sizeof(status));
    reply.send(m, header);

    reply.beginInd(0x0020);
    const uint8_t bufValid = 0;
    const uint16_t emptyLen = 0;
    reply.add(0x01, &status, sizeof(status));
    reply.add(0x02, &transactionId, sizeof(transactionId));
    reply.add(0x03, &bufValid, sizeof(bufValid));
    reply.add(0x04, &emptyLen, sizeof(emptyLen));
    reply.send(m, header);
}

bool fieldEquals(const Field &f, const char *expected, bool trailingZero = false)
{
    const auto size = strlen(expected);
    return f.value && (f.length == size ||
        (trailingZero && f.length == size + 1 && f.value[size] == 0)) && memcmp(f.value, expected, size) == 0;
}

bool pdNamedService(const Field &service)
{
    if (!service.value || service.length < 2 || service.length > 64) return false;
    const unsigned bytes = service.length - (service.value[service.length - 1] == 0);
    if (bytes < 2) return false;
    for (unsigned i = 0; i < bytes; ++i)
        if (service.value[i] < 0x20 || service.value[i] > 0x7e) return false;
    return true;
}

void pdRequest(Modem &m, const QrtrHeader &header, const uint8_t *request, unsigned length)
{
    __atomic_fetch_add(&gPdReqs, 1u, __ATOMIC_RELAXED);
    QmiResponse reply;
    const auto message = read16(request + 3);
    Field service;
    const bool hasService = findField(request + 7, length, 1, service);
    // MPSS also uses 0x20 for indication registration, with no name or a binary flag.
    const bool namedLookup = message == 0x20 && hasService && pdNamedService(service);
    if (message == 0x20 && !namedLookup) {
        reply.begin(request, 0);
    } else if (message == 0x21 || namedLookup) {
        Field offsetField;
        if (!hasService || !service.length || service.length > 64) {
            reply.begin(request, 2);
            reply.send(m, header);
            return;
        }
        uint32_t offset = 0;
        if (findField(request + 7, length, 0x10, offsetField) && offsetField.length == 4)
            offset = read32(offsetField.value);
        constexpr const char *domains[] = {"msm/modem/root_pd", "msm/modem/oem_pd"};
        const bool root = fieldEquals(service, "tms/servreg", true) || fieldEquals(service, "gps/gps_service", true);
        const bool oem = fieldEquals(service, "tms/servreg", true) || fieldEquals(service, "oempd/srv1", true);
        const uint16_t total = unsigned(root) + unsigned(oem), revision = 1;
        reply.begin(request, 0);
        reply.add(0x10, &total, sizeof(total));
        reply.add(0x11, &revision, sizeof(revision));
        uint8_t list[96] = {};
        unsigned matched = 0, used = 1;
        for (unsigned i = 0; i < 2; ++i) {
            if (!(i ? oem : root) || matched++ < offset) continue;
            const unsigned bytes = strlen(domains[i]);
            list[used++] = bytes;
            memcpy(list + used, domains[i], bytes);
            used += bytes;
            const uint32_t instance = 180;
            memcpy(list + used, &instance, sizeof(instance));
            used += sizeof(instance) + 1 + sizeof(uint32_t);
            ++list[0];
        }
        if (list[0]) reply.add(0x12, list, used);
    } else {
        reply.begin(request, 94);
    }
    reply.send(m, header);
}

constexpr uint32_t kRmtfsSector = 512;

void resetRmtfsAllocationIfClosed(Modem &m)
{
    for (const auto &file : m.efs)
        if (file.open) return;
    m.rmtfsDmaBytes = 0;
}

bool ioVector(const Modem &m, const EfsFile &file, const Field &vectors, unsigned index, uint32_t &offset,
              uint32_t &dma, uint32_t &bytes)
{
    const auto *entry = vectors.value + 1 + 12 * index;
    const uint64_t at = uint64_t(read32(entry)) * kRmtfsSector;
    const uint64_t length = uint64_t(read32(entry + 8)) * kRmtfsSector;
    if (!length) {
        bytes = 0;
        return true;
    }
    uint32_t address = read32(entry + 4);
    if (address >= kRmtfs.base && address < kRmtfs.base + kRmtfs.size) address -= kRmtfs.base;
    if (at >= file.size || length > file.size - at ||
        address >= m.rmtfsDmaBytes || length > m.rmtfsDmaBytes - address)
        return false;
    offset = at;
    dma = address;
    bytes = length;
    return true;
}

int rmtfsTransfer(Modem &m, EfsFile &file, const uint8_t *tlvs, unsigned length)
{
    Field direction, vectors;
    if (!m.rmtfsDmaBytes || !findField(tlvs, length, 2, direction) || direction.length != 1 || direction.value[0] > 1 ||
        !findField(tlvs, length, 3, vectors) || !vectors.length || !vectors.value[0] ||
        vectors.length != 1 + 12 * vectors.value[0])
        return 2;
    const bool write = direction.value[0] == 1;
    uint32_t offset, dma, bytes, total = 0;
    for (unsigned i = 0; i < vectors.value[0]; ++i) {
        if (!ioVector(m, file, vectors, i, offset, dma, bytes) || bytes > kRmtfs.size - total)
            return 2;
        total += bytes;
    }
    if (!total) return 0;
    if (write && !file.overlay) {
        file.overlay = static_cast<uint8_t *>(IOMallocData(file.size));
        if (!file.overlay) return 1;
        if (file.snapshot) memcpy(file.overlay, file.snapshot, file.size);
        else bzero(file.overlay, file.size);
    }
    const auto *data = file.overlay ? file.overlay : file.snapshot;
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; i < vectors.value[0]; ++i) {
        if (!ioVector(m, file, vectors, i, offset, dma, bytes) || !bytes) continue;
        auto *shared = m.shared.base + dma;
        if (write) {
            for (unsigned byte = 0; byte < bytes; ++byte) file.overlay[offset + byte] = shared[byte];
        } else if (data) {
            xuanyuan_adsp_write_memory<false>(shared, data + offset, bytes);
        } else {
            xuanyuan_adsp_write_memory<true>(shared, nullptr, bytes);
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    __atomic_fetch_add(write ? &gRmtfsWrites : &gRmtfsReads, uint64_t(1), __ATOMIC_RELAXED);
    if (!m.rmtfsTransferLogged) {
        m.rmtfsTransferLogged = true;
        kprintf("XGPU XBB RMTFS first RW op=%s sectors=%u\n", write ? "write_ram" : "read", total / kRmtfsSector);
    }
    return 0;
}

void rmtfsRequest(Modem &m, const QrtrHeader &header, const uint8_t *request, unsigned length)
{
    QmiResponse reply;
    const uint8_t *tlvs = request + 7;
    const auto message = read16(request + 3);
    Field first;
    const bool hasFirst = findField(tlvs, length, 1, first);
    const bool hasCaller = hasFirst && first.length == 4;
    uint32_t caller = hasCaller ? read32(first.value) : 0;
    uint16_t error = 0;
    EfsFile *file = caller && caller <= kRmtfsFiles ? m.efs + caller - 1 : nullptr;
    // MPSS shares caller IDs across QRTR ports within its node.
    const bool validCaller = file && file->open && file->node == header.srcNode;
    if (message == 1) {
        __atomic_fetch_add(&gRmtfsOpens, 1u, __ATOMIC_RELAXED);
        caller = 0;
        constexpr const char *paths[kRmtfsFiles][3] = {
            {"/boot/modem_fs1", "modem_fs1", "modemst1"},
            {"/boot/modem_fs2", "modem_fs2", "modemst2"},
            {"/boot/modem_fsg", "modem_fsg", "fsg"},
            {"/boot/modem_fsc", "modem_fsc", "fsc"},
            {"/boot/modem_study", nullptr, nullptr},
            {"/boot/modem_tunning", nullptr, nullptr},
            {"/boot/modem_tng", nullptr, nullptr},
        };
        for (unsigned i = 0; hasFirst && i < kRmtfsFiles; ++i) {
            auto &part = m.efs[i];
            if (fieldEquals(first, paths[i][0], true) || (paths[i][1] &&
                (fieldEquals(first, paths[i][1], true) || fieldEquals(first, paths[i][2], true)))) {
                if (part.open && part.node != header.srcNode) break;
                part.node = header.srcNode;
                part.open = true;
                caller = i + 1;
                if (i < kEfsCount) __atomic_fetch_or(&gRmtfsOpenMask, 1u << i, __ATOMIC_RELAXED);
                break;
            }
        }
        if (!caller) error = 2;
    } else if (message == 4) {
        Field size;
        const uint32_t bytes = findField(tlvs, length, 2, size) && size.length == 4 ? read32(size.value) : 0;
        if (!hasCaller || (caller && !validCaller) || !bytes || bytes > kRmtfs.size)
            error = 2;
        else {
            m.rmtfsDmaBytes = bytes;
            __atomic_fetch_add(&gRmtfsAllocs, 1u, __ATOMIC_RELAXED);
        }
    } else if (!validCaller) {
        error = 2;
    } else if (message == 2) {
        file->open = false;
        resetRmtfsAllocationIfClosed(m);
    } else if (message == 3) {
        error = rmtfsTransfer(m, *file, tlvs, length);
    } else if (message != 5 && message != 6) {
        error = 94;
    }

    reply.begin(request, error);
    if (error) __atomic_fetch_add(&gRmtfsErrs, 1u, __ATOMIC_RELAXED);
    if (!error && message == 1) {
        reply.add(0x10, &caller, sizeof(caller));
        if (!m.rmtfsOpenLogged) {
            m.rmtfsOpenLogged = true;
            kprintf("XGPU XBB RMTFS first OPEN partition=%u\n", caller - 1);
        }
    }
    if (!error && message == 4) reply.add(0x10, &kRmtfs.base, sizeof(kRmtfs.base));
    if (!error && message == 5) {
        const uint8_t status = 0;
        reply.add(0x10, &status, sizeof(status));
    }
    reply.send(m, header);
}

bool dhmsUint32(const uint8_t *tlvs, unsigned length, uint8_t type, uint32_t &value, bool required = true)
{
    Field field;
    if (!findField(tlvs, length, type, field, required) || (field.value && field.length != 4)) return false;
    if (field.value) value = read32(field.value);
    return true;
}

bool dhmsAssign(Modem &m)
{
    Mapping slab = {};
    if (!slab.open(kDhms, kIOMapWriteCombineCache)) return false;
    zeroWcomb(slab.base, kDhms.size);
    __asm__ volatile("dsb sy" ::: "memory");
    slab.close();
    m.dhmsAssigned = assignMemory(m, kDhms, 3, 15);
    return m.dhmsAssigned;
}

bool dhmsRelease(Modem &m)
{
    if (!m.dhmsAssigned) return true;
    if (!assignMemory(m, kDhms, 15, 3)) {
        __atomic_fetch_add(&gDhmsErrs, 1u, __ATOMIC_RELAXED);
        return false;
    }
    m.dhmsAssigned = false;
    return true;
}

using DhmsAddress = uint8_t[13];

void dhmsAddress(DhmsAddress &info)
{
    // One QMI array entry, encoded as a little-endian u64 address followed by a u32 size.
    const uint32_t size = kDhms.size;
    info[0] = 1;
    memcpy(info + 1, &kDhms.base, sizeof(kDhms.base));
    memcpy(info + 9, &size, sizeof(size));
}

void dhmsRequest(Modem &m, const QrtrHeader &header, const uint8_t *request, unsigned length)
{
    constexpr uint16_t kAlloc = 0x0022, kFree = 0x0023, kQuery = 0x0024;
    const uint8_t *tlvs = request + 7;
    const auto message = read16(request + 3);
    uint32_t client = 0, proc = 0, bytes = 0, sequence = 0, alignment = 0;
    DhmsAddress address;
    dhmsAddress(address);
    uint16_t error = 0;
    bool releaseFailed = false;
    switch (message) {
    case kQuery:
        __atomic_fetch_add(&gDhmsQueries, 1u, __ATOMIC_RELAXED);
        if (!dhmsUint32(tlvs, length, 0x01, client) || !dhmsUint32(tlvs, length, 0x10, proc, false))
            error = 2;
        else
            bytes = client == 1 ? kDhms.size : 0;
        break;
    case kAlloc:
        if (!dhmsUint32(tlvs, length, 0x01, bytes) || !dhmsUint32(tlvs, length, 0x02, client) ||
            !dhmsUint32(tlvs, length, 0x03, proc, false) || !dhmsUint32(tlvs, length, 0x04, sequence) ||
            !dhmsUint32(tlvs, length, 0x11, alignment, false)) {
            error = 2;
        } else if (client != 1 || !bytes || bytes > kDhms.size ||
                   (m.dhmsAssigned && (m.dhmsNode != header.srcNode || m.dhmsProc != proc))) {
            error = 3;
        } else if (!m.dhmsAssigned) {
            // The fixed base is 4 MiB aligned, covering all Qualcomm alignment enum values.
            static_assert(kDhms.base % (4 * 1024 * 1024) == 0);
            if (!dhmsAssign(m)) {
                error = 1;
            } else {
                m.dhmsNode = header.srcNode;
                m.dhmsProc = proc;
                __atomic_fetch_add(&gDhmsAllocs, 1u, __ATOMIC_RELAXED);
            }
        }
        break;
    case kFree: {
        Field info;
        client = 1;
        proc = m.dhmsProc;
        if (!findField(tlvs, length, 0x01, info, false) ||
            !dhmsUint32(tlvs, length, 0x10, client, false) || !dhmsUint32(tlvs, length, 0x11, proc, false) ||
            (info.value && (info.length != sizeof(address) || memcmp(info.value, address, sizeof(address))))) {
            error = 2;
        } else if (m.dhmsAssigned && (client != 1 || m.dhmsNode != header.srcNode || m.dhmsProc != proc)) {
            error = 3;
        } else if (!dhmsRelease(m)) {
            error = 1;
            releaseFailed = true;
        }
        break;
    }
    default:
        error = 94;
        break;
    }
    if (error && !releaseFailed) __atomic_fetch_add(&gDhmsErrs, 1u, __ATOMIC_RELAXED);
    QmiResponse reply;
    reply.begin(request, error);
    if (!error && message == kQuery) reply.add(0x10, &bytes, sizeof(bytes));
    if (!error && message == kAlloc) {
        reply.add(0x10, &sequence, sizeof(sequence));
        reply.add(0x11, address, sizeof(address));
    }
    reply.send(m, header);
}

constexpr uint16_t kImssBindSub = 0x0098, kImssGetEnable = 0x0090;
constexpr uint16_t kImssEnableInd = 0x0091;
constexpr uint64_t kImssTimeoutMs = 3000, kImssRetryMs = 1000;

uint64_t imssNowMs()
{
    uint64_t now = 0, ns = 0;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &ns);
    return ns / 1000000ull;
}

const char *imssStateName(unsigned state)
{
    constexpr const char *names[] = {"idle", "pending", "ready", "partial", "skip", "fail"};
    return state < sizeof(names) / sizeof(names[0]) ? names[state] : "?";
}

void imssPublish(const ImssProbe &q)
{
    const auto &p = q.result[0];
    const uint32_t word = uint32_t(p.state) | (uint32_t(q.result[1].state) << 3) |
        (uint32_t(p.imsBefore + 1) << 6) | (uint32_t(p.imsAfter + 1) << 8) |
        (uint32_t(p.volte + 1) << 10);
    __atomic_store_n(&gImssSnapshot, word, __ATOMIC_RELEASE);
}

void imssDropQueued(Modem &m)
{
    unsigned kept = 0;
    for (unsigned i = 0; i < m.txCount; ++i) {
        const auto &packet = m.tx[(m.txHead + i) % kTxSlots];
        if (read32(packet.bytes + __builtin_offsetof(QrtrHeader, srcPort)) == kImssPort) continue;
        if (kept != i) m.tx[(m.txHead + kept) % kTxSlots] = packet;
        ++kept;
    }
    m.txCount = kept;
}

void imssEndpoint(Modem &m, uint32_t node, uint32_t port)
{
    auto &q = m.imss;
    if (q.port) imssDropQueued(m);
    q = {};
    q.node = node;
    q.port = port;
    q.result[0] = {port ? ImssRunning : ImssIdle, -1, -1, -1, -1};
    q.result[1] = {ImssIdle, -1, -1, -1, -1};
    imssPublish(q);
}

void imssComplete(ImssProbe &q, ImssState state)
{
    auto &r = q.result[q.sub];
    r.state = state;
    q.pending = 0;
    if (q.sub == 0) {
        q.sub = 1;
        q.result[1].state = ImssRunning;
        q.phase = ImssBind;
        q.dueMs = 0;
        q.readRetries = 0;
    } else {
        const auto &p = q.result[0];
        kprintf("XGPU XBB IMSS s0=%s/%d->%d v=%d sms=%d s1=%s/%d->%d v=%d sms=%d ind=%u\n",
                imssStateName(p.state), p.imsBefore, p.imsAfter, p.volte, p.sms,
                imssStateName(r.state), r.imsBefore, r.imsAfter, r.volte, r.sms, q.indications);
    }
    imssPublish(q);
}

uint16_t imssMessage(ImssPhase phase)
{
    return phase == ImssBind ? kImssBindSub : kImssGetEnable;
}

void imssPoll(Modem &m)
{
    auto &q = m.imss;
    if (!q.port || q.result[q.sub].state != ImssRunning) return;
    const uint64_t now = imssNowMs();
    if (now < q.dueMs) return;
    if (q.pending) {
        imssDropQueued(m);
        imssComplete(q, q.sub && q.phase == ImssBind ? ImssSkipped : ImssFailed);
        return;
    }

    // Bind this QRTR client to a subscription and read its service settings.
    uint8_t request[14] = {};
    unsigned size = 7;
    if (q.phase == ImssBind) {
        request[7] = 0x01;
        request[8] = 4;
        request[10] = q.sub;
        size += 7;
    }
    uint16_t txn = uint16_t(m.imssTxn + 1u);
    if (!txn) txn = 1;
    write16(request + 1, txn);
    write16(request + 3, imssMessage(q.phase));
    write16(request + 5, size - 7);
    if (queueQrtr(m, kData, kImssPort, q.node, q.port, request, size)) {
        m.imssTxn = q.pending = txn;
        q.dueMs = now + kImssTimeoutMs;
    }
}

void imssLogTlvs(unsigned sub, const uint8_t *tlvs, unsigned len)
{
    constexpr unsigned kChunkBytes = 64;
    constexpr char hex[] = "0123456789abcdef";

    // findField has already validated the TLV sequence. Use one bounded line
    // per chunk so even an unexpected long field can be logged in full.
    for (unsigned pos = 0; pos < len;) {
        const unsigned tag = tlvs[pos];
        const unsigned size = read16(tlvs + pos + 1);
        const uint8_t *value = tlvs + pos + 3;
        pos += 3 + size;
        if (tag == 0x02) continue;

        unsigned offset = 0;
        do {
            char text[2 * kChunkBytes + 1];
            const unsigned remaining = size - offset;
            const unsigned count = remaining < kChunkBytes ? remaining : kChunkBytes;
            for (unsigned i = 0; i < count; ++i) {
                const uint8_t byte = value[offset + i];
                text[2 * i] = hex[byte >> 4];
                text[2 * i + 1] = hex[byte & 0xf];
            }
            text[2 * count] = '\0';
            kprintf("XGPU XBB IMSS s%u tlvs=%02x:%u=%s offset=%u\n", sub, tag, size, text, offset);
            offset += count;
        } while (offset < size);
    }
}

void imssReceive(Modem &m, const QrtrHeader &h, const uint8_t *sdu)
{
    auto &q = m.imss;
    if (!q.port || h.srcNode != q.node || h.srcPort != q.port || h.size < 7 ||
        read16(sdu + 5) != h.size - 7) return;
    const uint16_t message = read16(sdu + 3);
    if (sdu[0] == 4 && message == kImssEnableInd) {
        if (q.indications != UINT32_MAX) ++q.indications;
        return;
    }
    if (sdu[0] != 2 || !q.pending || read16(sdu + 1) != q.pending || message != imssMessage(q.phase)) return;
    const uint8_t *tlvs = sdu + 7;
    const unsigned len = h.size - 7;
    Field result, settings;
    if (!findField(tlvs, len, 0x02, result) || result.length != 4 ||
        !findField(tlvs, len, 0x10, settings, false) || (settings.value && settings.length != 4)) return;
    const uint16_t error = read16(result.value + 2);
    const bool success = !read16(result.value) && !error && (!settings.value || !read32(settings.value));
    q.pending = 0;
    q.dueMs = 0;
    if (q.phase == ImssBind) {
        if (success || error == 0x1au) q.phase = ImssRead; // NO_EFFECT: already bound.
        else imssComplete(q, q.sub ? ImssSkipped : ImssFailed);
        return;
    }

    if (!success) {
        const bool notReady = settings.value && read32(settings.value) == 1;
        const bool unavailable = error == 0x10u || error == 0x29u || error == 0x5eu;
        const unsigned retries = q.sub ? 1u : 5u;
        if (notReady && q.readRetries < retries) {
            ++q.readRetries;
            q.dueMs = imssNowMs() + kImssRetryMs;
        } else {
            imssComplete(q, q.sub && !notReady && unavailable ? ImssSkipped : ImssFailed);
        }
        return;
    }
    imssLogTlvs(q.sub, tlvs, len);
    const auto flag = [tlvs, len](uint8_t tag) -> int8_t {
        Field field;
        if (!findField(tlvs, len, tag, field) || field.length != 1) return -1;
        return field.value[0] != 0;
    };
    auto &r = q.result[q.sub];
    const int8_t ims = flag(0x19);
    r.imsBefore = ims;
    r.imsAfter = ims;
    r.volte = flag(0x11);
    r.sms = flag(0x1b);
    // Keep the modem's native IMS policy so SA remains available.
    imssComplete(q, ImssSkipped);
}
