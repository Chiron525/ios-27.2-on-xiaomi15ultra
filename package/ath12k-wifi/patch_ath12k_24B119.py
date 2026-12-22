#!/usr/bin/env python3
"""Apply the 24B119 Peach passive-scan and stability patches to Ath12kWifi."""

import argparse
from pathlib import Path


SCAN_ARGS = (
    "\tif (req->ie_len) {\n"
    "\t\targ->extraie.ptr = kmemdup(req->ie, req->ie_len, GFP_KERNEL);\n"
    "\t\tif (!arg->extraie.ptr) {\n"
    "\t\t\tret = -ENOMEM;\n"
    "\t\t\tgoto exit;\n"
    "\t\t}\n"
    "\t\targ->extraie.len = req->ie_len;\n"
    "\t}\n\n"
    "\tif (req->n_ssids) {\n"
    "\t\targ->num_ssids = req->n_ssids;\n"
    "\t\tfor (i = 0; i < arg->num_ssids; i++)\n"
    "\t\t\targ->ssid[i] = req->ssids[i];\n"
    "\t} else {\n"
    "\t\targ->scan_f_passive = 1;\n"
    "\t\targ->scan_f_promisc_mode = 1;\n"
    "\t\targ->dwell_time_passive = 300;\n"
    "\t}"
)

PATCHES = (
    (
        "A: reject scans with started Peach vdevs and configure passive scans",
        "out/ath12k-src/mac.c",
        (
            (
                "\tbool create = true;\n\n"
                "\tlockdep_assert_wiphy(hw->wiphy);\n\n"
                "\tarvif = &ahvif->deflink;",
                "\tbool create = true;\n\n"
                "\tlockdep_assert_wiphy(hw->wiphy);\n\n"
                "\tif (ar->ab->hif.bus == ATH12K_BUS_PCI &&\n"
                "\t    ath12k_pci_priv(ar->ab)->dev_id == PEACH_DEVICE_ID &&\n"
                "\t    ar->num_started_vdevs > 0)\n"
                "\t\treturn -EBUSY;\n\n"
                "\tarvif = &ahvif->deflink;",
            ),
            (
                "\tif (!req->n_ssids)\n"
                "\t\tpeach_scan_configure_rx(ar);",
                "\tconst bool peach = ar->ab->hif.bus == ATH12K_BUS_PCI &&\n"
                "\t\t\t   ath12k_pci_priv(ar->ab)->dev_id == PEACH_DEVICE_ID;\n\n"
                "\tif (peach || !req->n_ssids)\n"
                "\t\tpeach_scan_configure_rx(ar);",
            ),
            (
                SCAN_ARGS,
                SCAN_ARGS.replace("if (req->ie_len)", "if (!peach && req->ie_len)", 1)
                .replace("if (req->n_ssids)", "if (!peach && req->n_ssids)", 1)
                .replace(
                    "arg->dwell_time_passive = 300;",
                    "arg->dwell_time_passive = (peach && arvif->is_started) ? 150 : 300;",
                    1,
                ),
            ),
        ),
    ),
    (
        "B: split 5 GHz scans when single-scan support is absent",
        "out/mac80211/scan.c",
        (
            (
                "\tconst bool single_scan = ieee80211_hw_check(&local->hw, SINGLE_SCAN_ON_ALL_BANDS);\n"
                "\tconst bool split_5ghz = !single_scan && !req->n_ssids;",
                "\tconst bool single_scan = ieee80211_hw_check(&local->hw, SINGLE_SCAN_ON_ALL_BANDS);\n"
                "\tconst bool split_5ghz = !single_scan;",
            ),
        ),
    ),
    (
        "C: clear the Peach scan RX configuration flag during recovery",
        "out/ath12k-src/core.c",
        (
            (
                "\tif (ab->is_reset)\n"
                "\t\tset_bit(ATH12K_FLAG_CRASH_FLUSH, &ab->dev_flags);",
                "\tif (ab->is_reset)\n"
                "\t\tset_bit(ATH12K_FLAG_CRASH_FLUSH, &ab->dev_flags);\n"
                "\tclear_bit(ATH12K_FLAG_PEACH_SCAN_RX_CONFIGURED, &ab->dev_flags);",
            ),
        ),
    ),
    (
        "D: acknowledge scans from cached results and raise the TX queue limits",
        "src/nw_mainline.c",
        (
            (
                "  if (stopping || !radio.enabled) { lx_shared_spin_unlock(&boundary_lock); return -ENETDOWN; }\n"
                "  if (scan_waiting) { lx_shared_spin_unlock(&boundary_lock); return 0; } /* Coalesce duplicate UI scan requests. */",
                "  if (stopping || !radio.enabled) { lx_shared_spin_unlock(&boundary_lock); return -ENETDOWN; }\n"
                "  if (scan_waiting) { lx_shared_spin_unlock(&boundary_lock); return 0; } /* Coalesce duplicate UI scan requests. */\n"
                "  if (status.state >= NW_STA_AUTH && status.state <= NW_STA_UP && bss_count > 0) {\n"
                "    scan_ack_pending = true;\n"
                "    lx_shared_spin_unlock(&boundary_lock);\n"
                "    return 0;\n"
                "  }",
            ),
            (
                "  if (stopping || status.state != NW_STA_UP || tx_count >= 256 || tx_bytes + length > 512 * 1024) {",
                "  if (stopping || status.state != NW_STA_UP || tx_count >= 512 || tx_bytes + length > 1024 * 1024) {",
            ),
        ),
    ),
)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mod_dir", type=Path, help="isolated Ath12kWifi directory")
    mod_dir = parser.parse_args().mod_dir.resolve()

    # Validate all anchors before writing any source file.
    updates = []
    for message, relative_path, replacements in PATCHES:
        path = (mod_dir / relative_path).resolve()
        if not path.is_relative_to(mod_dir):
            raise RuntimeError(f"{relative_path} resolves outside {mod_dir}")

        source = path.read_bytes()
        newline = b"\r\n" if source.partition(b"\n")[0].endswith(b"\r") else b"\n"
        for old, new in replacements:
            anchor = old.encode("ascii").replace(b"\n", newline)
            count = source.count(anchor)
            if count != 1:
                raise RuntimeError(f"{path}: expected exactly one match for {old!r}, found {count}")
            replacement = new.encode("ascii").replace(b"\n", newline)
            source = source.replace(anchor, replacement, 1)
        updates.append((message, path, source))

    for message, path, source in updates:
        path.write_bytes(source)
        print(f"Patch {message} applied", flush=True)

    print("patch_ath12k_24B119: all 4 patches applied, including both scan guards", flush=True)


if __name__ == "__main__":
    main()
