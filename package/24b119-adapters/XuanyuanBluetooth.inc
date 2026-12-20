// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 QUP2 SE6 and the Ganges H4 controller on xuanyuan.
#if defined(BH547_BT_RUNTIME)
extern "C" bool xuanyuan_bt_publish_runtime_identity();
#endif

namespace {

constexpr uint32_t BtClockVote = 0x52010u;
constexpr uint32_t BtClockMask = 0x0fu | (1u << 10);
constexpr uint32_t BtClockRoot = 0x1e77cu;

constexpr uint32_t BtUartStatus = 0x040u;
constexpr uint32_t BtMasterCommand = 0x600u;
constexpr uint32_t BtMasterControl = 0x604u;
constexpr uint32_t BtMasterIrq = 0x610u;
constexpr uint32_t BtMasterClear = 0x618u;
constexpr uint32_t BtSlaveCommand = 0x630u;
constexpr uint32_t BtSlaveControl = 0x634u;
constexpr uint32_t BtSlaveIrq = 0x640u;
constexpr uint32_t BtSlaveClear = 0x648u;
constexpr uint32_t BtRxFifoStatus = 0x804u;
constexpr uint32_t BtStartCommand = 1u << 27;
constexpr uint32_t BtOperatingSpeed = 3200000u;

static bool btClockRate(const WifiMmio &gcc, unsigned m, unsigned n)
{
    // SM8750 gcc-sun, wrap2_s6. Source 6 is the 300 MHz GPLL0 even output.
    if (!wifiWaitClear(gcc, BtClockRoot, 1u, 1000u, 1u))
        return false;
    gcc.wr(BtClockRoot + 8u, m);
    gcc.wr(BtClockRoot + 12u, (~(n - m)) & 0xffffu);
    gcc.wr(BtClockRoot + 16u, (~n) & 0xffffu);
    const uint32_t cfg = (gcc.rd(BtClockRoot + 4u) & (1u << 20)) | (2u << 12) | (6u << 8) | 1u;
    gcc.wr(BtClockRoot + 4u, cfg);
    gcc.wr(BtClockRoot, gcc.rd(BtClockRoot) | 1u);
    return wifiWaitClear(gcc, BtClockRoot, 1u, 1000u, 1u);
}

static bool btIdleEngine(const WifiMmio &uart)
{
    constexpr uint32_t active = 0x1001u;
    const uint32_t status = uart.rd(BtUartStatus);
    if (status & 1u)
        uart.wr(BtMasterControl, 2u);
    if (status & 0x1000u)
        uart.wr(BtSlaveControl, 2u);
    if (!wifiWaitClear(uart, BtUartStatus, active, 1000u, 5u))
        return false;
    uart.wr(BtMasterClear, UINT32_MAX);
    uart.wr(BtSlaveClear, UINT32_MAX);
    return true;
}

static void btConfigureFifo(const WifiMmio &uart, unsigned divider)
{
    // GENI UART 8N1, four bytes packed per word, CTS/RFR flow control.
    constexpr uint32_t pack0 = (7u << 1) | (((8u << 5) | (7u << 1)) << 10);
    constexpr uint32_t pack1 = ((16u << 5) | (7u << 1)) |
        (((24u << 5) | (7u << 1) | 1u) << 10);
    // Disable external interrupt delivery while this worker polls the FIFOs.
    uart.wr(0xe18u, 0u);
    uart.wr(0xe1cu, 0u);
    uart.wr(0x28u, uart.rd(0x28u) | 0x7fu);
    uart.wr(0xe30u, uart.rd(0xe30u) | 0x0fu);
    uart.wr(0x24u, 0x7fu);
    uart.wr(0x20u, 1u);
    uart.wr(0x258u, uart.rd(0x258u) & ~1u);
    uart.wr(0x260u, pack0);
    uart.wr(0x264u, pack1);
    uart.wr(0x284u, pack0);
    uart.wr(0x288u, pack1);
    uart.wr(0x254u, 0u);
    uart.wr(0x810u, 2u);
    uart.wr(0x814u, 14u);
    uart.wr(0x22cu, 0u);
    uart.wr(0x25cu, 0u);
    uart.wr(0x280u, 0u);
    uart.wr(0x2a4u, 0u);
    uart.wr(0x2a8u, 0u);
    uart.wr(0x268u, 8u);
    uart.wr(0x28cu, 8u);
    uart.wr(0x26cu, 0u);
    uart.wr(0x294u, 160u);
    uart.wr(0x7cu, 0u);
    uart.wr(0x48u, (divider << 4) | 1u);
    uart.wr(0x4cu, (divider << 4) | 1u);
    uart.wr(BtSlaveCommand, BtStartCommand);
}

static int btResetChannel(const WifiMmio &core, const WifiMmio &config)
{
    const unsigned count = core.rd(4u) & 0x7ffu;
    if (core.rd(0u) != 0x70020000u || count == 0u || count > 1024u)
        return -1;
    // PM8550VE SID 5 GPIO3, 0x8800 + (3 - 1) * 0x100.
    for (unsigned apid = 0; apid < count; ++apid) {
        const unsigned ppid = (core.rd(0x2000u + apid * 4u) >> 8) & 0xfffu;
        if (ppid == 0x58au && (config.rd(apid * 4u) & 7u) == 0u)
            return int(apid);
    }
    return -1;
}

struct BtResetState {
    int apid = -1;
    uint8_t mode = 0, output = 0, enable = 0;
    bool changed = false;
};

static int btWriteResetRegister(const WifiMmio &channel, uint8_t reg, uint8_t value)
{
    constexpr int denied = 1 << 2;
    int result = 0;
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        result = wifiSpmiWrite8(channel, reg, value);
        if (result == 0 && attempt == 0u)
            return 0;
        kprintf("XGPU XBT BT_EN_WRITE reg=%x rc=%d attempt=%u\n", reg, result, attempt + 1u);
        if (result == 0 || (result > 0 && (result & denied)))
            break;
        if (attempt + 1u < 3u)
            IOSleep(7);
    }
    return result;
}

static bool btRestoreReset(const BtResetState &saved)
{
    if (!saved.changed)
        return true;
    const WifiMmio channel(0x0c500000ull + uint64_t(saved.apid) * 0x1000u, 0x1000u);
    if (!channel.ok())
        return false;
    const int output = saved.output == 0x80u ? 0 : btWriteResetRegister(channel, 0x44u, saved.output);
    const int mode = saved.mode == 1u ? 0 : btWriteResetRegister(channel, 0x40u, saved.mode);
    const int enable = saved.enable == 0x80u ? 0 : btWriteResetRegister(channel, 0x46u, saved.enable);
    return output == 0 && mode == 0 && enable == 0;
}

static bool btReleaseReset(BtResetState &saved)
{
    const WifiMmio core(0x0c400000u, 0x3000u);
    const WifiMmio config(0x0c42d000u, 0x4000u);
    const WifiMmio observer(0x0c440000u, 0x8000u);
    if (!core.ok() || !config.ok() || !observer.ok())
        return false;
    const int apid = btResetChannel(core, config);
    if (apid < 0)
        return false;

    uint8_t type = 0;
    if (wifiSpmiRead8(observer, apid, 4u, &type) || type != 0x10u ||
        wifiSpmiRead8(observer, apid, 0x40u, &saved.mode) ||
        wifiSpmiRead8(observer, apid, 0x44u, &saved.output) ||
        wifiSpmiRead8(observer, apid, 0x46u, &saved.enable))
        return false;
    saved.apid = apid;
    const bool alreadyHigh = (saved.mode & 3u) == 1u &&
        (saved.output & 0x80u) && (saved.enable & 0x80u);
    kprintf("XGPU XBT BT_EN apid=%d mode=%x output=%x enable=%x warm=%u\n",
        apid, saved.mode, saved.output, saved.enable, unsigned(alreadyHigh));
    if (alreadyHigh)
        return true;

    const WifiMmio channel(0x0c500000ull + uint64_t(apid) * 0x1000u, 0x1000u);
    if (!channel.ok()) {
        kprintf("XGPU XBT BT_EN_WRITE map=0 apid=%d\n", apid);
        return false;
    }
    saved.changed = true;
    if (saved.mode != 1u && btWriteResetRegister(channel, 0x40u, 1u))
        return false;
    if (saved.output != 0x80u && btWriteResetRegister(channel, 0x44u, 0x80u))
        return false;
    if (saved.enable != 0x80u && btWriteResetRegister(channel, 0x46u, 0x80u))
        return false;

    uint8_t output = 0;
    const int readback = wifiSpmiRead8(observer, apid, 0x44u, &output);
    kprintf("XGPU XBT BT_EN_READBACK rc=%d output=%x\n", readback, output);
    return readback == 0 && output == 0x80u;
}

static bool btPowerOn(const WifiMmio &tlmm, BtResetState &power)
{
    if (!btReleaseReset(power))
        return false;
    wifiTlmmPin(tlmm, 24u, 4u, -1);
    wifiTlmmPin(tlmm, 25u, 5u, -1);
    wifiTlmmPin(tlmm, 26u, 7u, -1);
    wifiTlmmPin(tlmm, 27u, 4u, -1);
    IOSleep(200);
    return true;
}

#if defined(BH547_BT_NATIVE)
static int btRunNative(const WifiMmio &uart, const WifiMmio &gcc,
    const WifiMmio &tlmm, BtResetState &power);
#elif defined(BH547_BT_STACK)
static int btRunStack(const WifiMmio &uart, const WifiMmio &gcc);
#else
static bool btSendProbe(const WifiMmio &uart, const uint8_t *bytes, unsigned count)
{
    // The probe commands occupy at most two FIFO words.
    uart.wr(BtMasterClear, UINT32_MAX);
    uart.wr(0x270u, count);
    uart.wr(BtMasterCommand, BtStartCommand);
    for (unsigned offset = 0; offset < count; offset += 4u) {
        uint32_t word = 0;
        for (unsigned i = 0; i < 4u && i + offset < count; ++i)
            word |= uint32_t(bytes[offset + i]) << (8u * i);
        uart.wr(0x700u, word);
    }
    for (unsigned ms = 0; ms < 100u; ++ms) {
        if (uart.rd(BtMasterIrq) & 1u)
            return true;
        IOSleep(1);
    }
    return false;
}

static unsigned btReadProbe(const WifiMmio &uart, uint8_t (&event)[260], uint16_t opcode)
{
    unsigned used = 0, remaining = 0, received = 0;
    for (unsigned ms = 0; ms < 500u; ++ms) {
        const uint32_t status = uart.rd(BtRxFifoStatus);
        const unsigned words = status & 0x1ffffffu;
        if (words > 64u)
            return 0;
        for (unsigned i = 0; i < words; ++i) {
            const uint32_t word = uart.rd(0x780u);
            unsigned bytes = 4u;
            if (i + 1u == words && (status >> 31) && ((status >> 28) & 3u))
                bytes = (status >> 28) & 3u;
            for (unsigned j = 0; j < bytes; ++j) {
                const uint8_t byte = uint8_t(word >> (8u * j));
                ++received;
                if (!used && byte != 4u)
                    continue;
                event[used++] = byte;
                if (used == 3u)
                    remaining = unsigned(event[2]) + 3u;
                if (remaining && used == remaining) {
                    const bool complete = used >= 7u && event[1] == 0x0eu &&
                        (uint16_t(event[4]) | (uint16_t(event[5]) << 8)) == opcode;
                    if (complete)
                        return used;
                    used = remaining = 0;
                }
            }
        }
        if (uart.rd(BtSlaveIrq) & 1u) {
            uart.wr(BtSlaveClear, UINT32_MAX);
            uart.wr(BtSlaveCommand, BtStartCommand);
        }
        IOSleep(1);
    }
    kprintf("XGPU XBT UART wait-op=%x rx=%u state=%x m=%x s=%x fifo=%x\n",
        opcode, received, uart.rd(BtUartStatus), uart.rd(BtMasterIrq),
        uart.rd(BtSlaveIrq), uart.rd(BtRxFifoStatus));
    return 0;
}

static bool btTryIdentity(const WifiMmio &uart, const WifiMmio &gcc, unsigned baud)
{
    const bool bootRate = baud == 115200u;
    if (!btIdleEngine(uart) ||
        !btClockRate(gcc, bootRate ? 384u : 64u, bootRate ? 15625u : 375u))
        return false;

    btConfigureFifo(uart, bootRate ? 4u : 1u);
    IOSleep(20);
    if (!bootRate) {
        static constexpr uint8_t wake = 0xfdu;
        if (!btSendProbe(uart, &wake, 1u))
            return false;
        IOSleep(10);
    }

    static constexpr uint8_t request[] = {1, 0, 0xfc, 1, 0x19};
    uint8_t event[260] = {};
    if (!btSendProbe(uart, request, sizeof(request))) {
        kprintf("XGPU XBT UART tx-timeout baud=%u\n", baud);
        return false;
    }
    const unsigned length = btReadProbe(uart, event, 0xfc00u);
    if (length < 21u || event[6] != 0 || event[7] != 0x19u)
        return false;
    uint32_t product = 0, soc = 0;
    uint16_t rom = 0, patch = 0;
    memcpy(&product, event + 9, sizeof(product));
    memcpy(&patch, event + 13, sizeof(patch));
    memcpy(&rom, event + 15, sizeof(rom));
    memcpy(&soc, event + 17, sizeof(soc));
    kprintf("XGPU XBT ID baud=%u product=%x soc=%x rom=%x patch=%x\n",
        baud, product, soc, rom, patch);
    return product == 0x21u && soc != 0u && rom != 0u;
}
#endif

static void btUartProbeWorker(void *, wait_result_t)
{
    const WifiMmio gcc(0x00100000u, 0x80000u);
    const WifiMmio tlmm(0x0f100000u, 0x20000u);
    const WifiMmio uart(0x00898000u, 0x4000u);
    if (!gcc.ok() || !tlmm.ok() || !uart.ok()) {
        kprintf("XGPU XBT PROBE rc=-1 step=map\n");
        return;
    }

    gcc.wr(BtClockVote, gcc.rd(BtClockVote) | BtClockMask);
    if (!wifiWaitClear(gcc, 0x2329cu, 1u << 31, 1000u, 1u) ||
        !wifiWaitClear(gcc, 0x1e76cu, 1u << 31, 1000u, 1u)) {
        kprintf("XGPU XBT PROBE rc=-2 step=clock\n");
        return;
    }

    const uint32_t fw = uart.rd(0x68u);
    kprintf("XGPU XBT UART firmware=%x interface=%x dma=%x\n",
        fw, uart.rd(0x64u), uart.rd(0x258u));
    BtResetState power;
    if (((fw >> 8) & 0xffu) != 2u || (uart.rd(0x64u) & 1u) || !btPowerOn(tlmm, power)) {
        const bool restored = btRestoreReset(power);
        kprintf("XGPU XBT PROBE rc=-3 step=resources\n");
        kprintf("XGPU XBT RESET_RESTORE rc=%d\n", restored ? 0 : -1);
        return;
    }

#if defined(BH547_BT_NATIVE)
    const int result = btRunNative(uart, gcc, tlmm, power);
#elif defined(BH547_BT_STACK)
    const int result = btRunStack(uart, gcc);
#else
    const int result = btTryIdentity(uart, gcc, 115200u) ||
        btTryIdentity(uart, gcc, 3200000u) ? 0 : -4;
#endif
    const bool idle = btIdleEngine(uart);
    const bool restored = btRestoreReset(power);
    kprintf("XGPU XBT RESET_RESTORE rc=%d\n", restored ? 0 : -1);
    kprintf("XGPU XBT PROBE rc=%d step=complete uart-idle=%u\n", result, unsigned(idle));
}

static bool btHasUartProperties()
{
    auto *node = IORegistryEntry::fromPath("IODeviceTree:/arm-io/bluetooth");
    if (!node)
        return false;
    auto *speed = OSDynamicCast(OSData, node->getProperty("transport-speed"));
    auto *encoding = OSDynamicCast(OSData, node->getProperty("transport-encoding"));
    uint32_t baud = 0;
    uint32_t wire = 0;
    if (speed && speed->getLength() == sizeof(baud))
        memcpy(&baud, speed->getBytesNoCopy(), sizeof(baud));
    if (encoding && encoding->getLength() == sizeof(wire))
        memcpy(&wire, encoding->getBytesNoCopy(), sizeof(wire));
    node->release();
    return wire == 1u && baud == BtOperatingSpeed;
}

static void btStartUartProbe()
{
    if (!btHasUartProperties())
        return;
#if defined(BH547_BT_RUNTIME)
    xuanyuan_bt_publish_runtime_identity();
#endif
    thread_t thread = nullptr;
    const kern_return_t status = kernel_thread_start_priority(btUartProbeWorker, nullptr, 32, &thread);
    kprintf("XGPU XBT PROBE worker=%d\n", status);
    if (status == KERN_SUCCESS)
        thread_deallocate(thread);
}

} // namespace

#if defined(BH547_BT_RUNTIME)
extern "C" bool xuanyuan_bt_uart_present()
{
    return btHasUartProperties();
}
#endif

#if defined(BH547_BT_STACK)
#include "qbt.h"
#if defined(BH547_BT_NATIVE)
#include "qbt_transport.h"
#include <sys/sysctl.h>
#endif

extern "C" int qbt_command(struct qbt *, uint16_t, const void *, unsigned,
    uint8_t, uint8_t *, size_t *);

namespace {

struct BtFifo {
    const WifiMmio &uart;
    const WifiMmio &gcc;
    struct qbt *controller = nullptr;
    uint8_t pending[4] = {};
    unsigned sent = 0, held = 0;
    unsigned txWords = 0;
    bool scan = false;
    unsigned advertisementEvents = 0, reports = 0;
};

static void *btFifoAllocate(void *, size_t bytes)
{
    return IOMallocZeroData(bytes);
}

static void btFifoFree(void *, void *ptr, size_t bytes)
{
    IOFreeData(ptr, bytes);
}

static uint64_t btFifoNow(void *)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static size_t btFifoWrite(void *opaque, const uint8_t *data, size_t bytes)
{
    auto &port = *static_cast<BtFifo *>(opaque);
    const auto &uart = port.uart;
    if (uart.rd(BtUartStatus) & 1u)
        return 0;

    const size_t capacity = 4u * port.txWords;
    const unsigned count = unsigned(bytes < capacity ? bytes : capacity);
    if (count == 0)
        return 0;
    uart.wr(BtMasterClear, UINT32_MAX);
    uart.wr(0x270u, count);
    uart.wr(BtMasterCommand, BtStartCommand);
    for (unsigned offset = 0; offset < count; offset += 4u) {
        uint32_t word = 0;
        for (unsigned i = 0; i < 4u && i + offset < count; ++i)
            word |= uint32_t(data[offset + i]) << (8u * i);
        uart.wr(0x700u, word);
    }
    return count;
}

static bool btFifoDrained(void *opaque)
{
    const auto &uart = static_cast<const BtFifo *>(opaque)->uart;
    return !(uart.rd(BtUartStatus) & 1u) && !(uart.rd(0x800u) & 0x0fffffffu);
}

static int btFifoSpeed(void *opaque, uint32_t baud)
{
    auto &port = *static_cast<BtFifo *>(opaque);
    if (baud != 115200u && baud != 3200000u)
        return -EINVAL;
    const bool bootRate = baud == 115200u;
    if (!btIdleEngine(port.uart) ||
        !btClockRate(port.gcc, bootRate ? 384u : 64u, bootRate ? 15625u : 375u))
        return -EIO;
    port.held = port.sent = 0u;
    btConfigureFifo(port.uart, bootRate ? 4u : 1u);
    return 0;
}

static int btFifoFlow(void *opaque, bool enabled)
{
    const auto &uart = static_cast<const BtFifo *>(opaque)->uart;
    const uint32_t config = uart.rd(0x25cu);
    uart.wr(0x25cu, enabled ? config & ~2u : config | 2u);
    return 0;
}

static int btFifoClock(void *, bool enabled)
{
    // Keep the receive clock voted until GPIO RX wake ownership is present.
    return enabled ? 0 : -EBUSY;
}

static void btFifoPump(void *opaque)
{
    auto &port = *static_cast<BtFifo *>(opaque);
    auto consume = [&port] {
        port.sent += unsigned(qbt_receive(port.controller,
            port.pending + port.sent, port.held - port.sent));
        return port.sent == port.held;
    };
    if (!consume())
        return;

    const auto &uart = port.uart;
    const uint32_t status = uart.rd(BtRxFifoStatus);
    const unsigned words = status & 0x1ffffffu;
    if (words > 64u)
        return;
    for (unsigned i = 0; i < words; ++i) {
        const uint32_t word = uart.rd(0x780u);
        memcpy(port.pending, &word, sizeof(word));
        unsigned count = 4u;
        const unsigned last = (status >> 28) & 3u;
        if (i + 1u == words && (status >> 31) && last)
            count = last;
        port.sent = 0;
        port.held = count;
        if (!consume())
            return;
    }
    if (uart.rd(BtSlaveIrq) & 1u) {
        uart.wr(BtSlaveClear, UINT32_MAX);
        uart.wr(BtSlaveCommand, BtStartCommand);
    }
}

static void btFifoWait(void *, uint64_t deadline)
{
    const uint64_t now = btFifoNow(nullptr);
    if (now >= deadline)
        return;
    if (deadline - now >= 1000000ull)
        IOSleep(1);
    else
        IODelay(unsigned((deadline - now) / 1000ull));
}

static size_t btFifoReceive(void *opaque, const uint8_t *packet, size_t size)
{
    auto &port = *static_cast<BtFifo *>(opaque);
#if defined(BH547_BT_NATIVE)
    if (!port.scan)
        return qbt_transport_receive(packet, static_cast<uint32_t>(size));
#endif
    if (port.scan && size >= 5u && packet[0] == 4u && packet[1] == 0x3eu &&
        packet[3] == 2u && size == size_t(packet[2]) + 3u) {
        unsigned reports = 0;
        size_t at = 5;
        for (; reports < packet[4] && at + 10u <= size; ++reports) {
            const size_t next = at + 10u + packet[at + 8u];
            if (next > size)
                break;
            at = next;
        }
        if (reports == packet[4] && at == size) {
            ++port.advertisementEvents;
            port.reports += reports;
        }
    }
    return size;
}

static bool btFirmwareName(const char *name)
{
    if (!strcmp(name, "gngbtfw20.mbn") || !strcmp(name, "gngbtnv20.bin"))
        return true;
    if (strlen(name) != 13u || strncmp(name, "gngbtnv20.b", 11u))
        return false;
    for (unsigned i = 11; i < 13; ++i) {
        const char ch = name[i];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
            return false;
    }
    return true;
}

static int btFifoFirmware(void *, const char *file, const uint8_t **data, size_t *bytes)
{
    if (strncmp(file, "qca/", 4u) || !btFirmwareName(file + 4))
        return -ENOENT;
    char path[96];
    snprintf(path, sizeof(path), "/private/var/ngpu/firmware/bluetooth/%s", file + 4);
    uint8_t *content = nullptr;
    uint32_t length = 0;
    const int status = xuanyuan_wifi_vfs_read(path, &content, &length);
    if (status || !content || !length)
        return status ? (status < 0 ? status : -status) : -ENOENT;
    *data = content;
    *bytes = length;
    return 0;
}

static void btFifoFirmwareFree(void *, const uint8_t *content, size_t length)
{
    IOFreeData(const_cast<uint8_t *>(content), length);
}

static void btFifoLog(void *, int level, const char *message)
{
    if (level <= 6)
        kprintf("XGPU XBT HCI %s\n", message);
}

static int btDiscoveryCommand(struct qbt *controller, uint16_t opcode,
    const uint8_t *data, unsigned count)
{
    uint8_t reply[32];
    size_t size = sizeof(reply);
    const int result = qbt_command(controller, opcode, data, count, 0, reply, &size);
    if (result)
        return result;
    return size && reply[0] == 0 ? 0 : -EIO;
}

static int btCheckDiscovery(BtFifo &port)
{
    static constexpr uint8_t eventMask[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f};
    static constexpr uint8_t scanParameters[] = {0, 0x30, 0, 0x30, 0, 0, 0};
    static constexpr uint8_t scanOn[] = {1, 1};
    static constexpr uint8_t scanOff[] = {0, 0};
    int result = btDiscoveryCommand(port.controller, 0x0c01u, eventMask, sizeof(eventMask));
    if (!result)
        result = btDiscoveryCommand(port.controller, 0x200bu, scanParameters, sizeof(scanParameters));
    if (!result) {
        port.scan = true;
        qbt_set_service(port.controller, true);
        result = btDiscoveryCommand(port.controller, 0x200cu, scanOn, sizeof(scanOn));
        if (!result) {
            const uint64_t end = btFifoNow(nullptr) + 3000ull * kMillisecondScale;
            while (btFifoNow(nullptr) < end) {
                btFifoPump(&port);
                qbt_step(port.controller);
                btFifoWait(&port, end);
            }
            result = btDiscoveryCommand(port.controller, 0x200cu, scanOff, sizeof(scanOff));
        }
        port.scan = false;
    }
    kprintf("XGPU XBT LE_SCAN rc=%d events=%u reports=%u\n",
        result, port.advertisementEvents, port.reports);
    return result;
}

static int btCreateController(BtFifo &port)
{
    port.txWords = (port.uart.rd(0xe24u) >> 16) & 0x3fu;
    if (port.txWords < 2u || port.txWords > 64u)
        return -ENXIO;

    const struct qbt_platform ops = {
        &port, btFifoAllocate, btFifoFree, btFifoNow, btFifoWrite, btFifoDrained,
        btFifoSpeed, btFifoFlow, btFifoClock, btFifoPump, btFifoWait, btFifoReceive,
        btFifoFirmware, btFifoFirmwareFree, btFifoLog, nullptr,
    };
    port.controller = qbt_create(&ops);
    return port.controller ? 0 : -ENOMEM;
}

static void btBoardAddress(uint8_t (&address)[6])
{
    // A fixed board seed gives the locally administered address a stable identity.
    uint64_t seed = 0x63d59c852be73815ull;
    auto *chosen = IORegistryEntry::fromPath("IODeviceTree:/chosen");
    auto *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    if (!id || id->getLength() < 8u || id->getLength() > 32u)
        id = chosen ? OSDynamicCast(OSData, chosen->getProperty("mac-address-wifi0")) : nullptr;
    if (id && id->getLength() >= 6u && id->getLength() <= 32u) {
        const auto *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        bool nonzero = false;
        for (unsigned i = 0; i < id->getLength(); ++i) {
            nonzero |= bytes[i] != 0;
            seed = (seed ^ bytes[i]) * 1099511628211ull;
        }
        if (nonzero) {
            memcpy(address, &seed, sizeof(address));
            address[0] = (address[0] & 0xfcu) | 2u;
        }
    }
    OSSafeReleaseNULL(chosen);
}

static int btInitializeController(BtFifo &port, const uint8_t (&address)[6])
{
    const int serial = btFifoSpeed(&port, 115200u);
    if (serial)
        return serial;
    const int result = qbt_boot(port.controller, BtOperatingSpeed, address);
    struct qbt_info info = {};
    qbt_get_info(port.controller, &info);
    struct qbt_stats stats = {};
    qbt_get_stats(port.controller, &stats);
    kprintf("XGPU XBT STACK rc=%d baud=%u product=%x soc=%x rom=%x patch=%x fw=%s tx=%llu rx=%llu\n",
        result, info.baud, info.product, info.soc, info.rom, info.patch, info.firmware,
        static_cast<unsigned long long>(stats.tx_bytes),
        static_cast<unsigned long long>(stats.rx_bytes));
    if (result) {
        const auto &uart = port.uart;
        kprintf("XGPU XBT FIFO state=%x tx=%x rx=%x m=%x s=%x\n",
            uart.rd(BtUartStatus), uart.rd(0x800u), uart.rd(BtRxFifoStatus),
            uart.rd(BtMasterIrq), uart.rd(BtSlaveIrq));
    }
    return result;
}

#if !defined(BH547_BT_NATIVE)
static int btRunStack(const WifiMmio &uart, const WifiMmio &gcc)
{
    BtFifo port{uart, gcc};
    int result = btCreateController(port);
    if (result)
        return result;

    uint8_t address[6] = {};
    btBoardAddress(address);
    result = btInitializeController(port, address);
    if (result == 0) {
        result = btCheckDiscovery(port);
        const int stop = qbt_shutdown(port.controller);
        kprintf("XGPU XBT SHUTDOWN rc=%d\n", stop);
    }
    qbt_destroy(port.controller);
    return result;
}
#endif

} // namespace
#endif

#if defined(BH547_BT_NATIVE)
// Connect the Ganges controller to the system Bluetooth daemon over UART.SK.
namespace {

#ifdef QBT_HAS_WIFI_COEX
static unsigned gBtAwdlCoexWanted;
static unsigned gBtAwdlCoexApplied;
static unsigned gBtAwdlCoexToggles;
#endif

struct BtAudioSnapshot {
    unsigned serving, baud;
    struct qbt_audio_stats audio;
#ifdef QBT_HAS_WIFI_COEX
    unsigned coex, toggles;
    uint64_t clamps, restores;
#endif
};

static IOSimpleLock *btAudioLock;
static BtAudioSnapshot btAudioSnapshot;

static int btAudioLinkSysctl SYSCTL_HANDLER_ARGS
{
    const auto interruptState = IOSimpleLockLockDisableInterrupt(btAudioLock);
    const BtAudioSnapshot snapshot = btAudioSnapshot;
    IOSimpleLockUnlockEnableInterrupt(btAudioLock, interruptState);

    const auto &stats = snapshot.audio;
    const uint64_t now = btFifoNow(nullptr);
    const bool a2dp = snapshot.serving && stats.a2dp_tx_pkts && stats.last_a2dp_ns &&
        now >= stats.last_a2dp_ns && now - stats.last_a2dp_ns < 1500000000ULL;
    const char *a2dpCodec = stats.a2dp_codec == 1 ? "SBC" : stats.a2dp_codec == 2 ? "AAC" : "none";
    const char *hfpCodec = stats.hfp_codec == 1 ? "CVSD" : stats.hfp_codec == 2 ? "mSBC" : "none";
#ifdef QBT_HAS_WIFI_COEX
    char line[416];
#else
    char line[320];
#endif
    snprintf(line, sizeof(line), "srv=%u baud=%u acl=%u sco=%u a2dp=%u a2dp_codec=%s hfp_codec=%s "
             "acl_tx=%llu acl_rx=%llu sco_tx=%llu sco_rx=%llu a2dp_tx=%llu",
             snapshot.serving, snapshot.baud, stats.acl_links, stats.sco_links, unsigned(a2dp),
             a2dpCodec, hfpCodec, stats.acl_tx_pkts, stats.acl_rx_pkts, stats.sco_tx_pkts,
             stats.sco_rx_pkts, stats.a2dp_tx_pkts);
#ifdef QBT_HAS_WIFI_COEX
    const size_t used = strlen(line);
    snprintf(line + used, sizeof(line) - used, " coex=%u clamps=%llu restores=%llu toggles=%u",
             snapshot.coex, snapshot.clamps, snapshot.restores, snapshot.toggles);
#endif
    return sysctl_handle_string(oidp, line, sizeof(line), req);
}

} // namespace

SYSCTL_DECL(_kern);
#if XNU_KERNEL_PRIVATE
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_bt_audio_link, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  0, 0, btAudioLinkSysctl, "A", "Xuanyuan Bluetooth audio link telemetry");
#else
SYSCTL_PROC(_kern, OID_AUTO, xuanyuan_bt_audio_link, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            0, 0, btAudioLinkSysctl, "A", "Xuanyuan Bluetooth audio link telemetry");
#endif

namespace {

static void btPublishAudioSnapshot(bool serving, uint32_t baud, const qbt_stats &stats)
{
    const auto &audio = stats.audio;
#ifdef QBT_HAS_WIFI_COEX
    const unsigned coex = __atomic_load_n(&gBtAwdlCoexApplied, __ATOMIC_RELAXED);
    const unsigned toggles = __atomic_load_n(&gBtAwdlCoexToggles, __ATOMIC_RELAXED);
#endif
    // The native worker is the only writer. Sysctl readers copy under the spin lock.
    if (!btAudioLock || (btAudioSnapshot.serving == unsigned(serving) &&
        btAudioSnapshot.baud == baud && memcmp(&btAudioSnapshot.audio, &audio, sizeof(audio)) == 0
#ifdef QBT_HAS_WIFI_COEX
        && btAudioSnapshot.coex == coex && btAudioSnapshot.toggles == toggles
        && btAudioSnapshot.clamps == stats.coex_clamps && btAudioSnapshot.restores == stats.coex_restores
#endif
        ))
        return;
    const auto interruptState = IOSimpleLockLockDisableInterrupt(btAudioLock);
    btAudioSnapshot = {unsigned(serving), baud, audio
#ifdef QBT_HAS_WIFI_COEX
        , coex, toggles, stats.coex_clamps, stats.coex_restores
#endif
    };
    IOSimpleLockUnlockEnableInterrupt(btAudioLock, interruptState);
}

struct BtNativeWorker {
    unsigned powerRequest = 0;
    unsigned wakeGeneration = 0;
};

#ifdef QBT_HAS_WIFI_COEX
// The board hook can wake this worker before native Bluetooth starts.
static BtNativeWorker btNativeWorker;
#endif

static void btWakeNative(void *context)
{
    auto &worker = *static_cast<BtNativeWorker *>(context);
    __atomic_add_fetch(&worker.wakeGeneration, 1u, __ATOMIC_RELEASE);
    thread_wakeup(static_cast<event_t>(context));
}

static int btRequestNativePower(void *context, bool enable)
{
    auto &worker = *static_cast<BtNativeWorker *>(context);
    unsigned idle = 0;
    if (!__atomic_compare_exchange_n(&worker.powerRequest, &idle, enable ? 1u : 2u,
            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return EBUSY;
    btWakeNative(context);
    return 0;
}

static bool btPublishNative(const uint8_t (&address)[6])
{
    bool valid = false;
    for (uint8_t byte : address)
        valid |= byte != 0;
    if (!valid)
        return false;
    static unsigned registration = 0;
    unsigned empty = 0;
    if (!__atomic_compare_exchange_n(&registration, &empty, 1u, false,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return empty == 2u;
    auto *chosen = IORegistryEntry::fromPath("IODeviceTree:/chosen");
    auto *node = IORegistryEntry::fromPath("IODeviceTree:/arm-io/bluetooth");
    auto *provider = IOService::getServiceRoot();
    auto *service = new IOService;
    auto *mac = OSData::withBytes(address, sizeof(address));
    bool published = false;
    if (chosen && node && provider && service && mac && service->init()) {
        auto *encoding = OSDynamicCast(OSData, node->getProperty("transport-encoding"));
        auto *speed = OSDynamicCast(OSData, node->getProperty("transport-speed"));
        service->setName("bluetooth");
        if (encoding && speed && service->setProperty("device_type", "bluetooth") &&
            service->setProperty("transport-encoding", encoding) &&
            service->setProperty("transport-speed", speed) &&
            service->setProperty("local-mac-address", mac) &&
            chosen->setProperty("mac-address-bluetooth0", mac) &&
            node->setProperty("local-mac-address", mac) &&
            service->attach(provider)) {
            service->registerService();
            published = true;
        }
    }
    OSSafeReleaseNULL(mac);
    OSSafeReleaseNULL(service);
    OSSafeReleaseNULL(node);
    OSSafeReleaseNULL(chosen);
    __atomic_store_n(&registration, published ? 2u : 0u, __ATOMIC_RELEASE);
    return published;
}

static void btReportNative(BtFifo &port, bool powered, int result)
{
    struct qbt_info info = {};
    qbt_get_info(port.controller, &info);
    qbt_transport_power_result(powered, result < 0 ? -result : result,
        info.firmware, info.baud);
    kprintf("XGPU XBT NATIVE power=%u rc=%d baud=%u\n", unsigned(powered), result, info.baud);
}

static int btStopNative(BtFifo &port, BtResetState &power)
{
    const int shutdown = qbt_shutdown(port.controller);
#ifdef QBT_HAS_WIFI_COEX
    __atomic_store_n(&gBtAwdlCoexApplied, 0u, __ATOMIC_RELAXED);
#endif
    const bool idle = btIdleEngine(port.uart);
    const bool restored = btRestoreReset(power);
    power = {};
    kprintf("XGPU XBT NATIVE_STOP shutdown=%d idle=%u restored=%u\n",
        shutdown, unsigned(idle), unsigned(restored));
    return idle && restored ? shutdown : -EIO;
}

static int btRunNative(const WifiMmio &uart, const WifiMmio &gcc,
    const WifiMmio &tlmm, BtResetState &power)
{
    BtFifo port{uart, gcc};
    int result = btCreateController(port);
    if (result)
        return result;
    uint8_t address[6] = {};
    btBoardAddress(address);
#ifdef QBT_HAS_WIFI_COEX
    auto &worker = btNativeWorker;
#else
    BtNativeWorker worker;
#endif
    const qbt_transport_ops ops{&worker, btWakeNative, btRequestNativePower};
    result = qbt_transport_init(&ops);
    if (result) {
        qbt_destroy(port.controller);
        return -result;
    }

    btAudioLock = IOSimpleLockAlloc();
    if (btAudioLock) sysctl_register_oid(&sysctl__kern_xuanyuan_bt_audio_link);

    result = btInitializeController(port, address);
    bool powered = result == 0;
    if (powered) {
        const int scan = btCheckDiscovery(port);
        qbt_set_service(port.controller, false);
        kprintf("XGPU XBT NATIVE initial-discovery=%d\n", scan);
    } else {
        btStopNative(port, power);
    }
    btReportNative(port, powered, result);
    bool published = powered && btPublishNative(address);
    kprintf("XGPU XBT NATIVE registry=%u\n", unsigned(published));

    bool serving = false;
    uint64_t lastBytes = 0;
    uint64_t lastActivityNs = 0;
    uint8_t tx[256];
    for (;;) {
        const unsigned wakeGeneration = __atomic_load_n(&worker.wakeGeneration, __ATOMIC_ACQUIRE);
        const unsigned request = __atomic_exchange_n(&worker.powerRequest, 0u, __ATOMIC_ACQ_REL);
        if (request != 0u) {
            const bool enable = request == 1u;
            result = 0;
            if (enable && !powered) {
                result = btPowerOn(tlmm, power) ? btInitializeController(port, address) : -EIO;
                powered = result == 0;
                if (!powered)
                    btStopNative(port, power);
            } else if (!enable && powered) {
                result = btStopNative(port, power);
                powered = serving = false;
            }
            btReportNative(port, powered, result);
            if (powered && !published)
                published = btPublishNative(address);
        }

        unsigned pollMs = 250u;
        struct qbt_info status = {};
        struct qbt_stats stats = {};
        if (powered) {
            const bool active = qbt_transport_active();
            if (active != serving) {
                qbt_set_service(port.controller, active);
                serving = active;
                if (serving) {
                    qbt_get_stats(port.controller, &stats);
                    lastBytes = stats.tx_bytes + stats.rx_bytes;
                    lastActivityNs = btFifoNow(nullptr);
                }
                kprintf("XGPU XBT NATIVE channel=%u\n", unsigned(serving));
            }
            btFifoPump(&port);
            const size_t capacity = qbt_transmit_capacity(port.controller);
            const auto room = static_cast<uint32_t>(capacity < sizeof(tx) ? capacity : sizeof(tx));
            const uint32_t count = room ? qbt_transport_tx_take(tx, room) : 0;
#ifdef QBT_HAS_WIFI_COEX
            const unsigned wanted = __atomic_load_n(&gBtAwdlCoexWanted, __ATOMIC_ACQUIRE);
            if (wanted != __atomic_load_n(&gBtAwdlCoexApplied, __ATOMIC_RELAXED)) {
                qbt_set_wifi_coex(port.controller, wanted != 0);
                __atomic_store_n(&gBtAwdlCoexApplied, wanted, __ATOMIC_RELAXED);
                const unsigned toggles = __atomic_add_fetch(&gBtAwdlCoexToggles, 1u, __ATOMIC_RELAXED);
                if (toggles <= 32)
                    kprintf("XGPU XBT COEX active=%u toggles=%u\n", wanted, toggles);
            }
#endif
            if (count && qbt_transmit(port.controller, tx, count))
                qbt_fail(port.controller, -EIO);
            qbt_step(port.controller);
            qbt_get_info(port.controller, &status);
            if (status.state == 3) {
                btStopNative(port, power);
                powered = serving = false;
                btReportNative(port, false, status.error);
            } else if (serving) {
                qbt_get_stats(port.controller, &stats);
                const uint64_t bytes = stats.tx_bytes + stats.rx_bytes;
                const uint64_t now = btFifoNow(nullptr);
                if (bytes != lastBytes || count > 0 ||
                    (uart.rd(BtRxFifoStatus) & 0x1ffffffu) != 0) {
                    lastActivityNs = now;
                }
                lastBytes = bytes;
                const uint64_t idleNs = now - lastActivityNs;
                if (idleNs < 100ull * kMillisecondScale)
                    pollMs = 1u;
                else if (idleNs < 500ull * kMillisecondScale)
                    pollMs = 4u;
                else
                    pollMs = 15u;
            }
        }

        if (!serving) {
            qbt_get_stats(port.controller, &stats);
            stats.audio.acl_links = stats.audio.sco_links = 0;
            stats.audio.a2dp_codec = stats.audio.hfp_codec = 0;
            stats.audio.last_a2dp_ns = stats.audio.last_sco_ns = 0;
        }
        btPublishAudioSnapshot(serving, powered ? status.baud : 0, stats);

        uint64_t deadline = 0;
        clock_interval_to_deadline(pollMs, kMillisecondScale, &deadline);
        if (assert_wait_deadline(static_cast<event_t>(&worker), THREAD_UNINT, deadline) != THREAD_WAITING)
            continue;
        // Recheck after registering the wait so a TX or power wake cannot be lost.
        if (__atomic_load_n(&worker.wakeGeneration, __ATOMIC_ACQUIRE) != wakeGeneration)
            clear_wait(current_thread(), THREAD_AWAKENED);
        thread_block(THREAD_CONTINUE_NULL);
    }
}

} // namespace

#ifdef QBT_HAS_WIFI_COEX
extern "C" void xuanyuan_bt_set_awdl_coex(int active)
{
    __atomic_store_n(&gBtAwdlCoexWanted, active != 0 ? 1u : 0u, __ATOMIC_RELEASE);
    btWakeNative(&btNativeWorker);
}
#endif

#if defined(BH547_BT_RUNTIME)
extern "C" volatile int xuanyuan_bt_userland_stage, xuanyuan_bt_userland_error;

extern "C" bool xuanyuan_bt_publish_runtime_identity()
{
    kprintf("XGPU XBT RUNTIME stage=%d error=%d\n",
        xuanyuan_bt_userland_stage, xuanyuan_bt_userland_error);
    if (!btHasUartProperties())
        return false;
    uint8_t address[6] = {};
    btBoardAddress(address);
    const bool published = btPublishNative(address);
    kprintf("XGPU XBT RUNTIME registry=%u\n", unsigned(published));
    return published;
}
#endif
#endif
