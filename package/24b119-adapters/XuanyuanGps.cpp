// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "XuanyuanGps.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/time.h>

extern "C" uint64_t xuanyuan_efs_lun5_write_count(void);

namespace {
constexpr uint8_t kResponse = 0x02, kIndication = 0x04, kSessionId = 1;
constexpr uint16_t kSupported = 0x001e, kRegEvents = 0x0021, kStart = 0x0022, kStop = 0x0023;
constexpr uint16_t kPosition = 0x0024, kSatellites = 0x0025, kNmea = 0x0026;
constexpr uint16_t kTimeRequest = 0x0028, kOrbitRequest = 0x0029, kPositionRequest = 0x002a;
constexpr uint16_t kInjectOrbits = 0x0035, kInjectPosition = 0x0039;
constexpr uint16_t kEngineState = 0x002b, kFixSessionState = 0x002c;
constexpr uint16_t kOrbitSource = 0x0036, kOrbitValidity = 0x0037;
constexpr uint16_t kInjectUtc = 0x0038, kSetLock = 0x003a, kGetLock = 0x003b;
constexpr uint16_t kSetNmea = 0x003e, kGetNmea = 0x003f, kSetMode = 0x004a, kGetMode = 0x004b;
constexpr uint16_t kSetMultiband = 0x00e0, kSetTriband = 0x00e7;
constexpr uint16_t kQueries[] = {kSupported, kGetLock, kGetMode, kGetNmea, kOrbitSource, kOrbitValidity};
constexpr uint16_t kSessionCommands[] = {kSetLock, kInjectUtc, kRegEvents, kSetMode, kSetNmea,
                                         kSetMultiband, kSetTriband, kStart};
constexpr unsigned kQueryCount = sizeof(kQueries) / sizeof(kQueries[0]);
constexpr uint64_t kPaceMs = 300, kOrbitTimeoutMs = 1000, kTimeoutMs = 3000;
constexpr unsigned kRetries = 3;
constexpr uint32_t kLockNone = 1;
constexpr int kTransport = -4;
constexpr int kPending = -1, kTimeout = -2, kMalformed = -3, kNotSupported = 94;

struct Result {
    int rc = kPending;
    int ind = kPending;
};

struct Position {
    int64_t lat = 0, lon = 0;
    int32_t alt = 0, hacc = -1000, vacc = -1000, speed = -1000, heading = -1000;
    uint32_t status = 0, tech = 0;
    uint64_t utc = 0;
};

struct Satellites {
    unsigned reports = 0, visible = 0, tracking = 0, gps = 0, glo = 0, gal = 0, bds = 0;
    int32_t maxSnr = 0;
    unsigned dualFreq = 0;
    uint64_t signalMask = 0;
};

struct State {
    uint32_t node = 0, port = 0, instance = 0, bootstage = 0;
    unsigned rxResp = 0, rxInd = 0, rxBad = 0;
    uint32_t lastRxPort = 0, lastRxLen = 0;
    unsigned lastRxFlags = 0, lastRxTxn = 0, lastRxMsg = 0;
    unsigned query = 0, retries = 0;
    Result results[kQueryCount];
    bool done = false, ok = false, offline = false;
    unsigned supported = 0;
    uint32_t lockType = 0, opMode = 0, nmeaMask = 0, orbitFile = 0, orbitPart = 0;
    uint64_t orbitStart = 0;
    unsigned orbitHours = 0;
    int ctrl = 0, mode = 0;
    unsigned command = 0;
    unsigned fallback = 0;
    unsigned ctrlGeneration = 0, reqTime = 0, reqOrbits = 0, reqPos = 0;
    unsigned injectedPositionOk = 0, orbitPartsOk = 0;
    Result injectedPosition, injectedOrbits, injectedUtc;
    uint64_t injectedUtcMs = 0, injectedUtcUptimeMs = 0;
    bool loggedPosition = false, loggedSatellites = false;
    bool capturedPositionLayout = false, capturedSatelliteLayout = false;
    bool startSent = false, running = false, stopNeeded = false;
    uint64_t stopDeadline = 0;
    Result unlock, utc;
    Result multiband, triband;
    int sessionRc = kPending, startRc = kPending, stopRc = kPending;
    uint32_t engine = 0, fixState = 0;
    unsigned engineReports = 0, fixStateReports = 0;
    bool fixValid = false;
    Position lastPos, validFix;
    unsigned posReports = 0, fixCount = 0, nmeaCount = 0;
    Satellites sv;
    char nmea[128] = {};
    char posTlvs[96] = {}, svTlvs[96] = {};
};

struct Exchange {
    uint16_t msg = 0, txn = 0;
    bool needInd = false;
    Result result;
    uint64_t deadline = 0;
    bool assistance = false;
};

lck_grp_t gLockGroup;
lck_mtx_t gLock;
bool gReady;
State g;
Exchange gRequest;
uint64_t gNextSend;
uint16_t gTxn;
XuanyuanGpsTxFn gTx;
void *gCtx;

struct Guard {
    Guard() { lck_mtx_lock(&gLock); }
    ~Guard() { lck_mtx_unlock(&gLock); }
};

uint16_t read16(const uint8_t *p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
uint32_t read32(const uint8_t *p) { return read16(p) | (uint32_t(read16(p + 2)) << 16); }
uint64_t read64(const uint8_t *p) { return read32(p) | (uint64_t(read32(p + 4)) << 32); }
void write16(uint8_t *p, uint16_t value) { p[0] = value; p[1] = value >> 8; }

uint64_t uptimeMs()
{
    uint64_t uptime, ns;
    clock_get_uptime(&uptime);
    absolutetime_to_nanoseconds(uptime, &ns);
    return ns / 1000000;
}

struct Tlv {
    const uint8_t *data;
    uint16_t size;
    bool has(unsigned length) const { return data && size == length; }
};

Tlv findTlv(const uint8_t *data, unsigned length, uint8_t type)
{
    // The caller validates all TLV boundaries before dispatch.
    while (length) {
        const unsigned size = read16(data + 1);
        if (data[0] == type) return {data + 3, uint16_t(size)};
        data += size + 3;
        length -= size + 3;
    }
    return {};
}

bool validTlvs(const uint8_t *data, unsigned length)
{
    while (length) {
        if (length < 3) return false;
        const unsigned size = read16(data + 1);
        if (size > length - 3) return false;
        data += size + 3;
        length -= size + 3;
    }
    return true;
}

int responseCode(const uint8_t *data, unsigned length)
{
    const Tlv result = findTlv(data, length, 0x02);
    if (!result.has(4)) return kMalformed;
    const uint16_t rc = read16(result.data), error = read16(result.data + 2);
    if (rc == 0 && error == 0) return 0;
    return error ? int(error) : kMalformed;
}

int indicationStatus(const uint8_t *data, unsigned length)
{
    const Tlv status = findTlv(data, length, 0x01);
    if (!status.has(4)) return kMalformed;
    const uint32_t code = read32(status.data);
    if (code == 5) g.offline = true;
    return code <= INT32_MAX ? int(code) : kMalformed;
}

struct OrbitPart {
    uint32_t totalSize;
    uint16_t totalParts, part, dataLength, format;
    uint8_t data[1024];
};
static_assert(sizeof(OrbitPart) == 1036, "XTRA sysctl ABI");

struct Packet {
    uint8_t bytes[7 + 29 + 1024] = {};
    unsigned used = 7;
    void header(uint8_t type, uint16_t size)
    {
        bytes[used++] = type;
        write16(bytes + used, size);
        used += 2;
    }
    void number(uint8_t type, uint16_t size, uint64_t value)
    {
        header(type, size);
        for (unsigned i = 0; i < size; ++i) {
            bytes[used++] = value;
            value >>= 8;
        }
    }
};

struct Assistance {
    uint16_t msg = 0, part = 0;
    uint64_t utcMs = 0, utcUptimeMs = 0;
    Packet packet;
};
Assistance gAssist;

// Integer long division with nearest-even rounding, as in redwood_gps.
uint64_t ieeeBits(int64_t value, uint64_t denominator, unsigned fraction, unsigned exponentBits)
{
    if (!value) return 0;
    const bool negative = value < 0;
    uint64_t remainder = negative ? uint64_t(-value) : uint64_t(value);
    int exponent = 0;
    while (remainder >= (denominator << 1)) {
        denominator <<= 1;
        ++exponent;
    }
    while (remainder < denominator) {
        remainder <<= 1;
        --exponent;
    }
    uint64_t significand = 0;
    for (unsigned bit = 0; bit <= fraction; ++bit) {
        significand <<= 1;
        if (remainder >= denominator) {
            remainder -= denominator;
            significand |= 1;
        }
        remainder <<= 1;
    }
    if (remainder > denominator || (remainder == denominator && (significand & 1))) {
        if (++significand == (2ull << fraction)) {
            significand >>= 1;
            ++exponent;
        }
    }
    const int bias = (1 << (exponentBits - 1)) - 1;
    return (uint64_t(negative) << (fraction + exponentBits)) | (uint64_t(exponent + bias) << fraction) |
        (significand & ((1ull << fraction) - 1));
}

bool e7_to_f64(int64_t value, uint64_t *out)
{
    if (!out || value < -1800000000 || value > 1800000000) return false;
    *out = ieeeBits(value, 10000000, 52, 11);
    return true;
}

bool milli_to_f32(int32_t value, uint32_t *out)
{
    if (!out || value < -2000000000 || value > 2000000000) return false;
    *out = uint32_t(ieeeBits(value, 1000, 23, 8));
    return true;
}

void packUtc(Packet &packet, uint64_t utc, uint32_t uncertainty)
{
    packet.number(0x01, 8, utc);
    packet.number(0x02, 4, uncertainty);
    packet.number(0x10, 4, 0);
}

bool packPosition(Packet &packet, int64_t lat, int64_t lon, int32_t hacc, uint64_t utc)
{
    uint64_t latBits, lonBits;
    uint32_t haccBits;
    if (lat < -900000000 || lat > 900000000 || (!lat && !lon) || hacc <= 0 ||
        !e7_to_f64(lat, &latBits) || !e7_to_f64(lon, &lonBits) || !milli_to_f32(hacc, &haccBits))
        return false;
    packet.number(0x10, 8, latBits);
    packet.number(0x11, 8, lonBits);
    packet.number(0x12, 4, haccBits);
    packet.number(0x13, 1, 68);
    packet.number(0x14, 4, 3);
    if (utc) packet.number(0x1b, 8, utc);
    packet.number(0x1d, 4, 3);
    return true;
}

bool packOrbits(Packet &packet, const OrbitPart &part)
{
    if (!part.dataLength || part.dataLength > sizeof(part.data) || part.dataLength > part.totalSize ||
        !part.part || part.part > part.totalParts || part.totalParts > part.totalSize ||
        uint32_t(part.totalParts) * sizeof(part.data) < part.totalSize)
        return false;
    packet.number(0x01, 4, part.totalSize);
    packet.number(0x02, 2, part.totalParts);
    packet.number(0x03, 2, part.part);
    packet.header(0x04, uint16_t(2 + part.dataLength));
    write16(packet.bytes + packet.used, part.dataLength);
    packet.used += 2;
    memcpy(packet.bytes + packet.used, part.data, part.dataLength);
    packet.used += part.dataLength;
    packet.number(0x10, 4, part.format);
    return true;
}

bool send(uint16_t msg, Packet &packet, bool needInd, uint64_t now)
{
    if (!gTx || !g.port) return false;
    if (++gTxn == 0) ++gTxn;
    write16(packet.bytes + 1, gTxn);
    write16(packet.bytes + 3, msg);
    write16(packet.bytes + 5, uint16_t(packet.used - 7));
    if (!gTx(gCtx, g.node, g.port, packet.bytes, packet.used)) return false;
    gRequest = {msg, gTxn, needInd, {}, now + kTimeoutMs};
    return true;
}

// Multiply a significand by the output scale using two 32-bit limbs.
// Apply the binary exponent before converting to a signed value.
bool scaled(uint64_t significand, uint32_t scale, int shift, bool negative,
            uint64_t limit, int64_t *out)
{
    const uint64_t bottom = (significand & UINT32_MAX) * scale;
    const uint64_t top = (significand >> 32) * scale + (bottom >> 32);
    const uint64_t low = (top << 32) | (bottom & UINT32_MAX);
    const uint64_t high = top >> 32;
    uint64_t magnitude;
    if (shift >= 0) {
        if (!significand) magnitude = 0;
        else {
            if (high || shift >= 64 || low > (limit >> shift)) return false;
            magnitude = low << shift;
        }
    } else if (shift <= -128) {
        magnitude = 0;
    } else if (shift <= -64) {
        magnitude = high >> (-shift - 64);
    } else {
        const unsigned right = unsigned(-shift);
        if (high >> right) return false;
        magnitude = (low >> right) | (high << (64 - right));
    }
    if (magnitude > limit) return false;
    *out = negative && magnitude == (1ull << 63) ? INT64_MIN :
        (negative ? -int64_t(magnitude) : int64_t(magnitude));
    return true;
}

bool f64_to_e7(uint64_t bits, int64_t *out)
{
    const bool negative = (bits >> 63) != 0;
    const unsigned exponent = unsigned((bits >> 52) & 0x7ff);
    if (exponent == 0x7ff) return false;
    uint64_t significand = bits & ((1ull << 52) - 1);
    if (exponent) significand |= 1ull << 52;
    const int shift = (exponent ? int(exponent) : 1) - 1023 - 52;
    return scaled(significand, 10000000, shift, negative, uint64_t(INT64_MAX) + negative, out);
}

bool f32_to_milli(uint32_t bits, int32_t *out)
{
    const bool negative = (bits >> 31) != 0;
    const unsigned exponent = (bits >> 23) & 0xff;
    if (exponent == 0xff) return false;
    uint32_t significand = bits & ((1u << 23) - 1);
    if (exponent) significand |= 1u << 23;
    const int shift = (exponent ? int(exponent) : 1) - 127 - 23;
    int64_t value;
    if (!scaled(significand, 1000, shift, negative, uint64_t(INT32_MAX) + negative, &value)) return false;
    *out = int32_t(value);
    return true;
}

bool positionMilli(const uint8_t *data, unsigned length, uint8_t type, int32_t &out)
{
    const Tlv value = findTlv(data, length, type);
    return value.has(4) && f32_to_milli(read32(value.data), &out);
}

void positionReport(const uint8_t *data, unsigned length)
{
    const Tlv status = findTlv(data, length, 0x01), id = findTlv(data, length, 0x02);
    if (!status.has(4) || !id.has(1) || id.data[0] != kSessionId) return;
    Position pos;
    pos.status = read32(status.data);
    if (pos.status == 6) g.offline = true;
    if (!g.startSent || !g.mode) return;
    const Tlv lat = findTlv(data, length, 0x10), lon = findTlv(data, length, 0x11);
    const bool coordinates = lat.has(8) && lon.has(8) &&
        f64_to_e7(read64(lat.data), &pos.lat) && f64_to_e7(read64(lon.data), &pos.lon) &&
        pos.lat >= -900000000 && pos.lat <= 900000000 &&
        pos.lon >= -1800000000 && pos.lon <= 1800000000 && (pos.lat || pos.lon);
    const bool altitude = positionMilli(data, length, 0x1b, pos.alt) ||
        positionMilli(data, length, 0x1a, pos.alt);
    positionMilli(data, length, 0x12, pos.hacc);
    positionMilli(data, length, 0x18, pos.speed);
    if (altitude) positionMilli(data, length, 0x1c, pos.vacc);
    positionMilli(data, length, 0x20, pos.heading);
    const Tlv tech = findTlv(data, length, 0x23), utc = findTlv(data, length, 0x25);
    if (tech.has(4)) pos.tech = read32(tech.data);
    if (utc.has(8)) pos.utc = read64(utc.data);
    g.lastPos = pos;
    ++g.posReports;
    if (coordinates && (pos.status == 0 ||
        (pos.status == 1 && (pos.tech & 0x01) && pos.hacc > 0 && pos.hacc <= 100000))) {
        g.validFix = pos;
        g.fixValid = true;
        ++g.fixCount;
    }
}

void satelliteReport(const uint8_t *data, unsigned length)
{
    unsigned recordSize = 29; // Extended SM8750 records append the GLONASS frequency.
    Tlv list = findTlv(data, length, 0x11);
    if (!list.data) {
        recordSize = 28;
        list = findTlv(data, length, 0x10);
    }
    if (list.data) {
        if (!list.size || list.size != 1u + list.data[0] * recordSize) return;
    } else if (!findTlv(data, length, 0x01).has(1)) {
        return;
    }
    Satellites sv;
    sv.reports = g.sv.reports + 1;
    sv.visible = list.data ? list.data[0] : 0;
    for (unsigned i = 0; i < sv.visible; ++i) {
        const uint8_t *entry = list.data + 1 + i * recordSize;
        const uint32_t valid = read32(entry), system = read32(entry + 4);
        const uint16_t id = read16(entry + 8);
        constexpr uint32_t kValidSystem = 0x01, kValidId = 0x02, kValidStatus = 0x08, kValidSnr = 0x80;
        if ((valid & (kValidSystem | kValidId)) == (kValidSystem | kValidId) && id) {
            switch (system) {
            case 1: ++sv.gps; break;
            case 2: ++sv.gal; break;
            case 4: // Legacy Compass constellation ID.
            case 6: ++sv.bds; break;
            case 5: ++sv.glo; break;
            }
        }
        if ((valid & kValidStatus) && read32(entry + 11) == 2) ++sv.tracking;
        int32_t snr;
        if ((valid & kValidSnr) && f32_to_milli(read32(entry + 24), &snr) && snr > sv.maxSnr)
            sv.maxSnr = snr;
    }
    // Secondary signals in qmiLocGnssSignalTypeMaskT_v02.
    constexpr uint64_t kDualFreqMask = (1ull << 2) | (1ull << 3) | (1ull << 5) |
        (1ull << 7) | (1ull << 8) | (1ull << 11) | (1ull << 12) |
        (1ull << 15) | (1ull << 16) | (1ull << 17);
    const Tlv sigList = findTlv(data, length, 0x12);
    if (sigList.data && sigList.size && sigList.size == 1u + sigList.data[0] * 8u) {
        for (unsigned i = 0; i < sigList.data[0]; ++i) {
            const uint64_t sig = read64(sigList.data + 1 + i * 8);
            sv.signalMask |= sig;
            if ((sig & kDualFreqMask) != 0) ++sv.dualFreq;
        }
    }
    const Tlv cn0List = findTlv(data, length, 0x13);
    if (cn0List.data && cn0List.size && cn0List.size == 1u + cn0List.data[0] * 4u) {
        for (unsigned i = 0; i < cn0List.data[0]; ++i) {
            int32_t cn0;
            if (f32_to_milli(read32(cn0List.data + 1 + i * 4), &cn0) && cn0 > sv.maxSnr)
                sv.maxSnr = cn0;
        }
    }
    g.sv = sv;
}

bool formatLayout(char *pairs, unsigned capacity, const uint8_t *data, unsigned length, bool compact)
{
    unsigned used = 0;
    while (length) {
        const unsigned size = read16(data + 1);
        const char *separator = compact ? (used ? "," : "") : " ";
        const int n = snprintf(pairs + used, capacity - used, "%s%02x:%u", separator, unsigned(data[0]), size);
        if (n < 0 || unsigned(n) >= capacity - used) {
            pairs[used] = 0;
            break;
        }
        used += unsigned(n);
        data += size + 3;
        length -= size + 3;
    }
    return length == 0;
}

void logLayout(uint16_t msg, const uint8_t *data, unsigned length)
{
    char pairs[256] = {};
    const bool complete = formatLayout(pairs, sizeof(pairs), data, length, false);
    kprintf("XGPU XGPS TLV msg=0x%02x%s%s\n", unsigned(msg), pairs, complete ? "" : " ...");
}

void sessionEvent(uint16_t msg, const uint8_t *data, unsigned length)
{
    if (msg == kTimeRequest) ++g.reqTime;
    if (msg == kOrbitRequest) ++g.reqOrbits;
    if (msg == kPositionRequest) ++g.reqPos;
    if (msg == kPosition && !g.capturedPositionLayout) {
        g.capturedPositionLayout = true;
        formatLayout(g.posTlvs, sizeof(g.posTlvs), data, length, true);
    } else if (msg == kSatellites && !g.capturedSatelliteLayout) {
        g.capturedSatelliteLayout = true;
        formatLayout(g.svTlvs, sizeof(g.svTlvs), data, length, true);
    }
    if (g.startSent && msg == kPosition && !g.loggedPosition) {
        g.loggedPosition = true;
        logLayout(msg, data, length);
    } else if (g.startSent && msg == kSatellites && !g.loggedSatellites) {
        g.loggedSatellites = true;
        logLayout(msg, data, length);
    }
    if (msg == kPosition) {
        positionReport(data, length);
        return;
    }
    if (!g.startSent) return;
    switch (msg) {
    case kSatellites:
        satelliteReport(data, length);
        break;
    case kNmea: {
        const Tlv sentence = findTlv(data, length, 0x01);
        if (!sentence.data || !sentence.size) break;
        unsigned used = 0;
        while (used < sentence.size && used < sizeof(g.nmea) - 1 && sentence.data[used]) {
            g.nmea[used] = char(sentence.data[used]);
            ++used;
        }
        g.nmea[used] = '\0';
        ++g.nmeaCount;
        break;
    }
    case kEngineState:
    case kFixSessionState: {
        const Tlv value = findTlv(data, length, 0x01);
        if (!value.has(4)) break;
        if (msg == kEngineState) {
            g.engine = read32(value.data);
            ++g.engineReports;
        } else {
            const Tlv id = findTlv(data, length, 0x10);
            if (id.data && (!id.has(1) || id.data[0] != kSessionId)) break;
            g.fixState = read32(value.data);
            ++g.fixStateReports;
        }
        break;
    }
    }
}

bool supportedMessages(const uint8_t *data, unsigned length)
{
    constexpr uint16_t messages[] = {kRegEvents, kStart, kStop, kSetNmea, kSetMode};
    const Tlv bitmap = findTlv(data, length, 0x10);
    if (!bitmap.data || bitmap.size < 2 || read16(bitmap.data) != bitmap.size - 2) return false;
    g.supported = 0;
    for (unsigned i = 0; i < sizeof(messages) / sizeof(messages[0]); ++i) {
        const unsigned byte = messages[i] / 8;
        if (byte + 2 < bitmap.size && (bitmap.data[byte + 2] & (1u << (messages[i] % 8))))
            g.supported |= 1u << i;
    }
    return true;
}

int queryIndication(uint16_t msg, const uint8_t *data, unsigned length)
{
    const int status = indicationStatus(data, length);
    if (status != 0) return status;
    const Tlv value = findTlv(data, length, 0x10);
    switch (msg) {
    case kGetLock:
    case kGetMode:
    case kGetNmea:
        if (value.size < 4) break;
        if (msg == kGetLock) g.lockType = read32(value.data);
        else if (msg == kGetMode) g.opMode = read32(value.data);
        else g.nmeaMask = read32(value.data);
        break;
    case kOrbitSource:
        if (value.size < 8) break;
        g.orbitFile = read32(value.data);
        g.orbitPart = read32(value.data + 4);
        break;
    case kOrbitValidity:
        if (value.size < 10) break;
        g.orbitStart = read64(value.data);
        g.orbitHours = read16(value.data + 8);
        break;
    }
    return 0;
}

bool completed(uint64_t now)
{
    const auto &result = gRequest.result;
    return now >= gRequest.deadline ||
        (result.rc != kPending && (result.rc != 0 || !gRequest.needInd || result.ind != kPending));
}

Result completedResult()
{
    Result result = gRequest.result;
    if (result.rc == kPending) result.rc = kTimeout;
    if (result.rc == 0 && gRequest.needInd && result.ind == kPending) result.ind = kTimeout;
    gRequest = {};
    return result;
}

void pollProbe(uint64_t now)
{
    if (gRequest.msg) {
        if (!completed(now)) return;
        const Result result = completedResult();
        g.results[g.query] = result;
        if ((result.rc == kTimeout || result.ind == kTimeout) && g.retries < kRetries) {
            ++g.retries;
        } else {
            ++g.query;
            g.retries = 0;
        }
        gNextSend = now + kPaceMs;
    }
    if (g.query == kQueryCount) {
        g.done = true;
        g.ok = g.port && g.results[0].rc == 0 && g.results[1].rc == 0 && g.results[1].ind == 0 &&
            g.results[2].rc == 0 && g.results[2].ind == 0 && !g.offline;
        kprintf("XGPU XGPS STAGE1 ok=%u svc16=%u node=%u port=%u inst=%u m1e=%d m3b=%d/%d m4b=%d/%d "
                "m3f=%d m36=%d/%d m37=%d/%d offline=%u rx=%u/%u/%u last=%u:0x%x/%u/0x%x/%u\n",
                unsigned(g.ok), unsigned(g.port != 0), g.node, g.port, g.instance, g.results[0].rc,
                g.results[1].rc, g.results[1].ind, g.results[2].rc, g.results[2].ind, g.results[3].rc,
                g.results[4].rc, g.results[4].ind, g.results[5].rc, g.results[5].ind, unsigned(g.offline),
                g.rxResp, g.rxInd, g.rxBad, g.lastRxPort, g.lastRxFlags, g.lastRxTxn, g.lastRxMsg, g.lastRxLen);
    } else if (now >= gNextSend) {
        Packet packet;
        const uint16_t msg = kQueries[g.query];
        if (send(msg, packet, msg != kSupported, now) && g.results[g.query].ind != kTimeout)
            gRequest.result.ind = g.results[g.query].ind;
    }
}

bool sendStop(uint64_t now)
{
    Packet packet;
    packet.number(0x01, 1, kSessionId);
    return send(kStop, packet, false, now);
}

void finishSessionStart(int rc)
{
    g.sessionRc = rc;
    g.running = rc == 0;
    kprintf("XGPU XGPS STAGE2 start mode=%d rc=%d unlock=%d/%d utc=%d/%d start_rc=%d fallback=%u\n",
            g.mode, rc, g.unlock.rc, g.unlock.ind, g.utc.rc, g.utc.ind, g.startRc, unsigned(g.fallback));
    if (rc != 0) g.ctrl = 0;
}

Result &assistResult(uint16_t msg)
{
    if (msg == kInjectPosition) return g.injectedPosition;
    if (msg == kInjectUtc) return g.injectedUtc;
    return g.injectedOrbits;
}

void finishAssistance(Result result)
{
    assistResult(gAssist.msg) = result;
    if (gAssist.msg == kInjectUtc && result.rc == 0) {
        g.injectedUtcMs = gAssist.utcMs;
        g.injectedUtcUptimeMs = gAssist.utcUptimeMs;
    }
    if (result.rc == 0 && result.ind == 0) {
        if (gAssist.msg == kInjectPosition) ++g.injectedPositionOk;
        if (gAssist.msg == kInjectOrbits) ++g.orbitPartsOk;
    }
    gAssist.msg = 0;
}

void pollAssistance(uint64_t now)
{
    if (!gAssist.msg) return;
    if (gRequest.msg) {
        if (completed(now)) finishAssistance(completedResult());
        return;
    }
    if (xuanyuan_efs_lun5_write_count() || !send(gAssist.msg, gAssist.packet, true, now)) {
        finishAssistance({kTransport, kPending});
    } else {
        gRequest.assistance = true;
        if (gAssist.msg == kInjectOrbits) gRequest.deadline = now + kOrbitTimeoutMs;
    }
}

void pollSession(uint64_t now)
{
    if (g.mode && g.ctrl != g.mode) {
        g.stopNeeded = g.startSent;
        g.stopDeadline = now + kTimeoutMs;
        g.mode = 0;
        if (gAssist.msg && gAssist.msg != kInjectUtc) finishAssistance({kTransport, kPending});
        g.fixValid = false;
        gRequest = {};
        if (!g.stopNeeded) {
            g.running = false;
            return;
        }
    }
    if (g.stopNeeded) {
        if (gRequest.msg) {
            if (!completed(now)) return;
            g.stopRc = completedResult().rc;
        } else if (now < g.stopDeadline) {
            if (sendStop(now)) gRequest.deadline = g.stopDeadline;
            return;
        } else {
            g.stopRc = kTimeout;
        }
        g.stopNeeded = g.startSent = g.running = false;
        kprintf("XGPU XGPS STAGE2 stop rc=%d\n", g.stopRc);
        if (g.stopRc != 0) {
            g.ctrl = 0;
            return;
        }
    }
    if (g.bootstage != 2) return;
    // UTC is a standalone exchange. Do not take over an outstanding session command.
    if (gAssist.msg == kInjectUtc && (!gRequest.msg || gRequest.assistance)) {
        pollAssistance(now);
        return;
    }
    if (!g.ctrl) return;
    if (g.running) {
        pollAssistance(now);
        return;
    }
    if (!g.mode) {
        g.mode = g.ctrl;
        g.command = 0;
        g.fallback = 0;
        g.loggedPosition = g.loggedSatellites = false;
        g.fixValid = false;
        g.engine = g.fixState = 0;
        g.unlock = g.utc = g.multiband = g.triband = {};
        g.sessionRc = g.startRc = g.stopRc = kPending;
    }
    const uint32_t opMode = g.mode == 1 ? 4 : (g.mode == 2 ? 2 : 1);
    if (gRequest.msg) {
        if (!completed(now)) return;
        const uint16_t msg = gRequest.msg;
        const Result result = completedResult();
        const int rc = result.rc != 0 ? result.rc : result.ind == kPending ? 0 : result.ind;
        const bool retryRegistration = msg == kRegEvents && rc != 0 && g.fallback < 2;
        if (msg == kSetLock) {
            g.unlock = result;
            if (rc == 0) g.lockType = kLockNone;
        } else if (msg == kInjectUtc) {
            g.utc = result;
        } else if (msg == kSetMultiband) {
            g.multiband = result;
        } else if (msg == kSetTriband) {
            g.triband = result;
        } else if (msg == kStart) {
            g.startRc = result.rc;
            finishSessionStart(rc);
            return;
        } else if (retryRegistration) {
            ++g.fallback;
            // Keep the same command for the reduced registration mask.
        } else if (rc != 0 &&
                   !(msg == kSetMode && (rc == kNotSupported || g.opMode == opMode)) &&
                   !(msg == kSetNmea && rc == kNotSupported)) {
            finishSessionStart(rc);
            return;
        } else if (msg == kSetMode && rc == 0) {
            g.opMode = opMode;
        }
        if (!retryRegistration) ++g.command;
    }

    if (gAssist.msg == kInjectUtc) {
        pollAssistance(now);
        return;
    }
    if (kSessionCommands[g.command] == kSetLock && g.lockType == kLockNone) ++g.command;
    struct timespec ts = {};
    const bool injectedUtc = g.injectedUtc.rc == 0;
    if (kSessionCommands[g.command] == kInjectUtc) {
        nanotime(&ts);
        if ((!injectedUtc && ts.tv_sec < 1767225600) || xuanyuan_efs_lun5_write_count())
            ++g.command;
    }
    // The optional band settings must never block the session or run after a LUN5 write.
    if (kSessionCommands[g.command] == kSetMultiband && xuanyuan_efs_lun5_write_count())
        ++g.command;
    if (kSessionCommands[g.command] == kSetTriband && xuanyuan_efs_lun5_write_count())
        ++g.command;
    Packet packet;
    const uint16_t msg = kSessionCommands[g.command];
    const bool needInd = msg == kSetLock || msg == kInjectUtc || msg == kSetMode ||
                         msg == kSetNmea || msg == kSetMultiband || msg == kSetTriband;
    switch (msg) {
    case kSetLock:
        packet.number(0x01, 4, kLockNone);
        break;
    case kInjectUtc: {
        // Live UTC assistance does not update the kernel wall clock.
        const uint64_t utcMs = injectedUtc ?
            g.injectedUtcMs + (now - g.injectedUtcUptimeMs) :
            uint64_t(ts.tv_sec) * 1000 + uint64_t(ts.tv_nsec) / 1000000;
        const uint32_t uncertainty = injectedUtc ? 2000 : 5000;
        packUtc(packet, utcMs, uncertainty);
        break;
    }
    case kRegEvents: {
        constexpr uint64_t masks[] = {0x1f7, 0x187, 0x007};
        packet.number(0x01, 8, masks[g.fallback]);
        // The modem expects both client metadata TLVs even with the reduced mask.
        packet.number(0x10, 3, 'g' | ('p' << 8) | ('s' << 16));
        packet.number(0x11, 4, 1);
        break;
    }
    case kSetMode: packet.number(0x01, 4, opMode); break;
    case kSetNmea: packet.number(0x01, 4, 0x0a18011f); break;
    case kSetMultiband: packet.number(0x10, 8, 0); break;
    case kSetTriband: packet.number(0x10, 1, 1); break;
    case kStart:
        packet.number(0x01, 1, kSessionId);
        packet.number(0x10, 4, 1);
        packet.number(0x11, 4, 3);
        packet.number(0x12, 4, 1);
        packet.number(0x13, 4, 1000);
        break;
    }
    if (send(msg, packet, needInd, now)) {
        if (msg == kStart) g.startSent = true;
    } else {
        gRequest = {msg, 0, false, {kTransport, kPending}, now};
    }
}

void resetPeer()
{
    const unsigned generation = g.ctrlGeneration + 1;
    g = {};
    g.ctrlGeneration = generation;
    gAssist.msg = 0;
    gRequest = {};
    gNextSend = 0;
}
} // namespace

void xuanyuan_gps_bind(XuanyuanGpsTxFn tx, void *ctx)
{
    if (!gReady) return;
    Guard lock;
    gTx = tx;
    gCtx = ctx;
}

void xuanyuan_gps_server(uint32_t node, uint32_t port, uint32_t instance, bool added)
{
    if (!gReady || !port) return;
    Guard lock;
    if (!added) {
        if (g.node == node && g.port == port && g.instance == instance) resetPeer();
    } else if (!g.port) {
        // Preserve an explicit opt-in made while waiting for initial discovery.
        g.node = node;
        g.port = port;
        g.instance = instance;
    }
}

void xuanyuan_gps_receive(uint32_t srcPort, const uint8_t *data, uint32_t length)
{
    if (!gReady) return;
    Guard lock;
    const unsigned flags = length ? data[0] : 0;
    const unsigned txn = length >= 3 ? read16(data + 1) : 0;
    const unsigned msg = length >= 5 ? read16(data + 3) : 0;
    g.lastRxPort = srcPort;
    g.lastRxFlags = flags;
    g.lastRxTxn = txn;
    g.lastRxMsg = msg;
    g.lastRxLen = length;
    if (flags == kResponse) ++g.rxResp;
    if (flags == kIndication) ++g.rxInd;
    if (length < 7 || (flags != kResponse && flags != kIndication)) {
        ++g.rxBad;
        return;
    }
    const uint16_t tlvLen = read16(data + 5);
    if (tlvLen > length - 7) {
        ++g.rxBad;
        return;
    }
    data += 7;
    if (!validTlvs(data, tlvLen)) {
        ++g.rxBad;
        return;
    }

    auto &result = gRequest.result;
    if (flags == kResponse) {
        if (!gRequest.msg || msg != gRequest.msg || txn != gRequest.txn || result.rc != kPending) return;
        result.rc = responseCode(data, tlvLen);
        if (msg == kSupported && result.rc == 0 && !supportedMessages(data, tlvLen))
            result.rc = kMalformed;
        if (result.rc == 0 && gRequest.needInd && result.ind == kPending && msg != kInjectOrbits)
            gRequest.deadline = uptimeMs() + kTimeoutMs;
        return;
    }

    // QMI_LOC indications carry a server-assigned transaction ID.
    int status = kPending;
    if (msg == gRequest.msg && gRequest.needInd && result.ind == kPending) {
        if (msg == kInjectOrbits) {
            const Tlv part = findTlv(data, tlvLen, 0x10);
            if (part.data && (!part.has(2) || read16(part.data) != gAssist.part)) return;
        }
        status = g.done ? indicationStatus(data, tlvLen) : queryIndication(msg, data, tlvLen);
        result.ind = status;
    }
    if (!g.done) {
        for (unsigned i = 1; i < kQueryCount; ++i) {
            auto &query = g.results[i];
            if (msg == kQueries[i] && (query.ind == kPending || query.ind == kTimeout)) {
                query.ind = status == kPending ? queryIndication(msg, data, tlvLen) : status;
                break;
            }
        }
    }
    if (msg != gRequest.msg) sessionEvent(msg, data, tlvLen);
}

void xuanyuan_gps_poll(uint32_t bootstage)
{
    if (!gReady) return;
    Guard lock;
    g.bootstage = bootstage;
    if (!g.port) return;
    const uint64_t now = uptimeMs();
    if (!g.done) {
        if (bootstage == 2) pollProbe(now);
    } else if (bootstage == 2 || g.stopNeeded || (g.startSent && g.ctrl != g.mode)) {
        pollSession(now);
    }
}

bool xuanyuan_gps_quiesce()
{
    if (!gReady) return false;
    Guard lock;
    // Teardown has no subsequent poll, so the caller drains any queued STOP.
    bool flush = gRequest.msg == kStop;
    if (g.startSent && !flush) {
        flush = sendStop(uptimeMs());
        g.stopRc = flush ? kPending : kTimeout;
    }
    g.running = g.startSent = g.stopNeeded = g.fixValid = false;
    g.ctrl = g.mode = 0;
    ++g.ctrlGeneration;
    if (gAssist.msg) finishAssistance({kTransport, kPending});
    gRequest = {};
    gTx = nullptr;
    gCtx = nullptr;
    return flush;
}

SYSCTL_DECL(_kern);

static int gpsState SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    State state;
    {
        Guard lock;
        state = g;
    }
    const auto &r = state.results;
    const auto &fix = state.validFix;
    const auto &last = state.lastPos;
    const auto &sv = state.sv;
    for (char &byte : state.nmea) {
        if (!byte) break;
        if (byte <= ' ' || byte > '~') byte = '_';
    }
    char summary[2816];
    const int n = snprintf(summary, sizeof(summary),
        "stage1_done=%u stage1_ok=%u svc16_found=%u node=%u port=%u inst=%u bootstage=%u "
        "msg1e_rc=%d msg3b_rc=%d msg3b_ind=%d msg4b_rc=%d msg4b_ind=%d "
        "msg3f_rc=%d msg3f_ind=%d nmea_not_supported=%u msg36_rc=%d msg36_ind=%d msg37_rc=%d msg37_ind=%d "
        "m37=%d/%d rx=%u/%u/%u last=%u:0x%x/%u/0x%x/%u "
        "support_reg_events=%u support_start=%u support_stop=%u support_set_nmea=%u support_set_mode=%u "
        "lock_type=%u op_mode=%u nmea_mask=0x%x max_file_size=%u max_part_size=%u start_utc_s=%llu valid_hours=%u "
        "ctrl=%d session_mode=%d session_running=%u session_step=%u session_rc=%d stop_pending=%u stop_rc=%d "
        "unlock_rc=%d unlock_ind=%d utc_rc=%d utc_ind=%d start_rc=%d "
        "reg_fallback=%u engine_state=%u engine_reports=%u fix_session_state=%u fix_state_reports=%u "
        "pos_reports=%u last_pos_status=%u "
        "sv_reports=%u sv_vis=%u sv_trk=%u max_snr_mdb=%d sv_gps=%u sv_glo=%u sv_gal=%u sv_bds=%u "
        "fix_valid=%u fix_count=%u lat_e7=%lld lon_e7=%lld alt_mm=%d hacc_mm=%d vacc_mm=%d "
        "speed_mm_s=%d heading_mdeg=%d tech_mask=0x%x utc_ms=%llu nmea_count=%u phone_offline=%u offline=%u lun5_phys_wr=%llu nmea=%s "
        "ctrl_generation=%u req_time=%u req_orbits=%u req_pos=%u inj_pos_rc=%d inj_pos_ind=%d inj_pos_ok=%u "
        "inj_utc_rc=%d inj_utc_ind=%d xtra_parts_ok=%u xtra_rc=%d xtra_ind=%d pos_tlvs=%s sv_tlvs=%s "
        "last_lat_e7=%lld last_lon_e7=%lld last_hacc_mm=%d last_tech_mask=0x%x"
        " sv_dual_freq=%u sig_mask=0x%llx mb_rc=%d mb_ind=%d tb_rc=%d tb_ind=%d",
        unsigned(state.done), unsigned(state.ok), unsigned(state.port != 0), state.node, state.port, state.instance,
        state.bootstage, r[0].rc, r[1].rc, r[1].ind, r[2].rc, r[2].ind, r[3].rc, r[3].ind,
        unsigned(r[3].rc == kNotSupported), r[4].rc, r[4].ind, r[5].rc, r[5].ind,
        r[5].rc, r[5].ind, state.rxResp, state.rxInd, state.rxBad,
        state.lastRxPort, state.lastRxFlags, state.lastRxTxn, state.lastRxMsg, state.lastRxLen,
        state.supported & 1u, (state.supported >> 1) & 1u, (state.supported >> 2) & 1u,
        (state.supported >> 3) & 1u, (state.supported >> 4) & 1u, state.lockType, state.opMode, state.nmeaMask,
        state.orbitFile, state.orbitPart, static_cast<unsigned long long>(state.orbitStart), state.orbitHours,
        state.ctrl, state.mode, unsigned(state.running), state.command, state.sessionRc,
        unsigned(state.stopNeeded), state.stopRc, state.unlock.rc, state.unlock.ind, state.utc.rc, state.utc.ind,
        state.startRc, unsigned(state.fallback != 0), state.engine, state.engineReports, state.fixState, state.fixStateReports,
        state.posReports, last.status, sv.reports, sv.visible, sv.tracking, sv.maxSnr,
        sv.gps, sv.glo, sv.gal, sv.bds, unsigned(state.fixValid), state.fixCount,
        static_cast<long long>(fix.lat), static_cast<long long>(fix.lon), fix.alt, fix.hacc, fix.vacc,
        fix.speed, fix.heading, fix.tech, static_cast<unsigned long long>(fix.utc), state.nmeaCount,
        unsigned(state.offline), unsigned(state.offline), static_cast<unsigned long long>(xuanyuan_efs_lun5_write_count()), state.nmea,
        state.ctrlGeneration, state.reqTime, state.reqOrbits, state.reqPos,
        state.injectedPosition.rc, state.injectedPosition.ind, state.injectedPositionOk,
        state.injectedUtc.rc, state.injectedUtc.ind, state.orbitPartsOk, state.injectedOrbits.rc, state.injectedOrbits.ind,
        state.posTlvs, state.svTlvs, static_cast<long long>(last.lat),
        static_cast<long long>(last.lon), last.hacc, last.tech,
        sv.dualFreq, static_cast<unsigned long long>(sv.signalMask),
        state.multiband.rc, state.multiband.ind, state.triband.rc, state.triband.ind);
    if (n < 0 || unsigned(n) >= sizeof(summary)) return EOVERFLOW;
    return SYSCTL_OUT(req, summary, unsigned(n) + 1);
}

static int gpsCtrl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    int value;
    {
        Guard lock;
        value = g.ctrl;
    }
    struct ConditionalControl {
        int value;
        uint32_t generation;
    } conditional;
    // A daemon-owned session can be stopped only if no client has written ctrl since it started.
    const bool compare = req->newptr && req->newlen == sizeof(conditional);
    if (compare) {
        int error = SYSCTL_OUT(req, &value, sizeof(value));
        if (!error) error = SYSCTL_IN(req, &conditional, sizeof(conditional));
        if (error) return error;
        value = conditional.value;
    } else {
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr) return error;
    }
    if (value < 0 || value > 3) return EINVAL;
    Guard lock;
    if (compare && conditional.generation != g.ctrlGeneration) return EBUSY;
    g.ctrl = value;
    ++g.ctrlGeneration;
    return 0;
}

static int queueAssistance(uint16_t msg, const Packet &packet, const OrbitPart *orbit = nullptr,
                           uint64_t utcMs = 0)
{
    Guard lock;
    if (!g.done || !g.ok || g.bootstage != 2 || !gTx || !g.port ||
        xuanyuan_efs_lun5_write_count()) return ENXIO;
    if (msg != kInjectUtc && (!g.running || g.mode != g.ctrl)) return ENXIO;
    if (gAssist.msg) return EBUSY;
    if (orbit && ((g.orbitFile && orbit->totalSize > g.orbitFile) ||
                  (g.orbitPart && orbit->dataLength > g.orbitPart))) return EINVAL;
    assistResult(msg) = {};
    gAssist.msg = msg;
    gAssist.part = orbit ? orbit->part : 0;
    if (msg == kInjectUtc) {
        gAssist.utcMs = utcMs;
        gAssist.utcUptimeMs = uptimeMs();
    }
    memcpy(gAssist.packet.bytes, packet.bytes, packet.used);
    gAssist.packet.used = packet.used;
    return 0;
}

static bool decimalToken(const char *&cursor, uint64_t limit, uint64_t &value, bool *negative = nullptr)
{
    if (*cursor != ' ') return false;
    while (*cursor == ' ') ++cursor;
    if (negative) {
        *negative = *cursor == '-';
        if (*negative) ++cursor;
    }
    if (*cursor < '0' || *cursor > '9') return false;
    value = 0;
    do {
        const unsigned digit = unsigned(*cursor++ - '0');
        if (value > limit / 10 || (value == limit / 10 && digit > limit % 10)) return false;
        value = value * 10 + digit;
    } while (*cursor >= '0' && *cursor <= '9');
    return true;
}

static bool coordinateToken(const char *&cursor, int64_t &value)
{
    uint64_t magnitude;
    bool negative;
    if (!decimalToken(cursor, 1800000000, magnitude, &negative)) return false;
    value = negative ? -int64_t(magnitude) : int64_t(magnitude);
    return true;
}

static int gpsInject SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    char command[96] = {};
    const int error = sysctl_handle_string(oidp, command, sizeof(command), req);
    if (error || !req->newptr) return error;
    const char *cursor = command + 3;
    Packet packet;
    if (strncmp(command, "pos ", 4) == 0) {
        int64_t lat, lon;
        uint64_t hacc, utc;
        if (!coordinateToken(cursor, lat) || !coordinateToken(cursor, lon) ||
            !decimalToken(cursor, 2000000000, hacc) || !decimalToken(cursor, UINT64_MAX, utc) ||
            *cursor || !packPosition(packet, lat, lon, int32_t(hacc), utc)) return EINVAL;
        return queueAssistance(kInjectPosition, packet);
    }
    if (strncmp(command, "utc ", 4) == 0) {
        uint64_t utc, uncertainty;
        if (!decimalToken(cursor, UINT64_MAX, utc) || !decimalToken(cursor, UINT32_MAX, uncertainty) ||
            *cursor || !utc) return EINVAL;
        packUtc(packet, utc, uncertainty ? uint32_t(uncertainty) : 2000);
        return queueAssistance(kInjectUtc, packet, nullptr, utc);
    }
    return EINVAL;
}

static int gpsXtra SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    OrbitPart part;
    if (!req->newptr || req->newlen != sizeof(part)) return EINVAL;
    const int error = SYSCTL_IN(req, &part, sizeof(part));
    if (error) return error;
    Packet packet;
    if (!packOrbits(packet, part)) return EINVAL;
    return queueAssistance(kInjectOrbits, packet, &part);
}

SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_gps_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                 nullptr, 0, gpsState, "A", "Xuanyuan GNSS probe and session state");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_gps_ctrl, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                 nullptr, 0, gpsCtrl, "I", "Xuanyuan GNSS session: 0=stop, 1=standalone, 2=MSB, 3=default");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_gps_inject, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
                 nullptr, 0, gpsInject, "A", "Queue real GNSS position or UTC assistance");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_gps_xtra, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED,
                 nullptr, 0, gpsXtra, "S,OrbitPart", "Queue one GNSS XTRA orbit part");

void xuanyuan_gps_register_sysctl()
{
    lck_grp_init(&gLockGroup, "xuanyuan_gps", LCK_GRP_ATTR_NULL);
    lck_mtx_init(&gLock, &gLockGroup, LCK_ATTR_NULL);
    gReady = true;
    sysctl_register_oid(&sysctl__kern_xuanyuan_gps_state);
    sysctl_register_oid(&sysctl__kern_xuanyuan_gps_ctrl);
    sysctl_register_oid(&sysctl__kern_xuanyuan_gps_inject);
    sysctl_register_oid(&sysctl__kern_xuanyuan_gps_xtra);
}
