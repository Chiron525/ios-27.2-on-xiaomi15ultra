#!/usr/bin/env python3
"""Stage the Peach warm-reset probe in a private BH547 build."""

from pathlib import Path
import sys


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f'Unexpected source for warm-reset integration: {old.splitlines()[0]}')
    return text.replace(old, new, 1)


def stage_mhi(root):
    header = root / 'out/pinned/linux/mhi.h'
    prepare = root / 'out/mhi-src/init.c'
    preload = root / 'src/nw_mhi.c'
    fields = '\tbool wake_set;\n\tunsigned long irq_flags;'
    header_text = replace_once(header.read_text(), fields,
                               fields.replace('\n', '\n\tbool unixnu_preload_done;\n', 1))
    prepared = '\tmutex_unlock(&mhi_cntrl->pm_mutex);\n\n\treturn 0;\n\nerror_reg_offset:'
    prepare_text = replace_once(prepare.read_text(), prepared,
                                '\tmhi_cntrl->unixnu_preload_done = false;\n' + prepared)
    # The production PCI controller's drvdata belongs to ath12k, while the legacy
    # wrapper uses an nw_mhi object. Both paths own an actual mhi_controller.
    preload_text = replace_once(preload.read_text(), '  static int done; if (done) return; done = 1;',
                                '  if (c->unixnu_preload_done) return;\n  c->unixnu_preload_done = true;')
    header.write_text(header_text, newline='\n')
    prepare.write_text(prepare_text, newline='\n')
    preload.write_text(preload_text, newline='\n')


def stage_runner(path):
    helper = Path(__file__).with_name('wifi-warm-reset.inc').read_text()
    worker = 'static void xuanyuan_wifi_s1_worker(void *, wait_result_t) {\n'
    text = replace_once(path.read_text(), worker, helper + '\n' + worker)
    send = 'int controlSend(void *, uint64_t session, const void *bytes, size_t length) {\n'
    text = replace_once(text, send, send + '    if (!gControlRef) return wifiCtrlSend(nullptr, session, bytes, length);\n')
    text = replace_once(text, 'int controlStart() {\n', '''const nw_control_transport gWifiSystemControlTransport{nullptr, controlSend, controlWake};
int controlStart(bool transportBound = false) {
''')
    text = replace_once(text, '''    const nw_control_transport transport{nullptr, controlSend, controlWake};
    const int status = nw_wifi_control_transport_set(&transport);
''', '''    const int status = transportBound ? NW_CONTROL_OK : nw_wifi_control_transport_set(&gWifiSystemControlTransport);
''')
    choose_transport = '''            uint32_t warmDmaReset = 0;
            const bool wifiResetRequested = translatedDma &&
                PE_parse_boot_argn("xdr", &warmDmaReset, sizeof(warmDmaReset)) && (warmDmaReset & 2u);
            const auto &startupTransport = systemInterface ? gWifiSystemControlTransport : ctrlTransport;
            // Warm-reset scans own the transport until the public endpoint is registered.
            const int ctrlSetRc = systemInterface && !wifiResetRequested ? controlStart() :
                nw_wifi_control_transport_set(&startupTransport);
'''
    text = replace_once(text,
        '            const int ctrlSetRc = systemInterface ? controlStart() : nw_wifi_control_transport_set(&ctrlTransport);\n',
        choose_transport)
    scan_logger = 'static int wifiLogScanBss() {\n'
    startup_evidence = r'''static uint32_t gWifiQmiReady;
static uint64_t gWifiHtcResources;

static void wifiClearStartupEvidence()
{
    __atomic_store_n(&gWifiQmiReady, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifiHtcResources, 0u, __ATOMIC_RELEASE);
}

static void wifiRecordStartupEvidence(const char *line)
{
    constexpr char QmiReady[] = "qmi: FW_READY";
    if (!strncmp(line, QmiReady, sizeof(QmiReady) - 1) &&
        (line[sizeof(QmiReady) - 1] == '\0' || line[sizeof(QmiReady) - 1] == '\n'))
        __atomic_store_n(&gWifiQmiReady, 1u, __ATOMIC_RELEASE);

    constexpr char HtcReady[] = "htc: target credits=";
    unsigned credits, bytes;
    if (!strncmp(line, HtcReady, sizeof(HtcReady) - 1) &&
        sscanf(line + sizeof(HtcReady) - 1, "%u size=%u", &credits, &bytes) == 2 && credits && bytes)
        __atomic_store_n(&gWifiHtcResources, (uint64_t(credits) << 32) | bytes, __ATOMIC_RELEASE);
}

'''
    scan_evidence = r'''    const uint64_t htc = __atomic_load_n(&gWifiHtcResources, __ATOMIC_ACQUIRE);
    if (htc && __atomic_load_n(&gWifiQmiReady, __ATOMIC_ACQUIRE) && nw_wifi_stats.stage >= 4u)
        kprintf("XGPU XWIFI DMA_STARTUP qmi_ready=1 htc_credits=%u htc_size=%u\n",
                uint32_t(htc >> 32), uint32_t(htc));
'''
    text = replace_once(text, scan_logger, startup_evidence + scan_logger + scan_evidence)
    log_callback = 'static void wifiPlatLog(int level, const char *line) {\n    if (!line) return;\n'
    text = replace_once(text, log_callback, log_callback + '    wifiRecordStartupEvidence(line);\n')
    start = '            const int startRc = nw_wifi_start(&plat, &board);\n'
    text = replace_once(text, start, '            wifiClearStartupEvidence();\n' + start)
    probe = '''            if (translatedDma) {
                const int scanRc = nw_wifi_scan(nullptr, 0);
                kprintf("XGPU XWIFI DMA_SCAN rc=%d\\n", scanRc);
            }
'''
    staged = '''            if (wifiResetRequested) {
                const bool recovered = wifiWarmReset(parf, phy, dbi, conf, mhi, gcc, mapSz, plat, board,
                                                     startupTransport, (warmDmaReset & 8u) != 0u);
                const int publishControl = recovered && systemInterface ? controlStart(true) : 0;
                if (!recovered || publishControl) {
                    if (publishControl)
                        kprintf("XGPU XDMA wifi warm-reset failed step=publish-control rc=%d\\n", publishControl);
                    if (wifiRootLinkUp(dbi)) wifiBlockBusMaster(conf);
                    (void)native_ufs_wifi_dma_quarantine();
                    for (;;) IOSleep(1000);
                }
            }
            bool dmaScanPending = translatedDma && !wifiResetRequested;
'''
    text = replace_once(text, probe, staged)
    loop = '                const uint64_t t0 = wifiNowNs();\n'
    start_scan = '''                if (dmaScanPending && nw_wifi_stats.stage >= 4u) {
                    dmaScanPending = false;
                    kprintf("XGPU XWIFI DMA_SCAN rc=%d\\n", nw_wifi_scan(nullptr, 0));
                }
'''
    text = replace_once(text, loop, start_scan + loop)
    path.write_text(text, newline='\n')


if __name__ == '__main__':
    mode, filename = sys.argv[1:]
    action = {'mhi': stage_mhi, 'runner': stage_runner}[mode]
    action(Path(filename))
