#!/usr/bin/env python3
"""Apply Qualcomm Peach (17cb:110e) patches to the UniXNU/Ath12kWifi build checkout."""
import os
import sys
from pathlib import Path


def deref_read(path: Path) -> str:
    data = path.read_text()
    if path.is_symlink():
        path.unlink()
        path.write_text(data, newline="\n")
    return data


def sub_once(text: str, old: str, new: str, label: str) -> str:
    n = text.count(old)
    assert n == 1, f"{label}: expected 1 match, found {n} for {old[:80]!r}"
    return text.replace(old, new, 1)


def main():
    if len(sys.argv) != 2:
        raise SystemExit(f"Usage: {sys.argv[0]} <Ath12kWifi-root>")
    root = Path(sys.argv[1]).resolve()
    out = root / "out"
    assert (out / "ath12k-src").is_dir()

    # Patch the generated out/ copies from tools/prepare.sh.
    # 1. Register the Peach PCI device ID and share it with the QMI code.
    p = out / "ath12k-src/pci.h"
    s = deref_read(p)
    pci_guard = "#define ATH12K_PCI_H\n"
    s = sub_once(
        s, pci_guard,
        pci_guard + "\n#define PEACH_DEVICE_ID\t\t\t0x110e\n",
        "pci.h Peach device ID",
    )
    p.write_text(s, newline="\n")

    p = out / "ath12k-src/wifi7/pci.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "\t{ PCI_VDEVICE(QCOM, QCC2072_DEVICE_ID) },\n",
        "\t{ PCI_VDEVICE(QCOM, QCC2072_DEVICE_ID) },\n\t{ PCI_VDEVICE(QCOM, PEACH_DEVICE_ID) },\n",
        "pci.c table",
    )
    s = sub_once(
        s,
        "\tcase QCC2072_DEVICE_ID:\n\t\tab->id.bdf_search",
        "\tcase QCC2072_DEVICE_ID:\n\tcase PEACH_DEVICE_ID:\n\t\tab->id.bdf_search",
        "pci.c switch",
    )
    p.write_text(s, newline="\n")

    # 2. wifi7/hal_qcc2072.c: Peach GCC hot reset is 0x1e40304
    p = out / "ath12k-src/wifi7/hal_qcc2072.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "\t.gcc_gcc_pcie_hot_rst = 0x1e65304,\n",
        "\t.gcc_gcc_pcie_hot_rst = 0x1e40304,\t/* peach GCC at 0x1e40000 */\n",
        "hal_qcc2072.c hot_rst",
    )
    p.write_text(s, newline="\n")

    # 3. wifi7/hw.c: configure qcc2072 hw1.0 entry for Peach external sleep clk, CNSS_AUX_UC_SUPPORT_V01 only, no idle_ps
    p = out / "ath12k-src/wifi7/hw.c"
    s = deref_read(p)
    i = s.index('.name = "qcc2072 hw1.0"')
    head, tail = s[:i], s[i:]
    tail = sub_once(tail, "\t\t.internal_sleep_clock = true,\n", "\t\t.internal_sleep_clock = false,\t/* external PMK8550 32kHz sleep clock */\n", "hw.c sleep_clk")
    tail = sub_once(tail, "\t\t.idle_ps = true,\n", "\t\t.idle_ps = false,\t/* skip WMI_PDEV_PARAM_IDLE_PS_CONFIG=1 */\n", "hw.c idle_ps")
    tail = sub_once(
        tail,
        "\t\t.supports_sta_ps = true,\n",
        "\t\t.supports_sta_ps = false,\t/* Peach: keep STA PS disabled */\n",
        "hw.c supports_sta_ps",
    )
    old_feat = (
        "\t\t.qmi_cnss_feature_bitmap = BIT(CNSS_QDSS_CFG_MISS_V01) |\n"
        "\t\t\t\t\t   BIT(CNSS_PCIE_PERST_NO_PULL_V01) |\n"
        "\t\t\t\t\t   BIT(CNSS_AUX_UC_SUPPORT_V01),\n"
    )
    tail = sub_once(
        tail,
        old_feat,
        "\t\t.qmi_cnss_feature_bitmap = BIT(CNSS_PCIE_PERST_NO_PULL_V01) | BIT(CNSS_AUX_UC_SUPPORT_V01),\t/* Peach PianoWifi parity */\n",
        "hw.c feature_bitmap",
    )
    tail = sub_once(
        tail,
        "\t\t.supports_shadow_regs = true,\n",
        "\t\t.supports_shadow_regs = false,\t/* Peach: direct R2 HP/TP like PianoWifi */\n",
        "hw.c shadow_regs",
    )
    assert "\t\t.rfkill_pin = 0,\n" in tail
    p.write_text(head + tail, newline="\n")

    # 3b. wifi7/mhi.c: match cnss2 Peach MHI config (no ER1 irq moderation, m2_no_db)
    p = out / "ath12k-src/wifi7/mhi.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "static struct mhi_event_config ath12k_wifi7_mhi_events_wcn7850[] = {\n"
        "\t{\n"
        "\t\t.num_elements = 32,\n"
        "\t\t.irq_moderation_ms = 0,\n"
        "\t\t.irq = 1,\n"
        "\t\t.mode = MHI_DB_BRST_DISABLE,\n"
        "\t\t.data_type = MHI_ER_CTRL,\n"
        "\t\t.hardware_event = false,\n"
        "\t\t.client_managed = false,\n"
        "\t\t.offload_channel = false,\n"
        "\t},\n"
        "\t{\n"
        "\t\t.num_elements = 256,\n"
        "\t\t.irq_moderation_ms = 1,\n"
        "\t\t.irq = 2,\n"
        "\t\t.mode = MHI_DB_BRST_DISABLE,\n"
        "\t\t.priority = 1,\n"
        "\t\t.hardware_event = false,\n"
        "\t\t.client_managed = false,\n"
        "\t\t.offload_channel = false,\n"
        "\t},\n"
        "};\n\n"
        "const struct mhi_controller_config ath12k_wifi7_mhi_config_wcn7850 = {\n"
        "\t.max_channels = 128,\n"
        "\t.timeout_ms = 2000,\n"
        "\t.use_bounce_buf = false,\n"
        "\t.buf_len = 8192,\n"
        "\t.num_channels = ARRAY_SIZE(ath12k_wifi7_mhi_channels_wcn7850),\n"
        "\t.ch_cfg = ath12k_wifi7_mhi_channels_wcn7850,\n"
        "\t.num_events = ARRAY_SIZE(ath12k_wifi7_mhi_events_wcn7850),\n"
        "\t.event_cfg = ath12k_wifi7_mhi_events_wcn7850,\n"
        "};",
        "static struct mhi_event_config ath12k_wifi7_mhi_events_wcn7850[] = {\n"
        "\t{\n"
        "\t\t.num_elements = 32,\n"
        "\t\t.irq_moderation_ms = 0,\n"
        "\t\t.irq = 1,\n"
        "\t\t.mode = MHI_DB_BRST_DISABLE,\n"
        "\t\t.data_type = MHI_ER_CTRL,\n"
        "\t\t.hardware_event = false,\n"
        "\t\t.client_managed = false,\n"
        "\t\t.offload_channel = false,\n"
        "\t},\n"
        "\t{\n"
        "\t\t.num_elements = 256,\n"
        "\t\t.irq_moderation_ms = 0,\n"
        "\t\t.irq = 2,\n"
        "\t\t.mode = MHI_DB_BRST_DISABLE,\n"
        "\t\t.priority = 1,\n"
        "\t\t.hardware_event = false,\n"
        "\t\t.client_managed = false,\n"
        "\t\t.offload_channel = false,\n"
        "\t},\n"
        "};\n\n"
        "const struct mhi_controller_config ath12k_wifi7_mhi_config_wcn7850 = {\n"
        "\t.max_channels = 128,\n"
        "\t.timeout_ms = 2000,\n"
        "\t.use_bounce_buf = false,\n"
        "\t.buf_len = 8192,\n"
        "\t.num_channels = ARRAY_SIZE(ath12k_wifi7_mhi_channels_wcn7850),\n"
        "\t.ch_cfg = ath12k_wifi7_mhi_channels_wcn7850,\n"
        "\t.num_events = ARRAY_SIZE(ath12k_wifi7_mhi_events_wcn7850),\n"
        "\t.event_cfg = ath12k_wifi7_mhi_events_wcn7850,\n"
        "\t.m2_no_db = true,\n"
        "};",
        "wifi7/mhi.c Peach MHI config",
    )
    p.write_text(s, newline="\n")

    # 4. qmi.c: drop TLV 0x33, make aux_uc failure non-fatal, download QDSS trace cfg (msg 0x44) after AUX
    p = out / "ath12k-src/qmi.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "\treq.nw_on_demand_mem_valid = 1;\n\treq.nw_on_demand_mem = 1;\n",
        "\t/* TLV 0x33 intentionally omitted for Peach */\n",
        "qmi.c drop on_demand_mem",
    )
    s = sub_once(
        s,
        '\t\t\tath12k_warn(ab, "qmi failed to send aux_uc info req: %d\\n", ret);\n\t\t\treturn ret;\n',
        '\t\t\tath12k_warn(ab, "qmi failed to send aux_uc info req: %d (continuing)\\n", ret);\n\t\t\tret = 0;\n',
        "qmi.c aux nonfatal",
    )
    qdss_code = r'''
/* Peach QDSS trace config download after AUX microcode (QMI message 0x0044). */
#define NW_QMI_QDSS_CFG_DOWNLOAD_REQ		0x0044
#define NW_QMI_QDSS_CFG_DOWNLOAD_REQ_MAX_LEN	6167
#define NW_QMI_QDSS_CFG_PIECE			6144

struct nw_qdss_cfg_req {
	u8 total_size_valid;
	u32 total_size;
	u8 seg_id_valid;
	u32 seg_id;
	u8 data_valid;
	u32 data_len;
	u8 data[NW_QMI_QDSS_CFG_PIECE];
	u8 end_valid;
	u8 end;
};

struct nw_qdss_cfg_resp {
	struct qmi_response_type_v01 resp;
};

static const struct qmi_elem_info nw_qdss_cfg_req_ei[] = {
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x10, .offset = offsetof(struct nw_qdss_cfg_req, total_size_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), .array_type = NO_ARRAY,
	  .tlv_type = 0x10, .offset = offsetof(struct nw_qdss_cfg_req, total_size) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x11, .offset = offsetof(struct nw_qdss_cfg_req, seg_id_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), .array_type = NO_ARRAY,
	  .tlv_type = 0x11, .offset = offsetof(struct nw_qdss_cfg_req, seg_id) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x12, .offset = offsetof(struct nw_qdss_cfg_req, data_valid) },
	{ .data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = sizeof(u16), .array_type = NO_ARRAY,
	  .tlv_type = 0x12, .offset = offsetof(struct nw_qdss_cfg_req, data_len) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = NW_QMI_QDSS_CFG_PIECE, .elem_size = sizeof(u8),
	  .array_type = VAR_LEN_ARRAY, .tlv_type = 0x12, .offset = offsetof(struct nw_qdss_cfg_req, data) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x13, .offset = offsetof(struct nw_qdss_cfg_req, end_valid) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x13, .offset = offsetof(struct nw_qdss_cfg_req, end) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

static const struct qmi_elem_info nw_qdss_cfg_resp_ei[] = {
	{ .data_type = QMI_STRUCT, .elem_len = 1, .elem_size = sizeof(struct qmi_response_type_v01),
	  .array_type = NO_ARRAY, .tlv_type = 0x02, .offset = offsetof(struct nw_qdss_cfg_resp, resp),
	  .ei_array = qmi_response_type_v01_ei },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

static int nw_qmi_qdss_cfg_send(struct ath12k_base *ab)
{
	const struct firmware *fw;
	struct nw_qdss_cfg_req *req;
	struct nw_qdss_cfg_resp resp;
	struct qmi_txn txn;
	const u8 *at;
	size_t left;
	u32 piece = 0;
	int ret = 0;

	fw = ath12k_core_firmware_request(ab, "qdss_trace_config.cfg");
	if (IS_ERR(fw)) {
		ath12k_warn(ab, "qmi qdss: no trace configuration: %ld\n", PTR_ERR(fw));
		return PTR_ERR(fw);
	}
	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req) {
		release_firmware(fw);
		return -ENOMEM;
	}
	at = fw->data;
	left = fw->size;
	while (left) {
		memset(req, 0, sizeof(*req));
		memset(&resp, 0, sizeof(resp));
		req->total_size_valid = 1;
		req->total_size = left;
		req->seg_id_valid = 1;
		req->seg_id = piece;
		req->data_valid = 1;
		req->end_valid = 1;
		if (left > NW_QMI_QDSS_CFG_PIECE) {
			req->data_len = NW_QMI_QDSS_CFG_PIECE;
		} else {
			req->data_len = left;
			req->end = 1;
		}
		memcpy(req->data, at, req->data_len);
		ret = qmi_txn_init(&ab->qmi.handle, &txn, nw_qdss_cfg_resp_ei, &resp);
		if (ret < 0) {
			ath12k_warn(ab, "qmi qdss: piece %u: txn init %d\n", piece, ret);
			break;
		}
		ret = qmi_send_request(&ab->qmi.handle, NULL, &txn, NW_QMI_QDSS_CFG_DOWNLOAD_REQ,
				       NW_QMI_QDSS_CFG_DOWNLOAD_REQ_MAX_LEN, nw_qdss_cfg_req_ei, req);
		if (ret < 0) {
			qmi_txn_cancel(&txn);
			ath12k_warn(ab, "qmi qdss: piece %u: send %d\n", piece, ret);
			break;
		}
		ret = qmi_txn_wait(&txn, msecs_to_jiffies(ATH12K_QMI_WLANFW_TIMEOUT_MS));
		if (ret < 0) {
			ath12k_warn(ab, "qmi qdss: piece %u: no answer %d\n", piece, ret);
			break;
		}
		if (resp.resp.result != QMI_RESULT_SUCCESS_V01) {
			ath12k_warn(ab, "qmi qdss: piece %u refused, result %d, err %d\n", piece,
				    resp.resp.result, resp.resp.error);
			ret = -EINVAL;
			break;
		}
		ret = 0;
		at += req->data_len;
		left -= req->data_len;
		piece++;
	}
	if (!ret)
		ath12k_info(ab, "qmi qdss: trace configuration sent, %zu bytes in %u pieces\n", fw->size, piece);
	kfree(req);
	release_firmware(fw);
	return ret;
}
'''
    bdf_hdr = (
        "/* clang stack usage explodes if this is inlined */\n"
        "static noinline_for_stack\n"
        "int ath12k_qmi_event_load_bdf("
    )
    s = sub_once(s, bdf_hdr, qdss_code.lstrip("\n") + "\n" + bdf_hdr, "qmi.c insert qdss fn")
    bi = s.index("int ath12k_qmi_event_load_bdf(")
    bj = s.index("\n\treturn ret;\n}\n", bi)
    s = (
        s[:bj]
        + '\n\n\tif (nw_qmi_qdss_cfg_send(ab))\n\t\tath12k_warn(ab, "qmi qdss: trace configuration not sent\\n");\n\tret = 0;'
        + s[bj:]
    )
    p.write_text(s, newline="\n")

    # 5. core.c: fetch Peach ELF board data (bdwlan.e<id> / bdwlan.elf -> bd_o1.elf) before board.bin
    #    and defer ath12k_hif_irq_enable until station peer setup.
    p = out / "ath12k-src/core.c"
    s = deref_read(p)
    old_bd = "\tbd_api = 1;\n\tret = ath12k_core_fetch_board_data_api_1(ab, bd, ATH12K_DEFAULT_BOARD_FILE);\n"
    new_bd = (
        "\tbd_api = 1;\n\t{\n\t\tchar peach[24];\n\t\tu32 id = ab->qmi.target.board_id;\n\n"
        '\t\tif (id < 0xff)\n\t\t\tsnprintf(peach, sizeof(peach), "bdwlan.e%02x", id);\n'
        '\t\telse if (id == 0xff)\n\t\t\tsnprintf(peach, sizeof(peach), "bdwlan.elf");\n'
        '\t\telse\n\t\t\tsnprintf(peach, sizeof(peach), "bdwlan%02x.e%02x", (id >> 8) & 0xff, id & 0xff);\n'
        '\t\tath12k_info(ab, "board data: board id 0x%x, %s\\n", id, peach);\n'
        '\t\tif (!ath12k_core_fetch_board_data_api_1(ab, bd, peach) ||\n'
        '\t\t    !ath12k_core_fetch_board_data_api_1(ab, bd, "bdwlan.elf"))\n\t\t\tgoto success;\n\t}\n'
        "\tret = ath12k_core_fetch_board_data_api_1(ab, bd, ATH12K_DEFAULT_BOARD_FILE);\n"
    )
    s = sub_once(s, old_bd, new_bd, "core.c peach bdf")
    s = sub_once(
        s,
        "\t\tath12k_hif_irq_enable(ab);\n",
        '\t\tath12k_info(ab, "core: deferring hif_irq_enable until station peer setup\\n");\n',
        "core.c defer hif_irq_enable",
    )
    p.write_text(s, newline="\n")

    # 6. mac.c: skip post-vdev-create WMI_VDEV_PARAM_NSS and WMI_VDEV_TYPE_STA PS burst
    p = out / "ath12k-src/mac.c"
    s = deref_read(p)
    old_nss = (
        "\tnss = hweight32(ar->cfg_tx_chainmask) ? : 1;\n"
        "\tret = ath12k_wmi_vdev_set_param_cmd(ar, arvif->vdev_id,\n"
        "\t\t\t\t\t    WMI_VDEV_PARAM_NSS, nss);\n"
        "\tif (ret) {\n"
        '\t\tath12k_warn(ab, "failed to set vdev %d chainmask 0x%x, nss %d :%d\\n",\n'
        "\t\t\t    arvif->vdev_id, ar->cfg_tx_chainmask, nss, ret);\n"
        "\t\tgoto err_vdev_del;\n"
        "\t}\n"
    )
    new_nss = (
        "\tnss = hweight32(ar->cfg_tx_chainmask) ? : 1;\n"
        "\t(void)nss;\t/* Peach: skip post-vdev-create WMI_VDEV_PARAM_NSS */\n"
    )
    s = sub_once(s, old_nss, new_nss, "mac.c skip nss")

    old_sta_ps = (
        "\tcase WMI_VDEV_TYPE_STA:\n"
        "\t\tparam_id = WMI_STA_PS_PARAM_RX_WAKE_POLICY;\n"
        "\t\tparam_value = WMI_STA_PS_RX_WAKE_POLICY_WAKE;\n"
        "\t\tret = ath12k_wmi_set_sta_ps_param(ar, arvif->vdev_id,\n"
        "\t\t\t\t\t\t  param_id, param_value);\n"
        "\t\tif (ret) {\n"
        '\t\t\tath12k_warn(ar->ab, "failed to set vdev %d RX wake policy: %d\\n",\n'
        "\t\t\t\t    arvif->vdev_id, ret);\n"
        "\t\t\tgoto err_peer_del;\n"
        "\t\t}\n\n"
        "\t\tparam_id = WMI_STA_PS_PARAM_TX_WAKE_THRESHOLD;\n"
        "\t\tparam_value = WMI_STA_PS_TX_WAKE_THRESHOLD_ALWAYS;\n"
        "\t\tret = ath12k_wmi_set_sta_ps_param(ar, arvif->vdev_id,\n"
        "\t\t\t\t\t\t  param_id, param_value);\n"
        "\t\tif (ret) {\n"
        '\t\t\tath12k_warn(ar->ab, "failed to set vdev %d TX wake threshold: %d\\n",\n'
        "\t\t\t\t    arvif->vdev_id, ret);\n"
        "\t\t\tgoto err_peer_del;\n"
        "\t\t}\n\n"
        "\t\tparam_id = WMI_STA_PS_PARAM_PSPOLL_COUNT;\n"
        "\t\tparam_value = WMI_STA_PS_PSPOLL_COUNT_NO_MAX;\n"
        "\t\tret = ath12k_wmi_set_sta_ps_param(ar, arvif->vdev_id,\n"
        "\t\t\t\t\t\t  param_id, param_value);\n"
        "\t\tif (ret) {\n"
        '\t\t\tath12k_warn(ar->ab, "failed to set vdev %d pspoll count: %d\\n",\n'
        "\t\t\t\t    arvif->vdev_id, ret);\n"
        "\t\t\tgoto err_peer_del;\n"
        "\t\t}\n\n"
        "\t\tret = ath12k_wmi_pdev_set_ps_mode(ar, arvif->vdev_id, false);\n"
        "\t\tif (ret) {\n"
        '\t\t\tath12k_warn(ar->ab, "failed to disable vdev %d ps mode: %d\\n",\n'
        "\t\t\t\t    arvif->vdev_id, ret);\n"
        "\t\t\tgoto err_peer_del;\n"
        "\t\t}\n"
    )
    new_sta_ps = (
        "\tcase WMI_VDEV_TYPE_STA:\n"
        "\t\t/* Peach: skip WMI_STA_PS_PARAM burst + set_ps_mode right after vdev create */\n"
    )
    s = sub_once(s, old_sta_ps, new_sta_ps, "mac.c skip sta ps")
    p.write_text(s, newline="\n")

    # 7. mhi-src/pm.c: flush_work -> cancel_work_sync + run handler; log after MHICTRL SYS_ERR write
    p = out / "mhi-src/pm.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "\t/* Wait for shutdown to complete */\n\tflush_work(&mhi_cntrl->st_worker);\n",
        "\t/* Wait for shutdown to complete (flush_work cancels on this port) */\n"
        "\tif (cancel_work_sync(&mhi_cntrl->st_worker))\n\t\tmhi_cntrl->st_worker.func(&mhi_cntrl->st_worker);\n",
        "mhi pm.c flush_work",
    )
    s = sub_once(
        s,
        "\tdev_dbg(dev, \"Triggering SYS_ERR to force RDDM state\\n\");\n"
        "\tmhi_set_mhi_state(mhi_cntrl, MHI_STATE_SYS_ERR);\n",
        "\tdev_dbg(dev, \"Triggering SYS_ERR to force RDDM state\\n\");\n"
        "\tmhi_set_mhi_state(mhi_cntrl, MHI_STATE_SYS_ERR);\n"
        "\tdev_dbg(dev, \"SYS_ERR written to MHICTRL\\n\");\n",
        "mhi pm.c sys_err written log",
    )
    p.write_text(s, newline="\n")

    # 8. qmi.h + qmi.c: OL CPR TLV 0x22 in target capabilities + FW_READY breadcrumb
    p = out / "ath12k-src/qmi.h"
    s = deref_read(p)
    s = sub_once(
        s,
        "struct qmi_wlanfw_cap_resp_msg_v01 {\n",
        "struct nw_pmu_param {\n\tu8 pin_name[32];\n\tu32 wake_volt_valid;\n\tu32 wake_volt;\n"
        "\tu32 sleep_volt_valid;\n\tu32 sleep_volt;\n};\n\n"
        "struct nw_pmu_cfg {\n\tu32 pmu_param_len;\n\tstruct nw_pmu_param pmu_param[16];\n};\n\n"
        "struct qmi_wlanfw_cap_resp_msg_v01 {\n",
        "qmi.h cap_resp struct decl",
    )
    s = sub_once(
        s,
        "\tu8 dev_mem_info_valid;\n\tstruct qmi_wlanfw_dev_mem_info_s_v01 dev_mem[ATH12K_QMI_WLFW_MAX_DEV_MEM_NUM_V01];\n};",
        "\tu8 dev_mem_info_valid;\n\tstruct qmi_wlanfw_dev_mem_info_s_v01 dev_mem[ATH12K_QMI_WLFW_MAX_DEV_MEM_NUM_V01];\n"
        "\tu8 ol_cpr_cfg_valid;\n\tstruct nw_pmu_cfg ol_cpr_cfg;\n};",
        "qmi.h ol_cpr_cfg fields",
    )
    p.write_text(s, newline="\n")

    p = out / "ath12k-src/qmi.c"
    s = deref_read(p)
    ol_eis = (
        "static const struct qmi_elem_info nw_pmu_param_ei[] = {\n"
        "\t{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 32, .elem_size = sizeof(u8), .array_type = STATIC_ARRAY,\n"
        "\t  .tlv_type = 0, .offset = offsetof(struct nw_pmu_param, pin_name) },\n"
        "\t{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), .array_type = NO_ARRAY,\n"
        "\t  .tlv_type = 0, .offset = offsetof(struct nw_pmu_param, wake_volt_valid) },\n"
        "\t{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), .array_type = NO_ARRAY,\n"
        "\t  .tlv_type = 0, .offset = offsetof(struct nw_pmu_param, wake_volt) },\n"
        "\t{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), .array_type = NO_ARRAY,\n"
        "\t  .tlv_type = 0, .offset = offsetof(struct nw_pmu_param, sleep_volt_valid) },\n"
        "\t{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), .array_type = NO_ARRAY,\n"
        "\t  .tlv_type = 0, .offset = offsetof(struct nw_pmu_param, sleep_volt) },\n"
        "\t{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },\n"
        "};\n\n"
        "static const struct qmi_elem_info nw_pmu_cfg_ei[] = {\n"
        "\t{ .data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,\n"
        "\t  .tlv_type = 0, .offset = offsetof(struct nw_pmu_cfg, pmu_param_len) },\n"
        "\t{ .data_type = QMI_STRUCT, .elem_len = 16, .elem_size = sizeof(struct nw_pmu_param),\n"
        "\t  .array_type = VAR_LEN_ARRAY, .tlv_type = 0, .offset = offsetof(struct nw_pmu_cfg, pmu_param),\n"
        "\t  .ei_array = nw_pmu_param_ei },\n"
        "\t{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },\n"
        "};\n\n"
    )
    s = sub_once(
        s,
        "static const struct qmi_elem_info qmi_wlanfw_cap_resp_msg_v01_ei[] = {\n",
        ol_eis + "static const struct qmi_elem_info qmi_wlanfw_cap_resp_msg_v01_ei[] = {\n",
        "qmi.c ol_eis",
    )
    s = sub_once(
        s,
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_cap_resp_msg_v01, dev_mem),\n"
        "\t\t.ei_array\t= qmi_wlanfw_dev_mem_info_s_v01_ei,\n\t},\n",
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_cap_resp_msg_v01, dev_mem),\n"
        "\t\t.ei_array\t= qmi_wlanfw_dev_mem_info_s_v01_ei,\n\t},\n"
        "\t{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,\n"
        "\t  .tlv_type = 0x22, .offset = offsetof(struct qmi_wlanfw_cap_resp_msg_v01, ol_cpr_cfg_valid) },\n"
        "\t{ .data_type = QMI_STRUCT, .elem_len = 1, .elem_size = sizeof(struct nw_pmu_cfg), .array_type = NO_ARRAY,\n"
        "\t  .tlv_type = 0x22, .offset = offsetof(struct qmi_wlanfw_cap_resp_msg_v01, ol_cpr_cfg),\n"
        "\t  .ei_array = nw_pmu_cfg_ei },\n",
        "qmi.c cap_resp_ei tlv 0x22",
    )
    s = sub_once(
        s,
        "\tif (resp.dev_mem_info_valid) {\n\t\tfor (i = 0; i < ATH12K_QMI_WLFW_MAX_DEV_MEM_NUM_V01; i++) {\n",
        "\tif (!resp.ol_cpr_cfg_valid)\n"
        '\t\tath12k_info(ab, "ol cpr: none in the capabilities\\n");\n'
        "\tfor (i = 0; resp.ol_cpr_cfg_valid && i < (int)resp.ol_cpr_cfg.pmu_param_len && i < 16; i++) {\n"
        "\t\tstruct nw_pmu_param *pp = &resp.ol_cpr_cfg.pmu_param[i];\n"
        '\t\tath12k_info(ab, "ol cpr: %.32s wake %u sleep %u\\n", pp->pin_name,\n'
        "\t\t\t    pp->wake_volt_valid ? pp->wake_volt : 0,\n"
        "\t\t\t    pp->sleep_volt_valid ? pp->sleep_volt : 0);\n"
        "\t}\n\n"
        "\tif (resp.dev_mem_info_valid) {\n\t\tfor (i = 0; i < ATH12K_QMI_WLFW_MAX_DEV_MEM_NUM_V01; i++) {\n",
        "qmi.c log ol cpr",
    )
    s = sub_once(
        s,
        "\t\tcase ATH12K_QMI_EVENT_FW_READY:\n",
        "\t\tcase ATH12K_QMI_EVENT_FW_READY:\n"
        '\t\t\tath12k_info(ab, "qmi: FW_READY\\n");\n',
        "qmi.c fw_ready log",
    )
    p.write_text(s, newline="\n")

    # Match the stock xuanyuan cold-boot calibration flow using volatile target memory.
    p = out / "ath12k-src/qmi.h"
    s = deref_read(p)
    s = sub_once(
        s, "#include <linux/mutex.h>\n",
        "#include <linux/completion.h>\n#include <linux/mutex.h>\n",
        "qmi.h calibration completion header",
    )
    s = sub_once(
        s, "\tu8 cal_done;\n\n\t/* protected with",
        "\tu8 cal_done;\n"
        "\tbool peach_cbc_started;\n"
        "\tstruct completion peach_cbc_done;\n\n\t/* protected with",
        "qmi.h per-device calibration state",
    )
    p.write_text(s, newline="\n")

    p = out / "ath12k-src/qmi.c"
    s = deref_read(p)
    s = sub_once(
        s, '#include "debug.h"\n',
        '#include "debug.h"\n#include "hif.h"\n#include "pci.h"\n',
        "qmi.c calibration restart declarations",
    )
    cbc_code = r"""
#define PEACH_WLFW_CAL_REPORT_REQ 0x0026
#define PEACH_WLFW_CAL_REPORT_MAX_LEN 43
#define PEACH_WLFW_CAL_DONE_IND 0x003e
#define PEACH_WLFW_MODE_CALIBRATION 7
#define PEACH_CAL_TIMEOUT_MS 15000

struct peach_cal_report {
	u32 metadata_len;
	u32 metadata[5];
	u8 file_size_valid;
	u64 file_size;
};

static const struct qmi_elem_info peach_cal_report_ei[] = {
	{ .data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = sizeof(u8),
	  .array_type = NO_ARRAY, .tlv_type = 0x01,
	  .offset = offsetof(struct peach_cal_report, metadata_len) },
	{ .data_type = QMI_SIGNED_4_BYTE_ENUM, .elem_len = 5, .elem_size = sizeof(u32),
	  .array_type = VAR_LEN_ARRAY, .tlv_type = 0x01,
	  .offset = offsetof(struct peach_cal_report, metadata) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8),
	  .array_type = NO_ARRAY, .tlv_type = 0x12,
	  .offset = offsetof(struct peach_cal_report, file_size_valid) },
	{ .data_type = QMI_UNSIGNED_8_BYTE, .elem_len = 1, .elem_size = sizeof(u64),
	  .array_type = NO_ARRAY, .tlv_type = 0x12,
	  .offset = offsetof(struct peach_cal_report, file_size) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

static const struct qmi_elem_info peach_cal_done_ei[] = {
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

static void peach_cal_done_cb(struct qmi_handle *handle, struct sockaddr_qrtr *sq,
			     struct qmi_txn *txn, const void *decoded)
{
	struct ath12k_qmi *qmi = container_of(handle, struct ath12k_qmi, handle);

	if (qmi->peach_cbc_started)
		complete(&qmi->peach_cbc_done);
}

static int peach_cal_report_send(struct ath12k_base *ab)
{
	struct peach_cal_report req = { .file_size_valid = 1 };
	struct qmi_wlanfw_wlan_mode_resp_msg_v01 resp = {};
	struct qmi_handle *handle = &ab->qmi.handle;
	struct qmi_txn txn;
	int ret;

	/* The response carries the standard QMI result TLV. */
	ret = qmi_txn_init(handle, &txn, qmi_wlanfw_wlan_mode_resp_msg_v01_ei, &resp);
	if (ret < 0)
		return ret;
	ret = qmi_send_request(handle, NULL, &txn, PEACH_WLFW_CAL_REPORT_REQ,
			       PEACH_WLFW_CAL_REPORT_MAX_LEN, peach_cal_report_ei, &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		return ret;
	}
	ret = qmi_txn_wait(&txn, msecs_to_jiffies(ATH12K_QMI_WLANFW_TIMEOUT_MS));
	if (ret < 0)
		return ret;
	return resp.resp.result == QMI_RESULT_SUCCESS_V01 ? 0 : -EINVAL;
}

static bool peach_qmi_start_cbc(struct ath12k_base *ab)
{
	struct ath12k_qmi *qmi = &ab->qmi;
	unsigned long completed;
	u64 start;
	int ret;

	if (ab->hif.bus != ATH12K_BUS_PCI ||
	    ath12k_pci_priv(ab)->dev_id != PEACH_DEVICE_ID ||
	    qmi->peach_cbc_started || qmi->cal_done)
		return false;

	if (1) {
		ath12k_info(ab, "qmi: Peach CBC skipped (PianoWifi direct-normal parity)\n");
		return false;
	}

	init_completion(&qmi->peach_cbc_done);
	qmi->peach_cbc_started = true;
	ret = peach_cal_report_send(ab);
	ath12k_info(ab, "qmi: Peach CBC report rc=%d\n", ret);

	ret = ath12k_qmi_wlanfw_mode_send(ab, PEACH_WLFW_MODE_CALIBRATION);
	if (ret < 0) {
		ath12k_warn(ab, "qmi: Peach CBC mode rejected: %d\n", ret);
		return false;
	}
	start = lx_now_ms();
	ath12k_info(ab, "qmi: Peach CBC started\n");
	completed = wait_for_completion_timeout(&qmi->peach_cbc_done,
			msecs_to_jiffies(PEACH_CAL_TIMEOUT_MS));
	qmi->cal_done = !!completed;
	ath12k_info(ab, "qmi: Peach CBC done=%u elapsed=%llu ms\n",
		    qmi->cal_done, lx_now_ms() - start);

	ret = ath12k_qmi_wlanfw_mode_send(ab, ATH12K_FIRMWARE_MODE_OFF);
	ath12k_info(ab, "qmi: Peach CBC mode OFF rc=%d\n", ret);

	/* Keep the device's CALDB DMA segment across the transport restart. */
	set_bit(ATH12K_PCI_FLAG_INIT_DONE, &ath12k_pci_priv(ab)->flags);
	ath12k_info(ab, "qmi: Peach CBC restarting MHI transport\n");
	ath12k_hif_power_down(ab, false);
	msleep(100);
	ret = ath12k_hif_power_up(ab);
	ath12k_info(ab, "qmi: Peach CBC power up rc=%d\n", ret);
	if (ret)
		set_bit(ATH12K_FLAG_QMI_FAIL, &ab->dev_flags);
	return true;
}

"""
    cbc_handlers = "static const struct qmi_msg_handler ath12k_qmi_msg_handlers[] = {\n"
    s = sub_once(
        s, cbc_handlers,
        cbc_code + cbc_handlers +
        "\t{\n\t\t.type = QMI_INDICATION,\n\t\t.msg_id = PEACH_WLFW_CAL_DONE_IND,\n"
        "\t\t.ei = peach_cal_done_ei,\n\t\t.decoded_size = 1,\n\t\t.fn = peach_cal_done_cb,\n\t},\n",
        "qmi.c Peach calibration and indication",
    )
    fw_ready = "\t\t\tret = ath12k_core_qmi_firmware_ready(ab);\n"
    s = sub_once(
        s, fw_ready,
        "\t\t\tif (peach_qmi_start_cbc(ab))\n\t\t\t\tbreak;\n" + fw_ready,
        "qmi.c calibrate once before mission firmware",
    )
    target_chunk_done = "this_chunk_done:\n\treturn 0;\n"
    s = sub_once(
        s, target_chunk_done,
        "this_chunk_done:\n"
        "\tif (chunk->type == CALDB_MEM_REGION_TYPE)\n"
        '\t\tath12k_info(ab, "qmi: CALDB bytes=%u bus=%llx cal_done=%u\\n",\n'
        "\t\t\t    chunk->size, (unsigned long long)chunk->paddr, ab->qmi.cal_done);\n"
        "\treturn 0;\n",
        "qmi.c verify CALDB lifetime",
    )
    p.write_text(s, newline="\n")

    # 9. htc.c: cap total_transmit_credits to 1 (Android gWmiCreditCount=1)
    p = out / "ath12k-src/htc.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "\thtc->total_transmit_credits = credit_count;\n\thtc->target_credit_size = credit_size;\n",
        "\thtc->total_transmit_credits = credit_count;\n\thtc->target_credit_size = credit_size;\n"
        '\tath12k_info(ab, "htc: target credits=%u size=%u (cap=1)\\n", credit_count, credit_size);\n'
        "\tif (htc->total_transmit_credits > 1)\n\t\thtc->total_transmit_credits = 1;\n",
        "htc.c credit cap 1",
    )
    p.write_text(s, newline="\n")

    p = out / "ath12k-src/core.h"
    s = deref_read(p)
    scan_irq_flag = "\tATH12K_FLAG_EXT_IRQ_ENABLED,\n"
    s = sub_once(
        s, scan_irq_flag,
        scan_irq_flag + "\tATH12K_FLAG_PEACH_SCAN_RX_CONFIGURED,\n",
        "core.h Peach scan RX configuration state",
    )
    p.write_text(s, newline="\n")

    # 10. core.c + wmi.c + mac.c: skip WMI_PDEV_SET_HW_MODE(DBS) (Peach cld3 sends none) + breadcrumbs
    p = out / "ath12k-src/core.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "\t\tret = ath12k_wmi_set_hw_mode(ab, WMI_HOST_HW_MODE_DBS);\n",
        "\t\tret = 0;\n"
        '\t\tath12k_info(ab, "core: skip set_hw_mode DBS (peach cld3)\\n");\n',
        "core.c skip hw_mode DBS",
    )
    p.write_text(s, newline="\n")

    p = out / "ath12k-src/wmi.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "\tid = le32_get_bits(cmd_hdr->cmd_id, WMI_CMD_HDR_CMD_ID);\n",
        "\tid = le32_get_bits(cmd_hdr->cmd_id, WMI_CMD_HDR_CMD_ID);\n"
        "\t{ static int nw_wmi_rx_n; if (nw_wmi_rx_n < 32)\n"
        '\t\tath12k_info(ab, "wmi: rx #%d id=0x%x len=%u\\n", ++nw_wmi_rx_n, id, skb->len); }\n',
        "wmi.c log first 32 rx",
    )
    scan_event = (
        "\tif (ath12k_pull_scan_ev(ab, skb, &scan_ev) != 0) {\n"
        '\t\tath12k_warn(ab, "failed to extract scan event");\n'
        "\t\treturn;\n\t}\n"
    )
    s = sub_once(
        s, scan_event,
        scan_event +
        '\tath12k_info(ab, "wmi: scan event type=%u reason=%u freq=%u vdev=%u\\n",\n'
        "\t\t    le32_to_cpu(scan_ev.event_type), le32_to_cpu(scan_ev.reason),\n"
        "\t\t    le32_to_cpu(scan_ev.channel_freq), le32_to_cpu(scan_ev.vdev_id));\n",
        "wmi.c log scan event fields",
    )
    s = sub_once(
        s,
        "\thdr = (struct ieee80211_hdr *)skb->data;\n\tfc = le16_to_cpu(hdr->frame_control);\n",
        "\thdr = (struct ieee80211_hdr *)skb->data;\n\tfc = le16_to_cpu(hdr->frame_control);\n"
        "\tif (ieee80211_is_beacon(hdr->frame_control) || ieee80211_is_probe_resp(hdr->frame_control)) {\n"
        "\t\tstatic unsigned nw_scan_mgmt_logs[NUM_NL80211_BANDS];\n"
        "\t\tif (nw_scan_mgmt_logs[status->band] < 4) {\n"
        "\t\t\t++nw_scan_mgmt_logs[status->band];\n"
        '\t\t\tath12k_info(ab, "wmi: scan management frame freq=%d rssi=%d pdev=%u subtype=%x\\n",\n'
        "\t\t\t\t    status->freq, status->signal, rx_ev.pdev_id, fc & IEEE80211_FCTL_STYPE);\n"
        "\t\t}\n"
        "\t}\n",
        "wmi.c trace actual scan management frames",
    )
    chan_info_end = "\tif (le32_to_cpu(ch_info_ev.cmd_flags) == WMI_CHAN_INFO_END_RESP) {\n"
    s = sub_once(
        s, chan_info_end,
        '\tath12k_info(ab, "wmi: chan stats freq=%u flags=%u err=%u noise=%d rx_frames=%u tx_frames=%u busy=%u cycles=%u\\n",\n'
        "\t\t    le32_to_cpu(ch_info_ev.freq), le32_to_cpu(ch_info_ev.cmd_flags),\n"
        "\t\t    le32_to_cpu(ch_info_ev.err_code), (s32)le32_to_cpu(ch_info_ev.noise_floor),\n"
        "\t\t    le32_to_cpu(ch_info_ev.rx_frame_count), le32_to_cpu(ch_info_ev.tx_frame_cnt),\n"
        "\t\t    le32_to_cpu(ch_info_ev.rx_clear_count), le32_to_cpu(ch_info_ev.cycle_count));\n" +
        chan_info_end,
        "wmi.c log channel reception statistics",
    )
    diag_event = (
        "static void\n"
        "ath12k_wmi_diag_event(struct ath12k_base *ab, struct sk_buff *skb)\n"
        "{\n\ttrace_ath12k_wmi_diag(ab, skb->data, skb->len);\n}\n"
    )
    diag_capture = """/* The probe drains these firmware diagnostic events from the same worker
 * that dispatches WMI. Keep the initial boot and scan logs without printing
 * from the WMI receive path.
 */
static struct {
	u16 length;
	u8 data[2048];
} nw_diag_packets[16];
static unsigned nw_diag_count;

size_t nw_wifi_diag_read(unsigned packet, size_t offset, u8 *out, size_t capacity)
{
	if (packet >= nw_diag_count || offset >= nw_diag_packets[packet].length)
		return 0;
	size_t count = min_t(size_t, capacity,
			     nw_diag_packets[packet].length - offset);
	memcpy(out, nw_diag_packets[packet].data + offset, count);
	return count;
}

static void
ath12k_wmi_diag_event(struct ath12k_base *ab, struct sk_buff *skb)
{
	trace_ath12k_wmi_diag(ab, skb->data, skb->len);
	if (nw_diag_count >= ARRAY_SIZE(nw_diag_packets) ||
	    !skb->len || skb->len > sizeof(nw_diag_packets[0].data))
		return;
	memcpy(nw_diag_packets[nw_diag_count].data, skb->data, skb->len);
	nw_diag_packets[nw_diag_count].length = skb->len;
	nw_diag_count++;
}
"""
    s = sub_once(s, diag_event, diag_capture, "wmi.c capture early firmware diagnostics")
    p.write_text(s, newline="\n")

    p = out / "ath12k-src/mac.c"
    s = deref_read(p)
    s = sub_once(
        s, '#include "hif.h"\n',
        '#include "hif.h"\n#include "pci.h"\n',
        "mac.c Peach scan RX board identity",
    )
    scan_function = "static int ath12k_mac_initiate_hw_scan(struct ieee80211_hw *hw,\n"
    scan_rx_setup = r"""/* A passive scan uses the common refill ring and the MAC0 receive buffer.
 * Leave data filters, error/monitor rings and external IRQs for station setup.
 */
static void peach_scan_configure_rx(struct ath12k *ar)
{
	struct ath12k_base *ab = ar->ab;
	struct ath12k_dp *dp;
	int ret;

	if (ab->hif.bus != ATH12K_BUS_PCI ||
	    ath12k_pci_priv(ab)->dev_id != PEACH_DEVICE_ID ||
	    test_bit(ATH12K_FLAG_EXT_IRQ_ENABLED, &ab->dev_flags) ||
	    test_bit(ATH12K_FLAG_PEACH_SCAN_RX_CONFIGURED, &ab->dev_flags))
		return;

	/* Firmware completes VDEV_CREATE asynchronously. Space the HTC WMI
	 * and HTT submissions before the first scan request.
	 */
	msleep(60);
	dp = ath12k_ab_to_dp(ab);
	ret = ath12k_dp_tx_htt_srng_setup(ab,
			dp->rx_refill_buf_ring.refill_buf_ring.ring_id, 0, HAL_RXDMA_BUF);
	ath12k_info(ab, "mac: scan HTT common refill rc=%d\n", ret);
	if (ret)
		return;
	msleep(60);

	ret = ath12k_dp_tx_htt_srng_setup(ab, dp->rx_mac_buf_ring[0].ring_id,
					0, HAL_RXDMA_BUF);
	ath12k_info(ab, "mac: scan HTT MAC0 RX buffer rc=%d\n", ret);
	if (!ret)
		set_bit(ATH12K_FLAG_PEACH_SCAN_RX_CONFIGURED, &ab->dev_flags);
	msleep(60);
}

"""
    s = sub_once(s, scan_function, scan_rx_setup + scan_function,
                 "mac.c configure the Peach passive scan RX buffers")
    scan_vdev_done = (
        "\t\t\tath12k_mac_unassign_link_vif(arvif);\n"
        "\t\t\treturn ret;\n\t\t}\n\t}\n\n"
        "\tspin_lock_bh(&ar->data_lock);\n\tswitch (ar->scan.state) {\n"
    )
    s = sub_once(
        s, scan_vdev_done,
        scan_vdev_done.replace(
            "\tspin_lock_bh(&ar->data_lock);\n",
            "\tif (!req->n_ssids)\n\t\tpeach_scan_configure_rx(ar);\n\n"
            "\tspin_lock_bh(&ar->data_lock);\n",
        ),
        "mac.c set up scan RX after lazy vdev creation",
    )
    passive_scan = "\t} else {\n\t\targ->scan_f_passive = 1;\n\t}\n\n\tif (n_channels) {\n"
    s = sub_once(
        s, passive_scan,
        "\t} else {\n"
        "\t\targ->scan_f_passive = 1;\n"
        "\t\targ->scan_f_promisc_mode = 1;\n"
        "\t\targ->dwell_time_passive = 300;\n"
        "\t}\n\n\tif (n_channels) {\n",
        "mac.c listen for beacons on passive scans",
    )
    s = sub_once(
        s,
        "\tlockdep_assert_wiphy(ath12k_ar_to_hw(ar)->wiphy);\n\n\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_PMF_QOS,\n\t\t\t\t\t1, pdev->pdev_id);\n",
        "\tlockdep_assert_wiphy(ath12k_ar_to_hw(ar)->wiphy);\n\n"
        '\tath12k_info(ab, "mac: start enter pdev=%u\\n", pdev->pdev_id);\n\n'
        "\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_PMF_QOS,\n\t\t\t\t\t1, pdev->pdev_id);\n"
        '\tath12k_info(ab, "mac: start step=pmf_qos rc=%d\\n", ret);\n',
        "mac.c start enter + pmf_qos",
    )
    s = sub_once(
        s,
        "\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_DYNAMIC_BW, 1,\n\t\t\t\t\tpdev->pdev_id);\n",
        "\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_DYNAMIC_BW, 1,\n\t\t\t\t\tpdev->pdev_id);\n"
        '\tath12k_info(ab, "mac: start step=dyn_bw rc=%d\\n", ret);\n',
        "mac.c start dyn_bw",
    )
    s = sub_once(
        s,
        "\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_ARP_AC_OVERRIDE,\n\t\t\t\t\t0, pdev->pdev_id);\n"
        "\tif (ret) {\n"
        '\t\tath12k_err(ab, "failed to set ac override for ARP: %d\\n",\n'
        "\t\t\t   ret);\n"
        "\t\tgoto err;\n"
        "\t}\n",
        "\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_ARP_AC_OVERRIDE,\n\t\t\t\t\t0, pdev->pdev_id);\n"
        '\tath12k_info(ab, "mac: start step=arp_ac rc=%d\\n", ret);\n'
        "\tif (ret) {\n"
        '\t\tath12k_err(ab, "failed to set ac override for ARP: %d\\n",\n'
        "\t\t\t   ret);\n"
        "\t\tgoto err;\n"
        "\t}\n",
        "mac.c start arp_ac",
    )
    s = sub_once(
        s,
        "\tret = ath12k_reg_update_chan_list(ar, false);\n",
        "\tret = ath12k_reg_update_chan_list(ar, false);\n"
        '\tath12k_info(ab, "mac: start step=chan_list rc=%d\\n", ret);\n',
        "mac.c start chan_list",
    )
    s = sub_once(
        s,
        "\trcu_assign_pointer(ab->pdevs_active[ar->pdev_idx],\n\t\t\t   &ab->pdevs[ar->pdev_idx]);\n\n\treturn 0;\n",
        "\trcu_assign_pointer(ab->pdevs_active[ar->pdev_idx],\n\t\t\t   &ab->pdevs[ar->pdev_idx]);\n\n"
        "\t{\n"
        "\t\tint r_ilp = ath12k_wmi_pdev_set_param(ar, 0x00c6u, 0u, ar->pdev->pdev_id);\n"
        "\t\tint r_ips = ath12k_wmi_pdev_set_param(ar, 0x002cu, 0u, ar->pdev->pdev_id);\n"
        "\t\tint r_pcie = ath12k_wmi_pdev_set_param(ar, 0x00e1u, 1u, ar->pdev->pdev_id);\n"
        '\t\tath12k_info(ab, "mac: Peach ilp_off pdev=%u ilp=%d ips=%d pcie=%d\\n",\n'
        "\t\t\t    ar->pdev->pdev_id, r_ilp, r_ips, r_pcie);\n"
        "\t}\n"
        '\tath12k_info(ab, "mac: start ok\\n");\n\treturn 0;\n',
        "mac.c start ok",
    )
    s = sub_once(
        s,
        '\tath12k_dbg(ab, ATH12K_DBG_MAC, "vdev %pM created, vdev_id %d\\n",\n\t\t   vif->addr, arvif->vdev_id);\n',
        '\tath12k_dbg(ab, ATH12K_DBG_MAC, "vdev %pM created, vdev_id %d\\n",\n\t\t   vif->addr, arvif->vdev_id);\n'
        '\tath12k_info(ab, "mac: vdev_create id=%d rc=0\\n", arvif->vdev_id);\n',
        "mac.c vdev_create log",
    )
    s = sub_once(
        s,
        "\t\tif (n_chans) {\n\t\t\tret = ath12k_mac_initiate_hw_scan(hw, vif, hw_req, n_chans,\n",
        "\t\tif (n_chans) {\n"
        '\t\t\tath12k_info(ar->ab, "mac: hw_scan n_chan=%u\\n", n_chans);\n'
        "\t\t\tret = ath12k_mac_initiate_hw_scan(hw, vif, hw_req, n_chans,\n",
        "mac.c hw_scan log",
    )
    s = sub_once(
        s,
        '\tath12k_info(ab, "mac: start enter pdev=%u\\n", pdev->pdev_id);\n\n'
        "\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_PMF_QOS,\n\t\t\t\t\t1, pdev->pdev_id);\n"
        '\tath12k_info(ab, "mac: start step=pmf_qos rc=%d\\n", ret);\n',
        '\tath12k_info(ab, "mac: start enter pdev=%u\\n", pdev->pdev_id);\n'
        '\t{\n'
        '\t\tstruct ath12k_ce_pipe *p3 = &ab->ce.ce_pipe[3];\n'
        '\t\tstruct hal_srng *s3 = p3->src_ring ? &ab->hal.srng_list[p3->src_ring->hal_ring_id] : NULL;\n'
        '\t\tu32 tp3 = 0xffffffffu, hp_rb = 0xffffffffu, hp_off = 0xffffffffu;\n'
        '\t\tu32 treg = 0xffffffffu, hw_hp = 0xffffffffu, hw_tp = 0xffffffffu;\n'
        '\t\tu32 d0[4] = {0}, d1[4] = {0};\n'
        '\t\tif (s3 && s3->u.src_ring.tp_addr) {\n'
        '\t\t\t__asm__ volatile("dc civac, %0\\n\\tdsb sy" :: "r"(s3->u.src_ring.tp_addr) : "memory");\n'
        '\t\t\ttp3 = *(volatile u32 *)s3->u.src_ring.tp_addr;\n'
        '\t\t}\n'
        '\t\tif (s3 && s3->u.src_ring.hp_addr && ab->mem) {\n'
        '\t\t\thp_off = (u32)((unsigned long)s3->u.src_ring.hp_addr - (unsigned long)ab->mem);\n'
        '\t\t\thp_rb = ath12k_hif_read32(ab, hp_off);\n'
        '\t\t\tif (hp_off >= 0x8fcu && ((hp_off - 0x8fcu) / 4u) < HAL_SHADOW_NUM_REGS_MAX) {\n'
        '\t\t\t\ttreg = ab->hal.shadow_reg_addr[(hp_off - 0x8fcu) / 4u];\n'
        '\t\t\t\thw_hp = ath12k_hif_read32(ab, treg);\n'
        '\t\t\t\thw_tp = ath12k_hif_read32(ab, treg + 4u);\n'
        '\t\t\t} else {\n'
        '\t\t\t\ttreg = hp_off;\n'
        '\t\t\t\thw_hp = hp_rb;\n'
        '\t\t\t\thw_tp = ath12k_hif_read32(ab, hp_off + 4u);\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t\tif (s3 && s3->ring_base_vaddr) {\n'
        '\t\t\tu32 *r3 = s3->ring_base_vaddr;\n'
        '\t\t\tfor (int k = 0; k < 4; ++k) { d0[k] = r3[k]; d1[k] = r3[4 + k]; }\n'
        '\t\t}\n'
        '\t\tath12k_info(ab, "mac: pre_pmf mhi=%08x/%08x ce3=%x hp=%u tp=%u rb=%u treg=%x hw=%u/%u d0=%08x/%08x/%08x/%08x d1=%08x/%08x/%08x/%08x\\n",\n'
        '\t\t\t    ab->mem ? readl(ab->mem + 0x48) : 0xffffffffu,\n'
        '\t\t\t    ab->mem ? readl(ab->mem + 0x38) : 0xffffffffu,\n'
        '\t\t\t    hp_off, s3 ? s3->u.src_ring.hp : 0xffffffffu, tp3, hp_rb, treg, hw_hp, hw_tp,\n'
        '\t\t\t    d0[0], d0[1], d0[2], d0[3], d1[0], d1[1], d1[2], d1[3]);\n'
        '\t}\n\n'
        "\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_PMF_QOS,\n\t\t\t\t\t1, pdev->pdev_id);\n"
        '\tath12k_info(ab, "mac: start step=pmf_qos rc=%d\\n", ret);\n'
        '\t{\n'
        '\t\tstruct ath12k_ce_pipe *p3 = &ab->ce.ce_pipe[3];\n'
        '\t\tstruct hal_srng *s3 = p3->src_ring ? &ab->hal.srng_list[p3->src_ring->hal_ring_id] : NULL;\n'
        '\t\tu32 tp3 = 0xffffffffu, hp_rb = 0xffffffffu, hp_off = 0xffffffffu;\n'
        '\t\tu32 treg = 0xffffffffu, hw_hp = 0xffffffffu, hw_tp = 0xffffffffu;\n'
        '\t\tu32 d0[4] = {0}, d1[4] = {0};\n'
        '\t\tif (s3 && s3->u.src_ring.tp_addr) {\n'
        '\t\t\t__asm__ volatile("dc civac, %0\\n\\tdsb sy" :: "r"(s3->u.src_ring.tp_addr) : "memory");\n'
        '\t\t\ttp3 = *(volatile u32 *)s3->u.src_ring.tp_addr;\n'
        '\t\t}\n'
        '\t\tif (s3 && s3->u.src_ring.hp_addr && ab->mem) {\n'
        '\t\t\thp_off = (u32)((unsigned long)s3->u.src_ring.hp_addr - (unsigned long)ab->mem);\n'
        '\t\t\thp_rb = ath12k_hif_read32(ab, hp_off);\n'
        '\t\t\tif (hp_off >= 0x8fcu && ((hp_off - 0x8fcu) / 4u) < HAL_SHADOW_NUM_REGS_MAX) {\n'
        '\t\t\t\ttreg = ab->hal.shadow_reg_addr[(hp_off - 0x8fcu) / 4u];\n'
        '\t\t\t\thw_hp = ath12k_hif_read32(ab, treg);\n'
        '\t\t\t\thw_tp = ath12k_hif_read32(ab, treg + 4u);\n'
        '\t\t\t} else {\n'
        '\t\t\t\ttreg = hp_off;\n'
        '\t\t\t\thw_hp = hp_rb;\n'
        '\t\t\t\thw_tp = ath12k_hif_read32(ab, hp_off + 4u);\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t\tif (s3 && s3->ring_base_vaddr) {\n'
        '\t\t\tu32 *r3 = s3->ring_base_vaddr;\n'
        '\t\t\tfor (int k = 0; k < 4; ++k) { d0[k] = r3[k]; d1[k] = r3[4 + k]; }\n'
        '\t\t}\n'
        '\t\tath12k_info(ab, "mac: post_pmf mhi=%08x/%08x ce3=%x hp=%u tp=%u rb=%u treg=%x hw=%u/%u d0=%08x/%08x/%08x/%08x d1=%08x/%08x/%08x/%08x\\n",\n'
        '\t\t\t    ab->mem ? readl(ab->mem + 0x48) : 0xffffffffu,\n'
        '\t\t\t    ab->mem ? readl(ab->mem + 0x38) : 0xffffffffu,\n'
        '\t\t\t    hp_off, s3 ? s3->u.src_ring.hp : 0xffffffffu, tp3, hp_rb, treg, hw_hp, hw_tp,\n'
        '\t\t\t    d0[0], d0[1], d0[2], d0[3], d1[0], d1[1], d1[2], d1[3]);\n'
        '\t}\n',
        "mac.c pre/post pmf_qos mhi/ce3 diag",
    )
    s = sub_once(
        s,
        "\tret = ath12k_wmi_send_scan_start_cmd(ar, arg);\n",
        "\tret = ath12k_wmi_send_scan_start_cmd(ar, arg);\n"
        '\tath12k_info(ar->ab, "mac: WMI_START_SCAN rc=%d\\n", ret);\n',
        "mac.c report scan command",
    )
    s = sub_once(
        s,
        "\t    ahvif->vdev_subtype == WMI_VDEV_SUBTYPE_NONE)\n"
        "\t\tath12k_mac_11d_scan_start(ar, arvif->vdev_id);\n",
        "\t    ahvif->vdev_subtype == WMI_VDEV_SUBTYPE_NONE) {\n"
        "\t\tif (ret)\n"
        "\t\t\tath12k_mac_11d_scan_start(ar, arvif->vdev_id);\n"
        "\t\telse\n"
        '\t\t\tath12k_info(ar->ab, "mac: defer separate 11d scan during foreground scan\\n");\n'
        "\t}\n",
        "mac.c serialize foreground and 11d scans",
    )
    s = sub_once(
        s,
        "\tret = ath12k_dp_peer_setup(ar, arvif->vdev_id, arsta->addr);\n",
        "\tif (!test_bit(ATH12K_FLAG_EXT_IRQ_ENABLED, &ab->dev_flags)) {\n"
        "\t\tret = ath12k_dp_rx_htt_setup(ab);\n"
        '\t\tath12k_info(ab, "mac: deferred dp_rx_htt_setup rc=%d\\n", ret);\n'
        "\t\tif (ret)\n"
        "\t\t\tgoto free_peer;\n"
        "\t\tath12k_hif_irq_enable(ab);\n"
        '\t\tath12k_info(ab, "mac: deferred hif_irq_enable done\\n");\n'
        "\t}\n\n"
        "\tret = ath12k_dp_peer_setup(ar, arvif->vdev_id, arsta->addr);\n",
        "mac.c enable datapath when adding a station peer",
    )
    p.write_text(s, newline="\n")

    # Keep the 5 GHz hardware range when the same radio also has 6 GHz.
    p = out / "ath12k-src/reg.c"
    s = deref_read(p)
    s = sub_once(
        s, "ar->pdev->cap.band[WMI_HOST_WLAN_2GHZ_CAP].phy_id",
        "ar->pdev->cap.band[NL80211_BAND_2GHZ].phy_id",
        "reg.c use the 2 GHz nl80211 band index",
    )
    s = sub_once(
        s, "ar->pdev->cap.band[WMI_HOST_WLAN_5GHZ_CAP].phy_id",
        "ar->pdev->cap.band[NL80211_BAND_5GHZ].phy_id",
        "reg.c use the 5 GHz nl80211 band index",
    )
    s = sub_once(
        s, "\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && !ar->supports_6ghz) {\n",
        "\tif ((supported_bands & WMI_HOST_WLAN_5GHZ_CAP) &&\n"
        "\t    ar->mac.sbands[NL80211_BAND_5GHZ].channels) {\n",
        "reg.c include 5 GHz on dual 5 and 6 GHz radios",
    )
    six_ghz_range = "\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && ar->supports_6ghz) {\n"
    s = sub_once(
        s, six_ghz_range,
        six_ghz_range +
        "\t\t/* WMI reports a common 5/6 GHz capability and PHY ID. */\n"
        "\t\tif (ab->hw_params->single_pdev_only) {\n"
        "\t\t\tphy_id = ar->pdev->cap.band[NL80211_BAND_5GHZ].phy_id;\n"
        "\t\t\treg_cap = &ab->hal_reg_cap[phy_id];\n"
        "\t\t}\n\n",
        "reg.c resolve the shared 5/6 GHz PHY for 6 GHz",
    )
    s = sub_once(
        s, "\tint num_channels = 0;\n",
        "\tint num_channels = 0;\n"
        "\tunsigned band_channels[NUM_NL80211_BANDS] = {};\n",
        "reg.c count outgoing scan channels per band",
    )
    s = sub_once(
        s, "\t\t\tnum_channels++;\n",
        "\t\t\tnum_channels++;\n\t\t\tband_channels[band]++;\n",
        "reg.c count accepted firmware channels",
    )
    s = sub_once(
        s, "\targ->nallchans = num_channels;\n",
        "\targ->nallchans = num_channels;\n"
        '\tath12k_info(ar->ab, "wmi: scan channel list pdev=%u range=%u-%u 2G=%u 5G=%u 6G=%u\\n",\n'
        "\t\t    ar->pdev->pdev_id, KHZ_TO_MHZ(ar->freq_range.start_freq),\n"
        "\t\t    KHZ_TO_MHZ(ar->freq_range.end_freq), band_channels[NL80211_BAND_2GHZ],\n"
        "\t\t    band_channels[NL80211_BAND_5GHZ], band_channels[NL80211_BAND_6GHZ]);\n",
        "reg.c log the actual firmware scan list",
    )
    s = sub_once(
        s, "\t\t\tch->mhz = channel->center_freq;\n",
        "\t\t\tch->mhz = channel->center_freq;\n"
        "\t\t\tif (ch->mhz == 5180 || ch->mhz == 5240 || ch->mhz == 5745)\n"
        '\t\t\t\tath12k_info(ar->ab, "wmi: scan list includes %u MHz flags=%x\\n",\n'
        "\t\t\t\t\t    ch->mhz, channel->flags);\n",
        "reg.c log diagnostic 5 GHz channels confirmed present",
    )
    p.write_text(s, newline="\n")

    # 11. dp.c: defer ath12k_dp_rx_htt_setup until station peer setup.
    p = out / "ath12k-src/dp.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "\tret = ath12k_dp_rx_htt_setup(ab);\n"
        "\tif (ret)\n"
        "\t\tgoto out;\n",
        '\tath12k_info(ab, "dp: deferring rx_htt_setup until station peer setup\\n");\n',
        "dp.c defer rx_htt_setup",
    )
    p.write_text(s, newline="\n")

    # 12. pci.c: keep PCIe ASPM disabled in ath12k_pci_start() and pin MHI awake for Peach
    p = out / "ath12k-src/pci.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "void ath12k_pci_stop(struct ath12k_base *ab)\n"
        "{\n"
        "\tstruct ath12k_pci *ab_pci = ath12k_pci_priv(ab);\n\n"
        "\tif (!test_bit(ATH12K_PCI_FLAG_INIT_DONE, &ab_pci->flags))\n"
        "\t\treturn;\n\n"
        "\tath12k_pci_ce_irq_disable_sync(ab);\n"
        "\tath12k_ce_cleanup_pipes(ab);\n"
        "}\n\n"
        "int ath12k_pci_start(struct ath12k_base *ab)\n"
        "{\n"
        "\tstruct ath12k_pci *ab_pci = ath12k_pci_priv(ab);\n\n"
        "\tset_bit(ATH12K_PCI_FLAG_INIT_DONE, &ab_pci->flags);\n\n"
        "\tif (test_bit(ATH12K_PCI_FLAG_MULTI_MSI_VECTORS, &ab_pci->flags))\n"
        "\t\tath12k_pci_aspm_restore(ab_pci);\n"
        "\telse\n"
        '\t\tath12k_info(ab, "leaving PCI ASPM disabled to avoid MHI M2 problems\\n");\n\n'
        "\tath12k_pci_ce_irqs_enable(ab);\n"
        "\tath12k_ce_rx_post_buf(ab);\n\n"
        "\treturn 0;\n"
        "}\n",
        "static bool peach_mhi_wake_pinned;\n\n"
        "static void peach_unpin_mhi_wake(struct ath12k_base *ab)\n"
        "{\n"
        "\tstruct ath12k_pci *ab_pci = ath12k_pci_priv(ab);\n\n"
        "\tif (peach_mhi_wake_pinned && ab_pci && ab_pci->pci_ops &&\n"
        "\t    ab_pci->pci_ops->release) {\n"
        "\t\tpeach_mhi_wake_pinned = false;\n"
        "\t\tab_pci->pci_ops->release(ab);\n"
        '\t\tath12k_info(ab, "Peach: unpinned MHI wake\\n");\n'
        "\t}\n"
        "}\n\n"
        "void ath12k_pci_stop(struct ath12k_base *ab)\n"
        "{\n"
        "\tstruct ath12k_pci *ab_pci = ath12k_pci_priv(ab);\n\n"
        "\tif (!test_bit(ATH12K_PCI_FLAG_INIT_DONE, &ab_pci->flags))\n"
        "\t\treturn;\n\n"
        "\tpeach_unpin_mhi_wake(ab);\n"
        "\tath12k_pci_ce_irq_disable_sync(ab);\n"
        "\tath12k_ce_cleanup_pipes(ab);\n"
        "}\n\n"
        "int ath12k_pci_start(struct ath12k_base *ab)\n"
        "{\n"
        "\tstruct ath12k_pci *ab_pci = ath12k_pci_priv(ab);\n\n"
        "\tset_bit(ATH12K_PCI_FLAG_INIT_DONE, &ab_pci->flags);\n\n"
        "\tif (ab_pci->dev_id == PEACH_DEVICE_ID && ab_pci->pci_ops &&\n"
        "\t    ab_pci->pci_ops->wakeup && !peach_mhi_wake_pinned) {\n"
        "\t\tint wake_rc = ab_pci->pci_ops->wakeup(ab);\n"
        "\t\tif (!wake_rc)\n"
        "\t\t\tpeach_mhi_wake_pinned = true;\n"
        '\t\tath12k_info(ab, "Peach: pinned MHI wake rc=%d\\n", wake_rc);\n'
        "\t}\n"
        "\tif (ab_pci->dev_id == PEACH_DEVICE_ID && ab->mem) {\n"
        "\t\tath12k_pci_force_wake(ab);\n"
        '\t\tath12k_info(ab, "Peach: asserted SOC wake reg=%08x\\n", ioread32(ab->mem + PCIE_SOC_WAKE_PCIE_LOCAL_REG));\n'
        "\t\t{\n"
        "\t\t\tu32 pwr = ath12k_pci_read32(ab, 0x01f8002cu);\n"
        "\t\t\tu32 warm = ath12k_pci_read32(ab, WLAON_WARM_SW_ENTRY);\n"
        "\t\t\tu32 rst_sh = ath12k_pci_read32(ab, 0x01f80608u);\n"
        "\t\t\tu32 qfprom = ath12k_pci_read32(ab, WLAON_QFPROM_PWR_CTRL_REG);\n"
        "\t\t\tu32 scr0 = ath12k_pci_read32(ab, 0x01e04040u);\n"
        "\t\t\tu32 wdb = (ab_pci->mhi_ctrl && ab_pci->mhi_ctrl->wake_db)\n"
        "\t\t\t\t? ioread32(ab_pci->mhi_ctrl->wake_db) : 0xffffffffu;\n"
        '\t\t\tath12k_info(ab, "wifi: Peach alive wlaon pwr=%08x warm=%08x rst_sh=%08x qf=%08x wdb=%08x scr0=%08x\\n",\n'
        "\t\t\t\t    pwr, warm, rst_sh, qfprom, wdb, scr0);\n"
        "\t\t\t{\n"
        "\t\t\t\tu32 gerr = ath12k_pci_read32(ab, 0x01b98014u);\n"
        "\t\t\t\tu32 gstat = ath12k_pci_read32(ab, 0x01b98018u);\n"
        "\t\t\t\tu32 gwd = ath12k_pci_read32(ab, 0x01b9802cu);\n"
        "\t\t\t\tu32 gidle = ath12k_pci_read32(ab, 0x01b980a8u);\n"
        "\t\t\t\tu32 gb0 = ath12k_pci_read32(ab, 0x01b980b0u);\n"
        "\t\t\t\tu32 gb1 = ath12k_pci_read32(ab, 0x01b980b4u);\n"
        "\t\t\t\tu32 gb2 = ath12k_pci_read32(ab, 0x01b980b8u);\n"
        '\t\t\t\tath12k_info(ab, "wifi: Peach gxi_boot err=%08x/%08x wdog=%08x idle=%08x b=%08x/%08x/%08x\\n",\n'
        "\t\t\t\t\t    gerr, gstat, gwd, gidle, gb0, gb1, gb2);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n\n"
        "\tif (test_bit(ATH12K_PCI_FLAG_MULTI_MSI_VECTORS, &ab_pci->flags))\n"
        '\t\tath12k_info(ab, "Peach: keeping PCI ASPM disabled\\n");\n'
        "\telse\n"
        '\t\tath12k_info(ab, "leaving PCI ASPM disabled to avoid MHI M2 problems\\n");\n\n'
        "\tath12k_pci_ce_irqs_enable(ab);\n"
        "\tath12k_ce_rx_post_buf(ab);\n\n"
        "\treturn 0;\n"
        "}\n",
        "pci.c disable aspm_restore and pin MHI wake",
    )
    s = sub_once(
        s,
        "\tath12k_pci_force_wake(ab_pci->ab);\n"
        "\tath12k_pci_msi_disable(ab_pci);\n"
        "\tath12k_mhi_stop(ab_pci, is_suspend);\n",
        "\tpeach_unpin_mhi_wake(ab);\n"
        "\tath12k_pci_force_wake(ab_pci->ab);\n"
        "\tath12k_pci_msi_disable(ab_pci);\n"
        "\tath12k_mhi_stop(ab_pci, is_suspend);\n",
        "pci.c unpin MHI wake on power_down",
    )
    p.write_text(s, newline="\n")

    # 13. hal.c: explicit ARM64 D-cache maintenance on DRAM SRNG rings and shadow pointers (never MMIO BAR)
    p = out / "ath12k-src/hal.c"
    s = deref_read(p)
    dc_helpers = (
        "static inline void nw_dc_cvac(const void *va, size_t len)\n"
        "{\n"
        "\tuintptr_t p, end;\n"
        "\tif (!va || !len) return;\n"
        "\tp = (uintptr_t)va & ~(uintptr_t)63;\n"
        "\tend = (uintptr_t)va + len;\n"
        "\tfor (; p < end; p += 64)\n"
        "\t\t__asm__ volatile(\"dc cvac, %0\" :: \"r\"(p) : \"memory\");\n"
        "\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "}\n\n"
        "static inline void nw_dc_civac(const void *va, size_t len)\n"
        "{\n"
        "\tuintptr_t p, end;\n"
        "\tif (!va || !len) return;\n"
        "\tp = (uintptr_t)va & ~(uintptr_t)63;\n"
        "\tend = (uintptr_t)va + len;\n"
        "\tfor (; p < end; p += 64)\n"
        "\t\t__asm__ volatile(\"dc civac, %0\" :: \"r\"(p) : \"memory\");\n"
        "\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "}\n\n"
    )
    s = sub_once(
        s,
        '#include "hif.h"\n\n',
        '#include "hif.h"\n\n' + dc_helpers,
        "hal.c nw_dc helpers",
    )
    s = sub_once(
        s,
        "\tif (srng->ring_dir == HAL_SRNG_DIR_SRC) {\n"
        "\t\tsrng->u.src_ring.cached_tp =\n"
        "\t\t\t*(volatile u32 *)srng->u.src_ring.tp_addr;\n"
        "\t} else {\n"
        "\t\thp = READ_ONCE(*srng->u.dst_ring.hp_addr);\n\n"
        "\t\tif (hp != srng->u.dst_ring.cached_hp) {\n"
        "\t\t\tsrng->u.dst_ring.cached_hp = hp;\n"
        "\t\t\t/* Make sure descriptor is read after the head\n"
        "\t\t\t * pointer.\n"
        "\t\t\t */\n"
        "\t\t\tdma_rmb();\n"
        "\t\t}\n"
        "\t}\n",
        "\tif (srng->ring_dir == HAL_SRNG_DIR_SRC) {\n"
        "\t\tnw_dc_civac((const void *)srng->u.src_ring.tp_addr, sizeof(u32));\n"
        "\t\tsrng->u.src_ring.cached_tp =\n"
        "\t\t\t*(volatile u32 *)srng->u.src_ring.tp_addr;\n"
        "\t} else {\n"
        "\t\tnw_dc_civac((const void *)srng->u.dst_ring.hp_addr, sizeof(u32));\n"
        "\t\thp = READ_ONCE(*srng->u.dst_ring.hp_addr);\n\n"
        "\t\tif (hp != srng->u.dst_ring.cached_hp) {\n"
        "\t\t\tsrng->u.dst_ring.cached_hp = hp;\n"
        "\t\t\t/* Make sure descriptor is read after the head\n"
        "\t\t\t * pointer.\n"
        "\t\t\t */\n"
        "\t\t\tdma_rmb();\n"
        "\t\t\tnw_dc_civac(srng->ring_base_vaddr, srng->ring_size * sizeof(u32));\n"
        "\t\t}\n"
        "\t}\n",
        "hal.c srng_access_begin civac",
    )
    s = sub_once(
        s,
        "\t\tif (srng->ring_dir == HAL_SRNG_DIR_SRC) {\n"
        "\t\t\tsrng->u.src_ring.last_tp =\n"
        "\t\t\t\t*(volatile u32 *)srng->u.src_ring.tp_addr;\n"
        "\t\t\t/* Make sure descriptor is written before updating the\n"
        "\t\t\t * head pointer.\n"
        "\t\t\t */\n"
        "\t\t\tdma_wmb();\n"
        "\t\t\tWRITE_ONCE(*srng->u.src_ring.hp_addr, srng->u.src_ring.hp);\n"
        "\t\t} else {\n"
        "\t\t\tsrng->u.dst_ring.last_hp = *srng->u.dst_ring.hp_addr;\n"
        "\t\t\t/* Make sure descriptor is read before updating the\n"
        "\t\t\t * tail pointer.\n"
        "\t\t\t */\n"
        "\t\t\tdma_mb();\n"
        "\t\t\tWRITE_ONCE(*srng->u.dst_ring.tp_addr, srng->u.dst_ring.tp);\n"
        "\t\t}\n"
        "\t} else {\n"
        "\t\tif (srng->ring_dir == HAL_SRNG_DIR_SRC) {\n"
        "\t\t\tsrng->u.src_ring.last_tp =\n"
        "\t\t\t\t*(volatile u32 *)srng->u.src_ring.tp_addr;\n"
        "\t\t\t/* Assume implementation use an MMIO write accessor\n"
        "\t\t\t * which has the required wmb() so that the descriptor\n"
        "\t\t\t * is written before the updating the head pointer.\n"
        "\t\t\t */\n"
        "\t\t\tath12k_hif_write32(ab,\n",
        "\t\tif (srng->ring_dir == HAL_SRNG_DIR_SRC) {\n"
        "\t\t\tnw_dc_civac((const void *)srng->u.src_ring.tp_addr, sizeof(u32));\n"
        "\t\t\tsrng->u.src_ring.last_tp =\n"
        "\t\t\t\t*(volatile u32 *)srng->u.src_ring.tp_addr;\n"
        "\t\t\t/* Make sure descriptor is written before updating the\n"
        "\t\t\t * head pointer.\n"
        "\t\t\t */\n"
        "\t\t\tnw_dc_cvac(srng->ring_base_vaddr, srng->ring_size * sizeof(u32));\n"
        "\t\t\tdma_wmb();\n"
        "\t\t\tWRITE_ONCE(*srng->u.src_ring.hp_addr, srng->u.src_ring.hp);\n"
        "\t\t\tnw_dc_cvac((const void *)srng->u.src_ring.hp_addr, sizeof(u32));\n"
        "\t\t} else {\n"
        "\t\t\tnw_dc_civac((const void *)srng->u.dst_ring.hp_addr, sizeof(u32));\n"
        "\t\t\tsrng->u.dst_ring.last_hp = *srng->u.dst_ring.hp_addr;\n"
        "\t\t\t/* Make sure descriptor is read before updating the\n"
        "\t\t\t * tail pointer.\n"
        "\t\t\t */\n"
        "\t\t\tdma_mb();\n"
        "\t\t\tWRITE_ONCE(*srng->u.dst_ring.tp_addr, srng->u.dst_ring.tp);\n"
        "\t\t\tnw_dc_cvac((const void *)srng->u.dst_ring.tp_addr, sizeof(u32));\n"
        "\t\t}\n"
        "\t} else {\n"
        "\t\tif (srng->ring_dir == HAL_SRNG_DIR_SRC) {\n"
        "\t\t\tnw_dc_civac((const void *)srng->u.src_ring.tp_addr, sizeof(u32));\n"
        "\t\t\tsrng->u.src_ring.last_tp =\n"
        "\t\t\t\t*(volatile u32 *)srng->u.src_ring.tp_addr;\n"
        "\t\t\tnw_dc_cvac(srng->ring_base_vaddr, srng->ring_size * sizeof(u32));\n"
        "\t\t\t/* Assume implementation use an MMIO write accessor\n"
        "\t\t\t * which has the required wmb() so that the descriptor\n"
        "\t\t\t * is written before the updating the head pointer.\n"
        "\t\t\t */\n"
        "\t\t\tath12k_hif_write32(ab,\n",
        "hal.c srng_access_end cache maintenance",
    )
    s = sub_once(
        s,
        "\tif (sync_hw_ptr) {\n"
        "\t\thp = *srng->u.dst_ring.hp_addr;\n"
        "\t\tsrng->u.dst_ring.cached_hp = hp;\n"
        "\t} else {\n",
        "\tif (sync_hw_ptr) {\n"
        "\t\tnw_dc_civac((const void *)srng->u.dst_ring.hp_addr, sizeof(u32));\n"
        "\t\thp = READ_ONCE(*srng->u.dst_ring.hp_addr);\n"
        "\t\tif (hp != srng->u.dst_ring.cached_hp) {\n"
        "\t\t\tsrng->u.dst_ring.cached_hp = hp;\n"
        "\t\t\tdma_rmb();\n"
        "\t\t\tnw_dc_civac(srng->ring_base_vaddr, srng->ring_size * sizeof(u32));\n"
        "\t\t}\n"
        "\t} else {\n",
        "hal.c dst_num_free civac",
    )
    s = sub_once(
        s,
        "\tif (sync_hw_ptr) {\n"
        "\t\ttp = *srng->u.src_ring.tp_addr;\n"
        "\t\tsrng->u.src_ring.cached_tp = tp;\n"
        "\t} else {\n",
        "\tif (sync_hw_ptr) {\n"
        "\t\tnw_dc_civac((const void *)srng->u.src_ring.tp_addr, sizeof(u32));\n"
        "\t\ttp = *(volatile u32 *)srng->u.src_ring.tp_addr;\n"
        "\t\tsrng->u.src_ring.cached_tp = tp;\n"
        "\t} else {\n",
        "hal.c src_num_free civac",
    )
    p.write_text(s, newline="\n")

    # 13c. wifi7/dp_tx.c: match vendor Peach STA bank0 config (index_lookup_enable=1, addrx/addry/vdev_id_check=0)
    p = out / "ath12k-src/wifi7/dp_tx.c"
    s = deref_read(p)
    s = sub_once(
        s,
        '#include "hal_tx.h"\n',
        '#include "hal_tx.h"\n#include "../pci.h"\n',
        "wifi7/dp_tx.c pci.h include",
    )
    s = sub_once(
        s,
        "\tbank_config |= u32_encode_bits(0, HAL_TX_BANK_CONFIG_DSCP_TIP_MAP_ID);\n\n"
        "\treturn bank_config;\n",
        "\tbank_config |= u32_encode_bits(0, HAL_TX_BANK_CONFIG_DSCP_TIP_MAP_ID);\n\n"
        "\tif (ab->hif.bus == ATH12K_BUS_PCI &&\n"
        "\t    ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID &&\n"
        "\t    ahvif->vdev_type == WMI_VDEV_TYPE_STA) {\n"
        "\t\tbank_config &= ~(HAL_TX_BANK_CONFIG_ADDRX_EN |\n"
        "\t\t\t\t HAL_TX_BANK_CONFIG_ADDRY_EN |\n"
        "\t\t\t\t HAL_TX_BANK_CONFIG_VDEV_ID_CHECK_EN);\n"
        "\t}\n\n"
        "\treturn bank_config;\n",
        "wifi7/dp_tx.c Peach STA bank0 config",
    )
    p.write_text(s, newline="\n")

    # 13d. dp_rx.c + wifi7/dp_rx.c: guard null/duplicate rx_desc->skb & track in_use
    p = out / "ath12k-src/dp_rx.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "\t\trx_desc->skb = skb;\n"
        "\t\tcookie = rx_desc->cookie;\n\n"
        "\t\tdesc = ath12k_hal_srng_src_get_next_entry(ab, srng);\n"
        "\t\tif (!desc)\n"
        "\t\t\tgoto fail_dma_unmap;\n",
        "\t\trx_desc->skb = skb;\n"
        "\t\trx_desc->in_use = true;\n"
        "\t\tcookie = rx_desc->cookie;\n\n"
        "\t\tdesc = ath12k_hal_srng_src_get_next_entry(ab, srng);\n"
        "\t\tif (!desc) {\n"
        "\t\t\trx_desc->skb = NULL;\n"
        "\t\t\trx_desc->in_use = false;\n"
        "\t\t\tgoto fail_dma_unmap;\n"
        "\t\t}\n",
        "dp_rx.c replenish in_use & fail_dma_unmap cleanup",
    )
    p.write_text(s, newline="\n")

    p = out / "ath12k-src/wifi7/dp_rx.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "\t\tif (unlikely(!partner_dp)) {\n"
        "\t\t\tif (desc_info->skb) {\n"
        "\t\t\t\tdev_kfree_skb_any(desc_info->skb);\n"
        "\t\t\t\tdesc_info->skb = NULL;\n"
        "\t\t\t}\n\n"
        "\t\t\tcontinue;\n"
        "\t\t}\n",
        "\t\tif (unlikely(!partner_dp)) {\n"
        "\t\t\tif (desc_info && desc_info->skb) {\n"
        "\t\t\t\tdev_kfree_skb_any(desc_info->skb);\n"
        "\t\t\t\tdesc_info->skb = NULL;\n"
        "\t\t\t\tdesc_info->in_use = false;\n"
        "\t\t\t}\n\n"
        "\t\t\tcontinue;\n"
        "\t\t}\n",
        "wifi7/dp_rx.c partner_dp null desc_info guard",
    )
    s = sub_once(
        s,
        "\t\tmsdu = desc_info->skb;\n"
        "\t\tdesc_info->skb = NULL;\n\n"
        "\t\tlist_add_tail(&desc_info->list, &rx_desc_used_list[device_id]);\n",
        "\t\tmsdu = desc_info->skb;\n"
        "\t\tif (unlikely(!msdu)) {\n"
        "\t\t\tstatic unsigned int peach_rx_null_logs;\n"
        "\t\t\tif (peach_rx_null_logs < 16u) {\n"
        "\t\t\t\tpeach_rx_null_logs++;\n"
        "\t\t\t\tath12k_warn(ab, \"wifi: Peach rx_null #%u ring=%d c=%x va=%llx info0=%08x mpdu0=%08x msdu0=%08x use=%u mag=%x hp=%u tp=%u\\n\",\n"
        "\t\t\t\t\t    peach_rx_null_logs, ring_id, cookie,\n"
        "\t\t\t\t\t    (unsigned long long)desc_va,\n"
        "\t\t\t\t\t    le32_to_cpu(desc->info0),\n"
        "\t\t\t\t\t    le32_to_cpu(desc->rx_mpdu_info.info0),\n"
        "\t\t\t\t\t    le32_to_cpu(desc->rx_msdu_info.info0),\n"
        "\t\t\t\t\t    desc_info->in_use, desc_info->magic,\n"
        "\t\t\t\t\t    srng->u.dst_ring.cached_hp, srng->u.dst_ring.tp);\n"
        "\t\t\t}\n"
        "\t\t\tcontinue;\n"
        "\t\t}\n"
        "\t\tdesc_info->skb = NULL;\n"
        "\t\tdesc_info->in_use = false;\n\n"
        "\t\tlist_add_tail(&desc_info->list, &rx_desc_used_list[device_id]);\n",
        "wifi7/dp_rx.c dp_rx_process null msdu guard",
    )
    s = sub_once(
        s,
        "\tmsdu = desc_info->skb;\n"
        "\tdesc_info->skb = NULL;\n\n"
        "\tlist_add_tail(&desc_info->list, used_list);\n",
        "\tmsdu = desc_info->skb;\n"
        "\tif (unlikely(!msdu)) {\n"
        "\t\tstatic unsigned int peach_rx_err_null_logs;\n"
        "\t\tif (peach_rx_err_null_logs < 16u) {\n"
        "\t\t\tpeach_rx_err_null_logs++;\n"
        "\t\t\tath12k_warn(dp->ab, \"wifi: Peach rx_err_null #%u c=%x use=%u mag=%x\\n\",\n"
        "\t\t\t\t    peach_rx_err_null_logs, cookie,\n"
        "\t\t\t\t    desc_info->in_use, desc_info->magic);\n"
        "\t\t}\n"
        "\t\treturn -EINVAL;\n"
        "\t}\n"
        "\tdesc_info->skb = NULL;\n"
        "\tdesc_info->in_use = false;\n\n"
        "\tlist_add_tail(&desc_info->list, used_list);\n",
        "wifi7/dp_rx.c dp_rx_process_err_msdu null msdu guard",
    )
    s = sub_once(
        s,
        "\tmsdu = desc_info->skb;\n"
        "\tdesc_info->skb = NULL;\n"
        "\tlist_add_tail(&desc_info->list, list);\n",
        "\tmsdu = desc_info->skb;\n"
        "\tif (unlikely(!msdu)) {\n"
        "\t\tstatic unsigned int peach_rx_msdu_null_logs;\n"
        "\t\tif (peach_rx_msdu_null_logs < 16u) {\n"
        "\t\t\tpeach_rx_msdu_null_logs++;\n"
        "\t\t\tath12k_warn(dp->ab, \"wifi: Peach rx_msdu_null #%u c=%x use=%u mag=%x\\n\",\n"
        "\t\t\t\t    peach_rx_msdu_null_logs, desc_info->cookie,\n"
        "\t\t\t\t    desc_info->in_use, desc_info->magic);\n"
        "\t\t}\n"
        "\t\treturn -EINVAL;\n"
        "\t}\n"
        "\tdesc_info->skb = NULL;\n"
        "\tdesc_info->in_use = false;\n"
        "\tlist_add_tail(&desc_info->list, list);\n",
        "wifi7/dp_rx.c dp_h_msdu_buffer_type null msdu guard",
    )
    s = sub_once(
        s,
        "\t\tmsdu = desc_info->skb;\n"
        "\t\tdesc_info->skb = NULL;\n\n"
        "\t\tdevice_id = desc_info->device_id;\n",
        "\t\tmsdu = desc_info->skb;\n"
        "\t\tif (unlikely(!msdu)) {\n"
        "\t\t\tstatic unsigned int peach_rx_wbm_null_logs;\n"
        "\t\t\tif (peach_rx_wbm_null_logs < 16u) {\n"
        "\t\t\t\tpeach_rx_wbm_null_logs++;\n"
        "\t\t\t\tath12k_warn(ab, \"wifi: Peach rx_wbm_null #%u c=%x use=%u mag=%x\\n\",\n"
        "\t\t\t\t\t    peach_rx_wbm_null_logs, err_info.cookie,\n"
        "\t\t\t\t\t    desc_info->in_use, desc_info->magic);\n"
        "\t\t\t}\n"
        "\t\t\tcontinue;\n"
        "\t\t}\n"
        "\t\tdesc_info->skb = NULL;\n"
        "\t\tdesc_info->in_use = false;\n\n"
        "\t\tdevice_id = desc_info->device_id;\n",
        "wifi7/dp_rx.c dp_rx_process_wbm_err null msdu guard",
    )
    p.write_text(s, newline="\n")

    mhi_dc_helpers = (
        "static inline void mhi_dc_cvac(const void *va, size_t len)\n"
        "{\n"
        "\tuintptr_t p, end;\n"
        "\tif (!va || !len) return;\n"
        "\tp = (uintptr_t)va & ~(uintptr_t)63;\n"
        "\tend = (uintptr_t)va + len;\n"
        "\tfor (; p < end; p += 64)\n"
        "\t\t__asm__ volatile(\"dc cvac, %0\" :: \"r\"(p) : \"memory\");\n"
        "\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "}\n\n"
    )
    mhi_dc_both_helpers = mhi_dc_helpers + (
        "static inline void mhi_dc_civac(const void *va, size_t len)\n"
        "{\n"
        "\tuintptr_t p, end;\n"
        "\tif (!va || !len) return;\n"
        "\tp = (uintptr_t)va & ~(uintptr_t)63;\n"
        "\tend = (uintptr_t)va + len;\n"
        "\tfor (; p < end; p += 64)\n"
        "\t\t__asm__ volatile(\"dc civac, %0\" :: \"r\"(p) : \"memory\");\n"
        "\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "}\n\n"
    )

    # 14. qmi.c: sync M3 and AUX ucode DMA buffers after memcpy on cacheable DMA arena
    p = out / "ath12k-src/qmi.c"
    s = deref_read(p)
    s = sub_once(
        s,
        "skip_m3_alloc:\n"
        "\tmemcpy(m3_mem->vaddr, m3_data, m3_len);\n"
        "\tm3_mem->size = m3_len;\n",
        "skip_m3_alloc:\n"
        "\tmemcpy(m3_mem->vaddr, m3_data, m3_len);\n"
        "\tdma_sync_single_for_device(ab->dev, m3_mem->paddr, m3_len, DMA_TO_DEVICE);\n"
        "\tm3_mem->size = m3_len;\n",
        "qmi.c m3_mem dma_sync",
    )
    s = sub_once(
        s,
        "copy:\n"
        "\tmemcpy(aux_uc_mem->vaddr, aux_uc_data, aux_uc_len);\n"
        "\taux_uc_mem->size = aux_uc_len;\n",
        "copy:\n"
        "\tmemcpy(aux_uc_mem->vaddr, aux_uc_data, aux_uc_len);\n"
        "\tdma_sync_single_for_device(ab->dev, aux_uc_mem->paddr, aux_uc_len, DMA_TO_DEVICE);\n"
        "\taux_uc_mem->size = aux_uc_len;\n",
        "qmi.c aux_uc_mem dma_sync",
    )
    p.write_text(s, newline="\n")

    # 15. mhi-src/boot.c: clean D-cache on BHI, BHIe segments/vectors, and RDDM vector table
    p = out / "mhi-src/boot.c"
    s = deref_read(p)
    s = sub_once(
        s,
        '#include "internal.h"\n\n',
        '#include "internal.h"\n\n' + mhi_dc_helpers,
        "mhi boot.c dc helper",
    )
    s = sub_once(
        s,
        "\tfor (i = 0; i < img_info->entries - 1; i++, mhi_buf++, bhi_vec++) {\n"
        "\t\tbhi_vec->dma_addr = cpu_to_le64(mhi_buf->dma_addr);\n"
        "\t\tbhi_vec->size = cpu_to_le64(mhi_buf->len);\n"
        "\t}\n",
        "\tfor (i = 0; i < img_info->entries - 1; i++, mhi_buf++, bhi_vec++) {\n"
        "\t\tbhi_vec->dma_addr = cpu_to_le64(mhi_buf->dma_addr);\n"
        "\t\tbhi_vec->size = cpu_to_le64(mhi_buf->len);\n"
        "\t}\n"
        "\tif (img_info->entries > 1)\n"
        "\t\tmhi_dc_cvac(img_info->bhi_vec,\n"
        "\t\t\t    sizeof(struct bhi_vec_entry) * (img_info->entries - 1));\n",
        "mhi boot.c rddm vec sync",
    )
    s = sub_once(
        s,
        "\twhile (remainder) {\n"
        "\t\tto_cpy = min(remainder, mhi_buf->len);\n"
        "\t\tmemcpy(mhi_buf->buf, buf, to_cpy);\n"
        "\t\tbhi_vec->dma_addr = cpu_to_le64(mhi_buf->dma_addr);\n"
        "\t\tbhi_vec->size = cpu_to_le64(to_cpy);\n\n"
        "\t\tbuf += to_cpy;\n"
        "\t\tremainder -= to_cpy;\n"
        "\t\tbhi_vec++;\n"
        "\t\tmhi_buf++;\n"
        "\t}\n",
        "\twhile (remainder) {\n"
        "\t\tto_cpy = min(remainder, mhi_buf->len);\n"
        "\t\tmemcpy(mhi_buf->buf, buf, to_cpy);\n"
        "\t\tmhi_dc_cvac(mhi_buf->buf, to_cpy);\n"
        "\t\tbhi_vec->dma_addr = cpu_to_le64(mhi_buf->dma_addr);\n"
        "\t\tbhi_vec->size = cpu_to_le64(to_cpy);\n\n"
        "\t\tbuf += to_cpy;\n"
        "\t\tremainder -= to_cpy;\n"
        "\t\tbhi_vec++;\n"
        "\t\tmhi_buf++;\n"
        "\t}\n"
        "\tif (img_info->entries > 1)\n"
        "\t\tmhi_dc_cvac(img_info->bhi_vec,\n"
        "\t\t\t    sizeof(struct bhi_vec_entry) * (img_info->entries - 1));\n",
        "mhi boot.c bhie copy sync",
    )
    s = sub_once(
        s,
        "\t/* Load the firmware into BHI vec table */\n"
        "\tmemcpy(image->mhi_buf->buf, fw_data, size);\n",
        "\t/* Load the firmware into BHI vec table */\n"
        "\tmemcpy(image->mhi_buf->buf, fw_data, size);\n"
        "\tmhi_dc_cvac(image->mhi_buf->buf, size);\n",
        "mhi boot.c bhi copy sync",
    )
    p.write_text(s, newline="\n")

    # 16. mhi-src/init.c: clean MHI contexts and rings before programming MMIO and chan ctxt
    p = out / "mhi-src/init.c"
    s = deref_read(p)
    s = sub_once(
        s,
        '#include "trace.h"\n\n',
        '#include "trace.h"\n\n' + mhi_dc_helpers,
        "mhi init.c dc helper",
    )
    s = sub_once(
        s,
        "\t/* Write to MMIO registers */\n"
        "\tfor (i = 0; reg_info[i].offset; i++)\n"
        "\t\tmhi_write_reg(mhi_cntrl, base, reg_info[i].offset,\n"
        "\t\t\t      reg_info[i].val);\n",
        "\tmhi_dc_cvac(mhi_cntrl->mhi_ctxt->chan_ctxt,\n"
        "\t\t    sizeof(*mhi_cntrl->mhi_ctxt->chan_ctxt) * mhi_cntrl->max_chan);\n"
        "\tmhi_dc_cvac(mhi_cntrl->mhi_ctxt->er_ctxt,\n"
        "\t\t    sizeof(*mhi_cntrl->mhi_ctxt->er_ctxt) * mhi_cntrl->total_ev_rings);\n"
        "\tmhi_dc_cvac(mhi_cntrl->mhi_ctxt->cmd_ctxt,\n"
        "\t\t    sizeof(*mhi_cntrl->mhi_ctxt->cmd_ctxt) * NR_OF_CMD_RINGS);\n"
        "\tfor (i = 0; i < (int)mhi_cntrl->total_ev_rings; i++) {\n"
        "\t\tstruct mhi_ring *r = &mhi_cntrl->mhi_event[i].ring;\n"
        "\t\tif (r->base && r->len)\n"
        "\t\t\tmhi_dc_cvac(r->base, r->len);\n"
        "\t}\n"
        "\tfor (i = 0; i < NR_OF_CMD_RINGS; i++) {\n"
        "\t\tstruct mhi_ring *r = &mhi_cntrl->mhi_cmd[i].ring;\n"
        "\t\tif (r->base && r->len)\n"
        "\t\t\tmhi_dc_cvac(r->base, r->len);\n"
        "\t}\n\n"
        "\t/* Write to MMIO registers */\n"
        "\tfor (i = 0; reg_info[i].offset; i++)\n"
        "\t\tmhi_write_reg(mhi_cntrl, base, reg_info[i].offset,\n"
        "\t\t\t      reg_info[i].val);\n",
        "mhi init.c init_mmio context sync",
    )
    s = sub_once(
        s,
        "\t/* Update to all cores */\n"
        "\tsmp_wmb();\n\n"
        "\treturn 0;\n"
        "}\n\n"
        "static int parse_ev_cfg(",
        "\t/* Update to all cores */\n"
        "\tsmp_wmb();\n"
        "\tmhi_dc_cvac(tre_ring->base, tre_ring->len);\n"
        "\tmhi_dc_cvac(chan_ctxt, sizeof(*chan_ctxt));\n\n"
        "\treturn 0;\n"
        "}\n\n"
        "static int parse_ev_cfg(",
        "mhi init.c init_chan_ctxt sync",
    )
    p.write_text(s, newline="\n")

    # 17. mhi-src/main.c: coherent MHI ring/event-ctxt D-cache maintenance + runtime event info logs
    p = out / "mhi-src/main.c"
    s = deref_read(p)
    s = sub_once(
        s,
        '#include "trace.h"\n\n',
        '#include "trace.h"\n\n' + mhi_dc_both_helpers,
        "mhi main.c dc helpers",
    )
    s = sub_once(
        s,
        "void mhi_ring_er_db(struct mhi_event *mhi_event)\n"
        "{\n"
        "\tstruct mhi_ring *ring = &mhi_event->ring;\n\n"
        "\tmhi_event->db_cfg.process_db(mhi_event->mhi_cntrl, &mhi_event->db_cfg,\n"
        "\t\t\t\t     ring->db_addr, le64_to_cpu(*ring->ctxt_wp));\n"
        "}\n\n"
        "void mhi_ring_cmd_db(struct mhi_controller *mhi_cntrl, struct mhi_cmd *mhi_cmd)\n"
        "{\n"
        "\tdma_addr_t db;\n"
        "\tstruct mhi_ring *ring = &mhi_cmd->ring;\n\n"
        "\tdb = ring->iommu_base + (ring->wp - ring->base);\n"
        "\t*ring->ctxt_wp = cpu_to_le64(db);\n"
        "\tmhi_write_db(mhi_cntrl, ring->db_addr, db);\n"
        "}\n\n"
        "void mhi_ring_chan_db(struct mhi_controller *mhi_cntrl,\n"
        "\t\t      struct mhi_chan *mhi_chan)\n"
        "{\n"
        "\tstruct mhi_ring *ring = &mhi_chan->tre_ring;\n"
        "\tdma_addr_t db;\n\n"
        "\tdb = ring->iommu_base + (ring->wp - ring->base);\n\n"
        "\t/*\n"
        "\t * Writes to the new ring element must be visible to the hardware\n"
        "\t * before letting h/w know there is new element to fetch.\n"
        "\t */\n"
        "\tdma_wmb();\n"
        "\t*ring->ctxt_wp = cpu_to_le64(db);\n\n"
        "\tmhi_chan->db_cfg.process_db(mhi_cntrl, &mhi_chan->db_cfg,\n"
        "\t\t\t\t    ring->db_addr, db);\n"
        "}\n",
        "void mhi_ring_er_db(struct mhi_event *mhi_event)\n"
        "{\n"
        "\tstruct mhi_ring *ring = &mhi_event->ring;\n\n"
        "\tmhi_dc_cvac(ring->ctxt_wp, sizeof(*ring->ctxt_wp));\n"
        "\tmhi_event->db_cfg.process_db(mhi_event->mhi_cntrl, &mhi_event->db_cfg,\n"
        "\t\t\t\t     ring->db_addr, le64_to_cpu(*ring->ctxt_wp));\n"
        "}\n\n"
        "void mhi_ring_cmd_db(struct mhi_controller *mhi_cntrl, struct mhi_cmd *mhi_cmd)\n"
        "{\n"
        "\tdma_addr_t db;\n"
        "\tstruct mhi_ring *ring = &mhi_cmd->ring;\n\n"
        "\tdb = ring->iommu_base + (ring->wp - ring->base);\n"
        "\tmhi_dc_cvac(ring->base, ring->len);\n"
        "\t*ring->ctxt_wp = cpu_to_le64(db);\n"
        "\tmhi_dc_cvac(ring->ctxt_wp, sizeof(*ring->ctxt_wp));\n"
        "\tmhi_write_db(mhi_cntrl, ring->db_addr, db);\n"
        "}\n\n"
        "void mhi_ring_chan_db(struct mhi_controller *mhi_cntrl,\n"
        "\t\t      struct mhi_chan *mhi_chan)\n"
        "{\n"
        "\tstruct mhi_ring *ring = &mhi_chan->tre_ring;\n"
        "\tdma_addr_t db;\n\n"
        "\tdb = ring->iommu_base + (ring->wp - ring->base);\n\n"
        "\t/*\n"
        "\t * Writes to the new ring element must be visible to the hardware\n"
        "\t * before letting h/w know there is new element to fetch.\n"
        "\t */\n"
        "\tmhi_dc_cvac(ring->base, ring->len);\n"
        "\tdma_wmb();\n"
        "\t*ring->ctxt_wp = cpu_to_le64(db);\n"
        "\tmhi_dc_cvac(ring->ctxt_wp, sizeof(*ring->ctxt_wp));\n\n"
        "\tmhi_chan->db_cfg.process_db(mhi_cntrl, &mhi_chan->db_cfg,\n"
        "\t\t\t\t    ring->db_addr, db);\n"
        "}\n",
        "mhi main.c doorbell cache clean",
    )
    s = sub_once(
        s,
        "\ter_ctxt = &mhi_cntrl->mhi_ctxt->er_ctxt[mhi_event->er_index];\n"
        "\tptr = le64_to_cpu(er_ctxt->rp);\n",
        "\ter_ctxt = &mhi_cntrl->mhi_ctxt->er_ctxt[mhi_event->er_index];\n"
        "\tmhi_dc_civac(er_ctxt, sizeof(*er_ctxt));\n"
        "\tptr = le64_to_cpu(er_ctxt->rp);\n",
        "mhi main.c irq_handler er_ctxt civac",
    )
    s = sub_once(
        s,
        "\t/* Update the RP */\n"
        "\tring->rp += ring->el_size;\n"
        "\tif (ring->rp >= (ring->base + ring->len))\n"
        "\t\tring->rp = ring->base;\n\n"
        "\t/* Update to all cores */\n"
        "\tsmp_wmb();\n"
        "}\n\n"
        "static int parse_xfer_event(",
        "\tmhi_dc_cvac(ring->ctxt_wp, sizeof(*ring->ctxt_wp));\n\n"
        "\t/* Update the RP */\n"
        "\tring->rp += ring->el_size;\n"
        "\tif (ring->rp >= (ring->base + ring->len))\n"
        "\t\tring->rp = ring->base;\n\n"
        "\t/* Update to all cores */\n"
        "\tsmp_wmb();\n"
        "}\n\n"
        "static int parse_xfer_event(",
        "mhi main.c recycle er_ctxt wp clean",
    )
    s = sub_once(
        s,
        "\tstruct device *dev = &mhi_cntrl->mhi_dev->dev;\n"
        "\tu32 chan;\n"
        "\tint count = 0;\n"
        "\tdma_addr_t ptr = le64_to_cpu(er_ctxt->rp);\n",
        "\tstruct device *dev = &mhi_cntrl->mhi_dev->dev;\n"
        "\tu32 chan;\n"
        "\tint count = 0;\n"
        "\tdma_addr_t ptr;\n\n"
        "\tmhi_dc_civac(er_ctxt, sizeof(*er_ctxt));\n"
        "\tptr = le64_to_cpu(er_ctxt->rp);\n",
        "mhi main.c ctrl_ev entry er_ctxt civac",
    )
    s = sub_once(
        s,
        "\tdev_rp = mhi_to_virtual(ev_ring, ptr);\n"
        "\tlocal_rp = ev_ring->rp;\n\n"
        "\twhile (dev_rp != local_rp) {\n"
        "\t\tenum mhi_pkt_type type = MHI_TRE_GET_EV_TYPE(local_rp);\n",
        "\tdev_rp = mhi_to_virtual(ev_ring, ptr);\n"
        "\tlocal_rp = ev_ring->rp;\n\n"
        "\tif (dev_rp != local_rp)\n"
        "\t\tmhi_dc_civac(ev_ring->base, ev_ring->len);\n\n"
        "\twhile (dev_rp != local_rp) {\n"
        "\t\tenum mhi_pkt_type type = MHI_TRE_GET_EV_TYPE(local_rp);\n",
        "mhi main.c ctrl_ev ring civac",
    )
    s = sub_once(
        s,
        '\t\t\tdev_dbg(dev, "Received BW_REQ event\\n");\n',
        '\t\t\tdev_info(dev, "mhi: BW_REQ speed=%u width=%u\\n",\n'
        "\t\t\t\t link_info->target_link_speed,\n"
        "\t\t\t\t link_info->target_link_width);\n",
        "mhi main.c log BW_REQ",
    )
    s = sub_once(
        s,
        '\t\t\tdev_dbg(dev, "State change event to state: %s\\n",\n'
        "\t\t\t\tmhi_state_str(new_state));\n",
        '\t\t\tdev_info(dev, "mhi: state change -> %s\\n",\n'
        "\t\t\t\t mhi_state_str(new_state));\n",
        "mhi main.c log state change",
    )
    s = sub_once(
        s,
        '\t\t\tdev_dbg(dev, "Received EE event: %s\\n",\n'
        "\t\t\t\tTO_MHI_EXEC_STR(event));\n",
        '\t\t\tdev_info(dev, "mhi: EE event -> %s\\n",\n'
        "\t\t\t\t TO_MHI_EXEC_STR(event));\n",
        "mhi main.c log EE event",
    )
    s = sub_once(
        s,
        "\t\tmhi_recycle_ev_ring_element(mhi_cntrl, ev_ring);\n"
        "\t\tlocal_rp = ev_ring->rp;\n\n"
        "\t\tptr = le64_to_cpu(er_ctxt->rp);\n"
        "\t\tif (!is_valid_ring_ptr(ev_ring, ptr)) {\n"
        "\t\t\tdev_err(&mhi_cntrl->mhi_dev->dev,\n"
        '\t\t\t\t"Event ring rp points outside of the event ring\\n");\n'
        "\t\t\treturn -EIO;\n"
        "\t\t}\n\n"
        "\t\tdev_rp = mhi_to_virtual(ev_ring, ptr);\n"
        "\t\tcount++;\n"
        "\t}\n\n"
        "\tread_lock_bh(&mhi_cntrl->pm_lock);\n",
        "\t\tmhi_recycle_ev_ring_element(mhi_cntrl, ev_ring);\n"
        "\t\tlocal_rp = ev_ring->rp;\n\n"
        "\t\tmhi_dc_civac(er_ctxt, sizeof(*er_ctxt));\n"
        "\t\tptr = le64_to_cpu(er_ctxt->rp);\n"
        "\t\tif (!is_valid_ring_ptr(ev_ring, ptr)) {\n"
        "\t\t\tdev_err(&mhi_cntrl->mhi_dev->dev,\n"
        '\t\t\t\t"Event ring rp points outside of the event ring\\n");\n'
        "\t\t\treturn -EIO;\n"
        "\t\t}\n\n"
        "\t\tdev_rp = mhi_to_virtual(ev_ring, ptr);\n"
        "\t\tif (dev_rp != local_rp)\n"
        "\t\t\tmhi_dc_civac(ev_ring->base, ev_ring->len);\n"
        "\t\tcount++;\n"
        "\t}\n\n"
        "\tread_lock_bh(&mhi_cntrl->pm_lock);\n",
        "mhi main.c ctrl_ev loop er_ctxt civac",
    )
    s = sub_once(
        s,
        "\tstruct mhi_chan *mhi_chan;\n"
        "\tdma_addr_t ptr = le64_to_cpu(er_ctxt->rp);\n\n"
        "\tif (unlikely(MHI_EVENT_ACCESS_INVALID(mhi_cntrl->pm_state)))\n"
        "\t\treturn -EIO;\n\n"
        "\tif (!is_valid_ring_ptr(ev_ring, ptr)) {\n"
        "\t\tdev_err(&mhi_cntrl->mhi_dev->dev,\n"
        '\t\t\t"Event ring rp points outside of the event ring\\n");\n'
        "\t\treturn -EIO;\n"
        "\t}\n\n"
        "\tdev_rp = mhi_to_virtual(ev_ring, ptr);\n"
        "\tlocal_rp = ev_ring->rp;\n\n"
        "\twhile (dev_rp != local_rp && event_quota > 0) {\n",
        "\tstruct mhi_chan *mhi_chan;\n"
        "\tdma_addr_t ptr;\n\n"
        "\tmhi_dc_civac(er_ctxt, sizeof(*er_ctxt));\n"
        "\tptr = le64_to_cpu(er_ctxt->rp);\n\n"
        "\tif (unlikely(MHI_EVENT_ACCESS_INVALID(mhi_cntrl->pm_state)))\n"
        "\t\treturn -EIO;\n\n"
        "\tif (!is_valid_ring_ptr(ev_ring, ptr)) {\n"
        "\t\tdev_err(&mhi_cntrl->mhi_dev->dev,\n"
        '\t\t\t"Event ring rp points outside of the event ring\\n");\n'
        "\t\treturn -EIO;\n"
        "\t}\n\n"
        "\tdev_rp = mhi_to_virtual(ev_ring, ptr);\n"
        "\tlocal_rp = ev_ring->rp;\n\n"
        "\tif (dev_rp != local_rp)\n"
        "\t\tmhi_dc_civac(ev_ring->base, ev_ring->len);\n\n"
        "\twhile (dev_rp != local_rp && event_quota > 0) {\n",
        "mhi main.c data_ev entry er_ctxt civac",
    )
    s = sub_once(
        s,
        "\t\tmhi_recycle_ev_ring_element(mhi_cntrl, ev_ring);\n"
        "\t\tlocal_rp = ev_ring->rp;\n\n"
        "\t\tptr = le64_to_cpu(er_ctxt->rp);\n"
        "\t\tif (!is_valid_ring_ptr(ev_ring, ptr)) {\n"
        "\t\t\tdev_err(&mhi_cntrl->mhi_dev->dev,\n"
        '\t\t\t\t"Event ring rp points outside of the event ring\\n");\n'
        "\t\t\treturn -EIO;\n"
        "\t\t}\n\n"
        "\t\tdev_rp = mhi_to_virtual(ev_ring, ptr);\n"
        "\t\tcount++;\n"
        "\t}\n"
        "\tread_lock_bh(&mhi_cntrl->pm_lock);\n",
        "\t\tmhi_recycle_ev_ring_element(mhi_cntrl, ev_ring);\n"
        "\t\tlocal_rp = ev_ring->rp;\n\n"
        "\t\tmhi_dc_civac(er_ctxt, sizeof(*er_ctxt));\n"
        "\t\tptr = le64_to_cpu(er_ctxt->rp);\n"
        "\t\tif (!is_valid_ring_ptr(ev_ring, ptr)) {\n"
        "\t\t\tdev_err(&mhi_cntrl->mhi_dev->dev,\n"
        '\t\t\t\t"Event ring rp points outside of the event ring\\n");\n'
        "\t\t\treturn -EIO;\n"
        "\t\t}\n\n"
        "\t\tdev_rp = mhi_to_virtual(ev_ring, ptr);\n"
        "\t\tif (dev_rp != local_rp)\n"
        "\t\t\tmhi_dc_civac(ev_ring->base, ev_ring->len);\n"
        "\t\tcount++;\n"
        "\t}\n"
        "\tread_lock_bh(&mhi_cntrl->pm_lock);\n",
        "mhi main.c data_ev loop er_ctxt civac",
    )
    s = sub_once(
        s,
        "\t/* mark all stale events related to channel as STALE event */\n"
        "\tspin_lock_irqsave(&mhi_event->lock, flags);\n\n"
        "\tptr = le64_to_cpu(er_ctxt->rp);\n",
        "\t/* mark all stale events related to channel as STALE event */\n"
        "\tspin_lock_irqsave(&mhi_event->lock, flags);\n\n"
        "\tmhi_dc_civac(er_ctxt, sizeof(*er_ctxt));\n"
        "\tmhi_dc_civac(ev_ring->base, ev_ring->len);\n"
        "\tptr = le64_to_cpu(er_ctxt->rp);\n",
        "mhi main.c stale_events er_ctxt civac",
    )
    p.write_text(s, newline="\n")

    # 18. mhi-src/pm.c: clean er_ctxt / cmd_ctxt after resets and ready transition
    p = out / "mhi-src/pm.c"
    s = deref_read(p)
    s = sub_once(
        s,
        '#include "trace.h"\n\n',
        '#include "trace.h"\n\n' + mhi_dc_helpers,
        "mhi pm.c dc helper",
    )
    s = sub_once(
        s,
        "\t/* Set MHI to M0 state */\n"
        "\tmhi_set_mhi_state(mhi_cntrl, MHI_STATE_M0);\n",
        "\tmhi_dc_cvac(mhi_cntrl->mhi_ctxt->er_ctxt,\n"
        "\t\t    sizeof(*mhi_cntrl->mhi_ctxt->er_ctxt) * mhi_cntrl->total_ev_rings);\n\n"
        "\t/* Set MHI to M0 state */\n"
        "\tmhi_set_mhi_state(mhi_cntrl, MHI_STATE_M0);\n",
        "mhi pm.c ready er_ctxt sync",
    )
    s = sub_once(
        s,
        "\t/* Move to disable state */\n",
        "\tmhi_dc_cvac(mhi_cntrl->mhi_ctxt->cmd_ctxt,\n"
        "\t\t    sizeof(*mhi_cntrl->mhi_ctxt->cmd_ctxt) * NR_OF_CMD_RINGS);\n"
        "\tmhi_dc_cvac(mhi_cntrl->mhi_ctxt->er_ctxt,\n"
        "\t\t    sizeof(*mhi_cntrl->mhi_ctxt->er_ctxt) * mhi_cntrl->total_ev_rings);\n\n"
        "\t/* Move to disable state */\n",
        "mhi pm.c disable reset ctxt sync",
    )
    s = sub_once(
        s,
        "\t/* Transition to next state */\n"
        "\tif (MHI_IN_PBL(mhi_get_exec_env(mhi_cntrl))) {\n",
        "\tmhi_dc_cvac(mhi_cntrl->mhi_ctxt->cmd_ctxt,\n"
        "\t\t    sizeof(*mhi_cntrl->mhi_ctxt->cmd_ctxt) * NR_OF_CMD_RINGS);\n"
        "\tmhi_dc_cvac(mhi_cntrl->mhi_ctxt->er_ctxt,\n"
        "\t\t    sizeof(*mhi_cntrl->mhi_ctxt->er_ctxt) * mhi_cntrl->total_ev_rings);\n\n"
        "\t/* Transition to next state */\n"
        "\tif (MHI_IN_PBL(mhi_get_exec_env(mhi_cntrl))) {\n",
        "mhi pm.c sys_err reset ctxt sync",
    )
    p.write_text(s, newline="\n")

    # These sources persist across prepare runs.
    p = root / "src/nw_cfg80211_control.c"
    s = p.read_text()
    old = (
        "  request->req.ssids = (void *)((u8 *)request + ssid_offset);\n"
        "  request->req.n_ssids = ssid_bytes / 33;\n"
    )
    new = (
        "  request->req.n_ssids = ssid_bytes / 33;\n"
        "  request->req.ssids = ssid_bytes ? (void *)((u8 *)request + ssid_offset) : NULL;\n"
    )
    if new not in s:
        p.write_text(sub_once(s, old, new, "cfg80211 passive scan SSIDs"), newline="\n")

    p = root / "src/nw_pci.c"
    s = p.read_text()
    old_mrrs = (
        '  { u32 ctl = 0; if (!nw_board->cfg_read(0x80000008, 2, &ctl)) { nw_board->cfg_write(0x80000008, 2, ctl & ~0x7000u); nw_board->cfg_read(0x80000008, 2, &sub_ctl_after); lx_log(6, "pci: device control %04x -> %04x", ctl, sub_ctl_after); } }\n'
    )
    new_mrrs = (
        '  { u32 ctl = 0; if (!nw_board->cfg_read(0x80000008, 2, &ctl)) { sub_ctl_after = ctl; lx_log(6, "pci: device control %04x -> %04x (keep MRRS)", ctl, sub_ctl_after); } }\n'
    )
    if new_mrrs not in s:
        p.write_text(sub_once(s, old_mrrs, new_mrrs, "nw_pci.c keep MRRS"), newline="\n")

    print("Patched Ath12kWifi for Peach (17cb:110e) cleanly")


if __name__ == "__main__":
    main()
