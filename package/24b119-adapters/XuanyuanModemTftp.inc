// SPDX-License-Identifier: BSD-2-Clause-Patent

static_assert(4 + kTftpMaxBlock <= kQrtrPacket - sizeof(QrtrHeader));

enum TftpOption { kBlkSize, kTSize, kRSize, kSeek, kWSize, kTimeout, kTimeoutMs, kOptionCount };
constexpr const char *kTftpOptions[] = {"blksize", "tsize", "rsize", "seek", "wsize", "timeout", "timeoutms"};
static_assert(sizeof(kTftpOptions) / sizeof(kTftpOptions[0]) == kOptionCount);
constexpr char kTftpServerInfo[] = "TFTP_SERVER.1.0";
constexpr char kTftpReadOnly[] = "/readonly/firmware/", kTftpReadWrite[] = "/readwrite/";
constexpr char kTftpServerInfoPath[] = "/shared/server_info.txt";

struct TftpOptions {
    uint32_t value[kOptionCount], present;
    bool has(TftpOption option) const { return present & (1u << option); }
};

const char *tftpField(const char *&at, const char *end)
{
    const char *zero = static_cast<const char *>(memchr(at, 0, end - at));
    if (!zero || zero == at) return nullptr;
    const auto *field = at;
    at = zero + 1;
    return field;
}

bool tftpOptions(const char *at, const char *end, TftpOptions &options)
{
    while (at < end) {
        const auto *key = tftpField(at, end);
        const auto *value = tftpField(at, end);
        if (!key || !value) return false;
        unsigned i = 0;
        while (i < kOptionCount && strcasecmp(key, kTftpOptions[i])) ++i;
        if (i == kOptionCount) continue;
        const uint32_t bit = 1u << i;
        if (options.present & bit) return false;
        uint32_t number = 0;
        for (const char *p = value; *p; ++p) {
            if (*p < '0' || *p > '9') return false;
            const unsigned digit = *p - '0';
            if (number > (UINT32_MAX - digit) / 10) return false;
            number = number * 10 + digit;
        }
        options.present |= bit;
        options.value[i] = number;
    }
    return true;
}

uint32_t tftpClamp(uint32_t value, uint32_t min, uint32_t max)
{
    return value < min ? min : value > max ? max : value;
}

bool tftpQueue(Modem &m, const TftpEndpoint &peer, unsigned length)
{
    return queueQrtr(m, kData, peer.localPort, peer.peerNode, peer.port, m.tftpPacket, length);
}

void tftpSend(Modem &m, const TftpEndpoint &peer, uint8_t op, uint16_t block, unsigned bytes = 0)
{
    auto *packet = m.tftpPacket;
    packet[0] = 0;
    packet[1] = op;
    packet[2] = block >> 8;
    packet[3] = block;
    (void)tftpQueue(m, peer, 4 + bytes);
}

void tftpCountError()
{
    const auto total = __atomic_load_n(&gTftpErr, __ATOMIC_RELAXED);
    if (total < UINT32_MAX) __atomic_store_n(&gTftpErr, total + 1, __ATOMIC_RELAXED);
}

void tftpRecordError(uint16_t op, uint16_t error, const char *name)
{
    const unsigned count = __atomic_load_n(&gTftpErrorCount, __ATOMIC_RELAXED);
    if (count == sizeof(gTftpErrors) / sizeof(gTftpErrors[0])) return;
    if (!name) {
        name = "<null>";
    } else if (strncmp(name, "/readonly/", sizeof("/readonly/") - 1) &&
               strncmp(name, "/readwrite/", sizeof("/readwrite/") - 1) &&
               strncmp(name, "/shared/", sizeof("/shared/") - 1) &&
               strncmp(name, "/hlos/", sizeof("/hlos/") - 1)) {
        name = "<non_rfs>";
    }

    TftpErrorEntry entry = {op, error, {}};
    for (size_t i = 0; i + 1 < sizeof(entry.path) && name[i]; ++i) {
        const auto c = static_cast<unsigned char>(name[i]);
        entry.path[i] = c >= 0x21 && c <= 0x7e && c != '=' && c != ';' && c != ',' ? static_cast<char>(c) : '_';
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto &old = gTftpErrors[i];
        if (old.op == op && old.error == error && !strcmp(old.path, entry.path)) return;
    }
    // A single worker appends immutable slots. The acquire count bounds the sysctl reader.
    gTftpErrors[count] = entry;
    __atomic_store_n(&gTftpErrorCount, count + 1, __ATOMIC_RELEASE);
}

size_t tftpFormatErrors(char (&summary)[kTftpErrorSummaryBytes])
{
    const unsigned count = __atomic_load_n(&gTftpErrorCount, __ATOMIC_ACQUIRE);
    const unsigned total = __atomic_load_n(&gTftpErr, __ATOMIC_RELAXED);
    size_t used = snprintf(summary, sizeof(summary), "total=%u", total);
    for (unsigned i = 0; i < count; ++i) {
        const auto &entry = gTftpErrors[i];
        const size_t room = sizeof(summary) - used;
        const int n = snprintf(summary + used, room, "%s%u:%u:%s", i ? ";" : " entries=",
                               static_cast<unsigned>(entry.op), static_cast<unsigned>(entry.error), entry.path);
        if (n < 0 || static_cast<size_t>(n) >= room) {
            summary[used] = '\0';
            break;
        }
        used += static_cast<size_t>(n);
    }
    return used;
}

void tftpError(Modem &m, const TftpEndpoint &peer, uint16_t error, uint16_t op = 0, const char *name = nullptr)
{
    tftpCountError();
    if (op) tftpRecordError(op, error, name);
    const char *message = error == 1 ? "file not found" : "unavailable";
    const unsigned bytes = strlen(message) + 1;
    memcpy(m.tftpPacket + 4, message, bytes);
    tftpSend(m, peer, 5, error, bytes);
}

void tftpOack(Modem &m, const TftpEndpoint &peer, const TftpOptions &options)
{
    auto *packet = m.tftpPacket;
    packet[0] = 0;
    packet[1] = 6;
    unsigned at = 2;
    for (unsigned i = 0; i < kOptionCount; ++i) {
        if (!(options.present & (1u << i))) continue;
        const unsigned keyBytes = strlen(kTftpOptions[i]) + 1;
        memcpy(packet + at, kTftpOptions[i], keyBytes);
        at += keyBytes;
        // A uint32_t takes at most ten digits and a trailing NUL.
        at += snprintf(reinterpret_cast<char *>(packet + at), 11, "%u", options.value[i]) + 1;
    }
    if (tftpQueue(m, peer, at)) __atomic_fetch_add(&gTftpOack, 1u, __ATOMIC_RELAXED);
}

bool validTftpPath(const char *path)
{
    for (const char *p = path; *p; ++p) {
        if (*p == '/' && (p == path || p[-1] == '/' || !p[1])) return false;
        if (*p == '.' && (p[1] == '.' || ((p == path || p[-1] == '/') && (!p[1] || p[1] == '/'))))
            return false;
        if (*p < '!' || *p > '~' || *p == '\\') return false;
    }
    return *path;
}

void tftpFreeRam(Modem &m, uint8_t *data, unsigned capacity)
{
    if (!data) return;
    bzero(data, capacity);
    IOFreeData(data, capacity);
    m.tftpRamBytes -= capacity;
}

void tftpReset(Modem &m, TftpTransfer &t)
{
    tftpFreeRam(m, t.staging, t.capacity);
    if (t.writing && t.ram && !t.ram->present) *t.ram = {};
    t = {};
}

void tftpForget(Modem &m, const uint32_t *node = nullptr)
{
    for (auto &t : m.tftp)
        if (!node || t.peer.peerNode == *node) tftpReset(m, t);
}

void tftpStop(Modem &m)
{
    tftpForget(m);
    for (auto &file : m.tftpRam) {
        tftpFreeRam(m, file.data, file.capacity);
        file = {};
    }
}

void tftpReap(Modem &m, unsigned elapsedMs)
{
    for (auto &t : m.tftp) {
        if (!t.peer.localPort) continue;
        t.idleMs += elapsedMs;
        if (t.idleMs >= t.idleLimitMs) tftpReset(m, t);
    }
}

bool tftpGrow(Modem &m, TftpTransfer &t, uint32_t required)
{
    if (required <= t.capacity) return true;
    uint32_t capacity = t.capacity ? t.capacity : 4096;
    while (capacity < required) capacity *= 2;
    // Both allocations count against the budget while the old contents are copied.
    if (capacity > kTftpRamBudget - m.tftpRamBytes) return false;
    auto *data = static_cast<uint8_t *>(IOMallocData(capacity));
    if (!data) return false;
    bzero(data, capacity);
    if (t.staging) memcpy(data, t.staging, t.fileSize);
    tftpFreeRam(m, t.staging, t.capacity);
    t.staging = data;
    t.capacity = capacity;
    m.tftpRamBytes += capacity;
    return true;
}

void tftpData(Modem &m, TftpTransfer &t)
{
    const unsigned bytes = tftpClamp(t.limit - t.offset, 0, t.blockSize);
    const auto *source = t.info ? reinterpret_cast<const uint8_t *>(kTftpServerInfo) : t.ram ? t.ram->data : nullptr;
    if (bytes) {
        if (source) memcpy(m.tftpPacket + 4, source + t.offset, bytes);
        else if (fat_read(&m.fat, &t.file, t.offset, m.tftpPacket + 4, bytes)) {
            tftpError(m, t.peer, 1);
            tftpReset(m, t);
            return;
        }
    }
    t.lastLength = bytes;
    tftpSend(m, t.peer, 3, t.block, bytes);
}

void tftpStart(Modem &m, const TftpEndpoint &peer, TftpTransfer &t, bool writing,
               const uint8_t *data, unsigned length)
{
    auto *at = reinterpret_cast<const char *>(data + 2);
    const auto *end = reinterpret_cast<const char *>(data + length);
    const auto *name = tftpField(at, end);
    const uint16_t op = writing ? 2u : 1u;
    const auto *mode = tftpField(at, end);
    if (!name || strlen(name) >= kTftpPathBytes || !mode || strcasecmp(mode, "octet")) {
        tftpError(m, peer, 4, op, name);
        return;
    }
    TftpOptions options = {};
    if (!tftpOptions(at, end, options)) {
        tftpError(m, peer, 8, op, name);
        return;
    }
    tftpReset(m, t);
    const bool readonly = !strncmp(name, kTftpReadOnly, sizeof(kTftpReadOnly) - 1) && validTftpPath(name + sizeof(kTftpReadOnly) - 1);
    const bool readwrite = !strncmp(name, kTftpReadWrite, sizeof(kTftpReadWrite) - 1) && validTftpPath(name + sizeof(kTftpReadWrite) - 1);
    TftpRamFile *ram = nullptr, *freeFile = nullptr;
    if (readwrite) {
        for (auto &file : m.tftpRam) {
            if (file.path[0] && file.node == peer.peerNode && !strcmp(file.path, name)) {
                ram = &file;
                break;
            }
            if (!file.path[0] && !freeFile) freeFile = &file;
        }
    }
    if (ram) {
        for (const auto &other : m.tftp) {
            if (other.ram == ram && (writing || other.writing)) {
                tftpError(m, peer, 2, op, name);
                return;
            }
        }
    }
    const bool info = !writing && (!strcmp(name, kTftpServerInfoPath) ||
                      (!ram && !strcmp(name, "/readwrite/server_info.txt")));
    const uint32_t seek = options.value[kSeek];
    if (writing) {
        if (!readwrite) {
            tftpError(m, peer, 1, op, name);
            return;
        }
        if (seek > kTftpMaxFileBytes || options.value[kTSize] > kTftpMaxFileBytes - seek ||
            (!ram && !freeFile)) {
            tftpError(m, peer, 3, op, name);
            return;
        }
        if (!ram) ram = freeFile;
        // A seek write preserves bytes outside the written range. A plain WRQ replaces the file.
        const uint32_t previous = options.has(kSeek) ? ram->size : 0;
        t.fileSize = seek > previous ? seek : previous;
        if (!tftpGrow(m, t, t.fileSize)) {
            tftpError(m, peer, 3, op, name);
            return;
        }
        if (previous) memcpy(t.staging, ram->data, previous);
        strlcpy(ram->path, name, sizeof(ram->path));
        ram->node = peer.peerNode;
    } else {
        if (info) t.fileSize = sizeof(kTftpServerInfo) - 1;
        else if (ram && ram->present) t.fileSize = ram->size;
        else if (readonly && !fat_open(&m.fat, name + sizeof(kTftpReadOnly) - 1, &t.file)) t.fileSize = t.file.size;
        else {
            tftpError(m, peer, 1, op, name);
            return;
        }
        if (seek > t.fileSize) {
            tftpError(m, peer, 8, op, name);
            return;
        }
        options.value[kTSize] = t.fileSize;
        const uint32_t available = t.fileSize - seek;
        if (options.has(kRSize)) options.value[kRSize] = tftpClamp(options.value[kRSize], 0, available);
        t.limit = seek + (options.has(kRSize) ? options.value[kRSize] : available);
    }
    options.value[kBlkSize] = options.has(kBlkSize) ? tftpClamp(options.value[kBlkSize], kTftpBlock, kTftpMaxBlock)
                                                    : kTftpBlock;
    if (writing && options.has(kRSize))
        options.value[kRSize] = tftpClamp(options.value[kRSize], 0, kTftpMaxFileBytes - seek);
    options.value[kWSize] = 1;
    options.value[kTimeout] = tftpClamp(options.value[kTimeout], 1, 255);
    options.value[kTimeoutMs] = tftpClamp(options.value[kTimeoutMs], 1, 60000);
    const uint32_t retryMs = options.has(kTimeoutMs) ? options.value[kTimeoutMs] : options.value[kTimeout] * 1000;
    t.idleLimitMs = retryMs > 2500 ? retryMs * 2 : 5000;
    t.peer = peer;
    t.ram = ram;
    t.offset = seek;
    t.block = writing ? 0 : 1;
    t.blockSize = options.value[kBlkSize];
    t.writing = writing;
    t.info = info;
    __atomic_fetch_add(readwrite ? &gTftpRw : &gTftpRo, 1u, __ATOMIC_RELAXED);
    if (options.present) {
        t.awaitingOackAck = !writing;
        tftpOack(m, peer, options);
    } else if (writing) {
        tftpSend(m, peer, 4, 0);
    } else {
        tftpData(m, t);
    }
}

void tftpReadAck(Modem &m, TftpTransfer &t, uint16_t block)
{
    if (t.awaitingOackAck) {
        if (block != 0) return;
        t.awaitingOackAck = false;
    } else if (block == t.block) {
        if (t.lastLength < t.blockSize) {
            __atomic_fetch_add(&gTftpOk, 1u, __ATOMIC_RELAXED);
            tftpReset(m, t);
            return;
        }
        t.offset += t.lastLength;
        ++t.block;
    } else if (block != uint16_t(t.block - 1)) {
        return;
    }
    t.idleMs = 0;
    tftpData(m, t);
}

void tftpWriteData(Modem &m, TftpTransfer &t, uint16_t block, const uint8_t *data, unsigned bytes)
{
    if (block == t.block) {
        if (block || t.finished) {
            t.idleMs = 0;
            tftpSend(m, t.peer, 4, block);
        }
        return;
    }
    if (t.finished || block != uint16_t(t.block + 1)) return;
    if (bytes > t.blockSize || bytes > kTftpMaxFileBytes - t.offset || !tftpGrow(m, t, t.offset + bytes)) {
        tftpError(m, t.peer, 3);
        tftpReset(m, t);
        return;
    }
    if (bytes) memcpy(t.staging + t.offset, data, bytes);
    t.offset += bytes;
    if (t.offset > t.fileSize) t.fileSize = t.offset;
    t.block = block;
    t.idleMs = 0;
    if (bytes < t.blockSize) {
        auto &file = *t.ram;
        tftpFreeRam(m, file.data, file.capacity);
        file.data = t.staging;
        file.size = t.fileSize;
        file.capacity = t.capacity;
        file.present = true;
        t.staging = nullptr;
        t.capacity = 0;
        t.ram = nullptr;
        t.finished = true;
        __atomic_fetch_add(&gTftpOk, 1u, __ATOMIC_RELAXED);
    }
    tftpSend(m, t.peer, 4, block);
}

void tftpRequest(Modem &m, const QrtrHeader &header, const uint8_t *data, unsigned length)
{
    __atomic_fetch_add(&gTftpReqs, 1u, __ATOMIC_RELAXED);
    const TftpEndpoint peer = {header.srcNode, header.srcPort, header.dstPort};
    if (length < 4 || data[0] != 0) {
        tftpError(m, peer, 4);
        return;
    }
    TftpTransfer *matched = nullptr, *available = nullptr, *finished = nullptr;
    for (auto &t : m.tftp) {
        if (t.peer.localPort == peer.localPort && t.peer.peerNode == peer.peerNode && t.peer.port == peer.port) {
            matched = &t;
            break;
        }
        if (!available && !t.peer.localPort) available = &t;
        if (!finished && t.finished) finished = &t;
    }
    const auto op = data[1];
    if (op == 1 || op == 2) {
        auto *t = matched ? matched : (available ? available : finished);
        if (!t) {
            const auto *at = reinterpret_cast<const char *>(data + 2);
            tftpError(m, peer, 3, op, tftpField(at, reinterpret_cast<const char *>(data + length)));
        } else {
            tftpStart(m, peer, *t, op == 2, data, length);
        }
    } else if (op == 5) {
        tftpCountError();
        if (matched) tftpReset(m, *matched);
    } else if (!matched) {
        tftpError(m, peer, 5);
    } else {
        const uint16_t block = (uint16_t(data[2]) << 8) | data[3];
        if (op == 4 && !matched->writing && length == 4) tftpReadAck(m, *matched, block);
        else if (op == 3 && matched->writing) tftpWriteData(m, *matched, block, data + 4, length - 4);
        else tftpError(m, peer, 4);
    }
}
