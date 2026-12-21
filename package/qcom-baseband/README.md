# QcomBaseband

Qualcomm baseband bridge for XNU and iOS, with the SC7180 IPA v4.2 data path.

The implementation is by **HoshinoYumeka ([@chiba233](https://github.com/chiba233))**. It is extracted from [Trogdor-ipadOS](https://github.com/chiba233/Trogdor-ipadOS) at `58b5bc8bfc04482014ff403078435e581e58a5b0`. Original commits, authors and the BSD-2-Clause license are retained. [UPSTREAM.json](UPSTREAM.json) records source paths, original hashes and local compatibility patches.

## Implementation

| Directory | Contents |
| --- | --- |
| `baseband/` | QMUX/QRTR, QMI CTL, SAHARA, AppleBaseband services, IPA data-port setup, SIM activation identity, raw-IP PDP interfaces and eSIM Tape/UIM. |
| `ipa/` | IPA v4.2 configuration, GSI, command/RX channels, QMI startup handshake and QMAP framing. |
| `platform/coachz/` | SC7180 DMA layout, startup/poll wiring and the XNU firmware/service integration patch. |
| `tests/` | Imported protocol and register models. |

The Coachz implementation runs on iOS 17 (21H461). With the device's factory FSG data, About shows IMEI, ICCID and modem firmware. A valid SIM registers on LTE roaming with CS/PS attached. The status bar displays the operator and signal bars directly after a cold boot. Each ABM channel buffers up to 1,024 frames; the first 32 drops per channel report queue depth and message headers. The bridge reads ICCID and IMSI from the card and publishes them in reading-order BCD in the activation indication. The SIM matches its carrier bundle and LTE is shown. The carrier bundle's PRI/GRI segments are acknowledged and discarded, followed by FileTransferStatus `0xa001`, so CommCenter caches the configuration and stops resetting the baseband. BSP `0xb001` returns the chip ID and serial reported over BHI. Cellular IPv4 web loading works, including after PDP reconnects; IPv6 data, APN editing and long sessions are pending.

The bridge opens the IPA data port through DPM, configures WDA raw IP/QMAPv4, and translates the Apple PCIe endpoint to the modem's embedded endpoint. DPM/WDA setup and WDS/QOS binding succeed on Coachz. Activation indications include service-provisioned, accepted-slot, ICCID and IMSI fields. The raw-IP interfaces `pdp_ip0` through `pdp_ip3` map to QMAP muxes 1 through 4 with MTU 1492. WDS replies control each IPv4/IPv6 family independently; the IPA owner thread sends and receives packets. EFS writes currently live in memory until reboot.

The PDP interface reports an MTU range of 1280–1492 and accepts multicast add and delete ioctls. Where XNU exposes congestion ioctls, the driver tracks congestion per interface. On SM8750, applying an address sets both `IFF_UP` and `IFF_RUNNING`.

A four-entry read-only ES10 cache reuses card responses without switching away from the active SIM. State-changing card commands clear the cache. QMI header tracing has a 6,000-line budget.

The eSIM Tape bridge discovers actual eUICC slots, preserves capability fields in card-status replies and indications, and maps VINYL requests to ISD-R logical-channel APDUs. Legacy GetCsn returns `0x204` so the native driver completes slot initialization. EID/capability requests use TLV `0x01`; Tape result headers are 11 bytes. Challenge, authentication and download preparation share one channel for the owning client. Terminal operations, errors, disconnect or 180 seconds of inactivity close the session and restore the original slot mapping. Recovery queries return an empty record set. The host models pass. On Coachz, eSIM appears in Settings with an incomplete page; profile provisioning remains unverified. Other Apple-private QMI requests return unsupported. SAHARA consumes the Apple boot exchange while the modem runs its Qualcomm firmware.

## Mav25 integration

On the SM8750 Mav25 adapter, DPM uses AP-to-modem endpoint 16 as modem RX and modem-to-AP endpoint 23 as modem TX. The bridge negotiates raw IP and prefers QMAPv5, then QMAPv4 and QMAP. The board supplies the IPA/GSI v5.5 packet path. The read-only `coachz_baseband_get_data_state` API reports negotiation and PDP state without subscriber identities or addresses. The hardware mapping and Wi-Fi-off 5G data path require device verification. On Xuanyuan, the bridge rewrites existing endpoint TLVs in WDS Bind Data Port (`0x0089`) and WDA Set Capability (`0x0030`). PDP TX requeues packets on transient IPA backpressure. The `XGPU XBB` diagnostics report bounded WDS, DPM/WDA and endpoint metadata, plus PDP family-mask changes.

An ADT `/baseband` node selects the Mav25 bridge when the Coachz enable property is absent. The board supplies QRTR service announcements and traffic through `QcomBaseband.h`. Call `coachz_baseband_set_bootstage(2)` when the transport is ready. AppleBasebandPCIControl publishes the 32-bit `bootstage` property and delivers an interest notification. The bridge publishes the 18 PCI channels, AppleIPAppender and four raw-IP PDP interfaces.

The bridge handles the Mav25 BSP activation subscription locally, filters known Apple NAS/WDS vendor TLVs and forwards ordinary QMI traffic. Selected Apple-private NAS, WDS, VOICE, MAVIMS and MFSE requests receive local success. NAS `0x1007` also returns the UAC result TLV. The bridge returns QMI errors for unsupported private messages, PDC activation and WDS profile deletion. UIM status supplies presence and readiness for two logical slots. The bridge acknowledges UIM `0x006e` locally. If an unassigned GW session has no explicit mapping and the modem reports a detected USIM eligible for activation, the bridge can use Slot 1 for GW primary or Slot 2 for GW secondary.

The QMUX bridge supports 192 clients. On SM8750 Mav25, host NAS clients share QRTR ports `0x41c0` and `0x41c1` for subscriptions 0 and 1. The bridge caches successful BindSubscription replies per port, restores the original QMUX transactions on responses and fans out NAS indications within the matching subscription. Host release leaves the shared ports active. A NAS server change clears bindings and in-flight requests. A later failed bind response leaves a successful binding active. The bridge retains enabled NAS `0x0003` standard one-byte indication flags per subscription. It records flags after queueing succeeds and clears them on a NAS server change or when the last host client leaves the subscription.

On Xuanyuan, `kern.xuanyuan_bb_qmi` reports traffic counters, SIM presence and readiness, and GW provisioning mappings. The 4608-byte `kern.xuanyuan_bb_qmi_log` combines startup and recent traffic. Tokens contain the service and message IDs, type and optional QMI result error. `H` marks requests queued for the modem, `M` marks modem responses and indications, `L` marks locally answered service requests and `C` marks CTL client allocation failures. The header tokens exclude subscriber data and message payloads. The bounded `DIAG:` prefix records DMS, NAS, WDS and UIM protocol states and errors, with TLV lists limited to tags and lengths. Separate quotas cover NAS flag-merge counts, signal indication subscriptions, SIM identity availability flags and the DSD default data subscription enum. `APP:` reports the AppleIPAppender selector bitmask, enable state and call count. The `APP:` line adds a field in the form `uioctl=<count>[<hex commands>]` when an unsupported PDP ioctl occurs. The decimal count includes repeats and saturates at 2^32−1. The list retains the first eight distinct command numbers in encounter order. `TAIL:` follows the optional `TOP:` line and contains the last 64 QMI events in chronological order. After QMI traffic has been sent, removal of the last DMS server freezes that history until DMS returns. The startup trace and `TOP:` continue updating while the tail is frozen. `QMI:` holds the startup trace. `DIAG:` takes up to 12 generic WDS requests and 12 local or modem replies, excluding message `0x00af`. Data-call lifecycle messages `0x0020`, `0x0021`, `0x0022` and `0x002d` have reserved space for up to eight requests and eight replies. WDS requests show raw and filtered TLV tags and lengths, with shorter tag lists for the lifecycle messages. `TOP:` lists up to six message headers seen at least 25 times since boot, in descending count order.

The live `RAD:` line follows `APP:` and updates independently of the startup quotas. For each NAS subscription, `4e` and `4d` count successful System Info indications and Get System Info responses. `lte` and `nr` use the order `srv/true_srv/pref/dom/cap/roam/forb`. The preferred data path flag (`pref`) comes from the third byte of the LTE status TLV `0x14` or NR status TLV `0x4c` (indication) / `0x4a` (response). The service capability (`cap`) comes from LTE System Info TLV `0x19` or NR System Info TLV `0x4d` (indication) / `0x4b` (response), with `-1` when its validity flag is clear. `dc` shows EN-DC availability and DCNR restriction. `t=[…]` shows the latest successful System Info message's TLV tags and lengths, up to 47 characters.

`33` shows queued Set System Selection Preference requests, stripped requests acknowledged locally, and the latest modem error. The queued request updates `d` (service domain, `0x18`, u32), `m` (hex mode preference, `0x11`, u16), `e` (emergency mode, `0x10`, u8), `n` (automatic or manual selection, first byte of `0x16`) and `dur` (change duration, `0x17`, u8) only when the corresponding TLV is present with a usable length. Unseen values are `-1`. `d=[…]` retains the first six service-domain values in send order. `q=[…]` records the latest queued request's filtered TLV tags and lengths, up to 31 characters.

On SM8750 Mav25, NAS `0x0033` respects the subscription's NR mode preference. When NR is allowed, the bridge changes NR Disable Mode from SA-disabled (`1`) to both SA and NSA enabled (`0`). If the host returns from LTE-only to NR without a Disable Mode after sending `3`, the bridge appends mode `0`. `RAD:` reports the requested, sent and reported Disable Mode in `nd`, the mode preference used for requests in `m33`, and the preference returned by NAS `0x0034` in `m34`. `ims` counts NAS `0x0073` responses and `0x0074` indications whose LTE or NR capability mask needed the IMS Voice bit restored.

The bridge strips VOICE Dial Call TLVs `0x60` and `0x61`. WMS Raw Send requests that omit TLV `0x13` receive `0x13=0` to select NAS. `vd`, `ve` and `vi` report dial requests and errors, end requests and call status enums. `wms` reports raw sends, TLV insertions, successful replies, the latest error and the modem message ID. These counters and enums omit call handles and message payloads.

The tag lists contain complete hexadecimal tag and decimal length pairs. `a5` counts WDS `0x00a5` indications across the bridge and reports the latest list in up to 31 characters. Counters saturate at 2^32−1. A NAS server change resets the snapshot. The compile-time buffer bound keeps the report prefix and at least 32 bytes of startup trace within 4608 bytes. The general `DIAG:` buffer uses 992 bytes, with 672 bytes reserved separately for WDS lifecycle entries and room for all 64 `TAIL:` events.

Read `kern.xuanyuan_bb_tftp_err` for the total TFTP error count and the first distinct request rejections under the firmware and RFS namespaces. Each entry contains the numeric opcode, error code and a sanitized path of up to 64 characters. The table retains eight entries. The 512-byte sysctl emits as many complete entries as fit.

On iOS 27.2, Mav25 NAS filtering removes Apple TLVs `0xa5`, `0xa8` and `0xd0`. The bridge logs and answers NAS `0x0003` and `0x0033` locally with success when filtering removes all of their TLVs.

Host models cover control dispatch, client capacity, NAS multiplexing, QMI filtering, activation and UIM provisioning. Device and data-path verification require the board transport and runtime.

## Build

From a UniXNU resolved target tree with XNU compile records:

```sh
python3 drivers/QcomBaseband/scripts/build.py --tree .
```

This builds `build/qcom-baseband/libQcomBaseband.a` with the baseband IOKit bridge. Add `--coachz` to include the SC7180 IPA configuration, GSI and board adapter. `coachz_modem.c` includes the command, RX and modem implementations in one translation unit. `coachz_baseband.cpp` includes `coachz_bb_pdp.cpp` in its C++ translation unit. The build uses the selected kernel's compile records.

A board provides modem power/firmware startup, SMEM/SMP2P, GLINK/QRTR transport and rmtfs. It calls the bridge through [QcomBaseband.h](baseband/QcomBaseband.h) and supplies `coachz_modem_data_send` and `coachz_modem_data_receiver` on the QRTR/IPA owner thread. `--coachz` supplies these packet hooks through the SC7180 adapter. See [Coachz integration](platform/coachz/README.md) and the [porting guide](https://unixnu.com/porting/baseband).

Run the imported host models with `python3 scripts/check.py`. Run the Mav25 production request and diagnostic checks with `python3 tests/check_mav25_production.py` using Clang ASan and UBSan. Test cellular traffic with a SIM that has an active data plan.

Vendor modem firmware, EFS/NV data and Apple `.bbfw` files are external build inputs. Record their source and destination in the device repository's `proprietary-files.txt`.
