#!/usr/bin/env python3
"""Sequence Peach station RX setup and report control command timeouts."""

from os import environ
from pathlib import Path
import runpy
import sys


HERE = Path(__file__).resolve().parent
replace_once = runpy.run_path(str(HERE / 'stage-wifi-association.py'))['replace_once']

PEACH_SINGLE_MAC = r'''
	/* Peach boots without selecting the DBS hardware mode. Program only the
	 * first MAC, as the vendor driver does when DBS is unavailable.
	 */
	const bool peach_single_mac = ab->hif.bus == ATH12K_BUS_PCI &&
				      ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID;
	const int mac_count = peach_single_mac ? 1 : ab->hw_params->num_rxdma_per_pdev;
'''


def write_source(path, source):
    if path.is_symlink():
        path.unlink()
    path.write_text(source, newline='\n')


STATION_RING = r'''
static int peach_station_ring_setup(struct ath12k_base *ab, u32 ring_id,
				    int mac_id, enum hal_ring_type type)
{
	int ret = ath12k_dp_tx_htt_srng_setup(ab, ring_id, mac_id, type);

	if (!ret && ab->hif.bus == ATH12K_BUS_PCI &&
	    ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID) {
		ath12k_info(ab, "mac: station HTT ring=%u mac=%d type=%u\n",
			    ring_id, mac_id, type);
		/* Match the scan setup cadence before control commands resume. */
		msleep(60);
	}
	return ret;
}

'''


def align_rx_refill_buffers(source):
    return replace_once(source, r'''		if (!IS_ALIGNED((unsigned long)skb->data,
				DP_RX_BUFFER_ALIGN_SIZE)) {
			skb_pull(skb,
				 PTR_ALIGN(skb->data, DP_RX_BUFFER_ALIGN_SIZE) -
				 skb->data);
		}
''', r'''		/* The receive buffer is empty. Reserve headroom before mapping it. */
		skb_reserve(skb, PTR_ALIGN(skb->data, DP_RX_BUFFER_ALIGN_SIZE) - skb->data);
''')


def stage_rings(path):
    source = path.read_text()
    source = replace_once(source, '#include "dp_tx.h"\n', '#include "dp_tx.h"\n#include "pci.h"\n#include <linux/delay.h>\n')
    if environ.get('BH547_PEACH_RX_ALIGNMENT') != '0':
        source = align_rx_refill_buffers(source)
    anchor = '\t\tif (dma_mapping_error(dp->dev, paddr))\n\t\t\tgoto fail_free_skb;\n'
    source = replace_once(source, anchor, anchor + r'''		if (ab->hif.bus == ATH12K_BUS_PCI &&
		    ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID) {
			static bool logged_alignment;

			if (!logged_alignment) {
				logged_alignment = true;
				ath12k_info(ab, "wifi: Peach RX DMA offset=%u\n",
					    (u32)paddr & (DP_RX_BUFFER_ALIGN_SIZE - 1));
			}
		}
''')
    start = source.index('int ath12k_dp_rx_htt_setup(struct ath12k_base *ab)')
    end = source.index('\nint ath12k_dp_rx_alloc(', start)
    old = source[start:end]
    block_start = old.index('\tring_id = dp->rx_refill_buf_ring.refill_buf_ring.ring_id;')
    block_end = old.index('\n\n\tif (ab->hw_params->rx_mac_buf_ring)', block_start)
    common_ring = old[block_start:block_end]
    setup = replace_once(old, common_ring,
        '\t/* A foreground scan has already handed these RX rings to firmware. */\n'
        '\tbool scan_rx = test_bit(ATH12K_FLAG_PEACH_SCAN_RX_CONFIGURED, &ab->dev_flags);\n\n'
        '\tath12k_info(ab, "mac: station RX rings reuse-scan=%u\\n", scan_rx);\n'
        '\tif (!scan_rx) {\n' + ''.join('\t' + line + '\n' for line in common_ring.splitlines()) + '\t}')
    setup = replace_once(setup,
        '\tif (ab->hw_params->rx_mac_buf_ring) {\n\t\tfor (i = 0;',
        '\tif (ab->hw_params->rx_mac_buf_ring) {\n\t\tfor (i = scan_rx ? 1 : 0;')
    if setup.count('i < ab->hw_params->num_rxdma_per_pdev') != 2:
        raise ValueError('Unexpected station RX MAC loops')
    setup = setup.replace('i < ab->hw_params->num_rxdma_per_pdev', 'i < mac_count')
    setup = replace_once(setup, '\tint i, ret;\n', '\tint i, ret;\n' + PEACH_SINGLE_MAC)
    setup = replace_once(setup,
        'ath12k_info(ab, "mac: station RX rings reuse-scan=%u\\n", scan_rx);',
        'ath12k_info(ab, "mac: station RX rings reuse-scan=%u mac-count=%d\\n", scan_rx, mac_count);')
    setup = setup.replace('ath12k_dp_tx_htt_srng_setup(', 'peach_station_ring_setup(')
    write_source(path, source[:start] + STATION_RING.lstrip('\n') + setup + source[end:])


def stage_filters(path):
    source = path.read_text()
    include = '#include "../dp_tx.h"\n'
    source = replace_once(source, include, include + '#include "../pci.h"\n#include <linux/delay.h>\n')
    start = source.index('int ath12k_dp_rxdma_ring_sel_config_qcc2072(')
    end = source.index('\nvoid ath12k_wifi7_dp_rx_process_reo_status(', start)
    old = source[start:end]
    old = replace_once(old, '\tint i;\n', '\tint i;\n' + PEACH_SINGLE_MAC)
    old = replace_once(old, 'i < ab->hw_params->num_rxdma_per_pdev', 'i < mac_count')
    patch = replace_once(old, '\t\t\t\t\t\t       &tlv_filter);\n', r'''						       &tlv_filter);
		if (ret)
			return ret;
		if (peach_single_mac) {
			ath12k_info(ab, "mac: station HTT filter ring=%u mac=%d\n",
				    ring_id, i);
			msleep(60);
		}
''')
    write_source(path, source[:start] + patch + source[end:])


def stage_mgmt_dma(path):
    source = path.read_text()
    start = source.index('static int ath12k_mac_mgmt_tx_wmi(')
    end = source.index('\nstatic void ath12k_mgmt_over_wmi_tx_purge(', start)
    mgmt = source[start:end]
    mgmt = replace_once(mgmt, '\tstruct ath12k_base *ab = ar->ab;\n', r'''	struct ath12k_base *ab = ar->ab;
	const bool peach = ab->hif.bus == ATH12K_BUS_PCI &&
			   ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID;
''')
    mgmt = replace_once(mgmt,
        '\tpaddr = dma_map_single(ab->dev, skb->data, skb->len, DMA_TO_DEVICE);\n',
        r'''	if (peach && skb->len > WMI_MGMT_SEND_DOWNLD_LEN &&
	    (ieee80211_is_assoc_req(hdr->frame_control) ||
	     ieee80211_is_reassoc_req(hdr->frame_control))) {
		ret = ath12k_dp_peach_align_payload(skb);
		if (ret)
			goto err_free_idr;
	}

	paddr = dma_map_single(ab->dev, skb->data, skb->len, DMA_TO_DEVICE);
''')
    write_source(path, source[:start] + mgmt + source[end:])


def stage_data_dma(path):
    header_path = path / 'dp_tx.h'
    header = replace_once(header_path.read_text(),
        'int ath12k_dp_tx_align_payload(struct ath12k_dp *dp, struct sk_buff **pskb);\n',
        'int ath12k_dp_tx_align_payload(struct ath12k_dp *dp, struct sk_buff **pskb);\n'
        'int ath12k_dp_peach_align_payload(struct sk_buff *skb);\n')
    write_source(header_path, header)

    common_path = path / 'dp_tx.c'
    anchor = 'int ath12k_dp_tx_align_payload(struct ath12k_dp *dp, struct sk_buff **pskb)\n'
    common = replace_once(common_path.read_text(), anchor, r'''/* Align a Peach DMA buffer without changing skb ownership or the wire length. */
int ath12k_dp_peach_align_payload(struct sk_buff *skb)
{
	const unsigned int alignment = ATH12K_PCIE_MAX_PAYLOAD_SIZE;
	const unsigned int padding = ALIGN(skb->len, sizeof(u32)) - skb->len;
	struct sk_buff *tail;
	unsigned int offset;
	int ret;

	ret = skb_cow_data(skb, alignment - 1 + padding, &tail);
	if (ret < 0)
		return ret;
	offset = PTR_ALIGN(skb->data, alignment) - skb->data;
	if (offset)
		ath12k_dp_tx_move_payload(skb, offset, false);
	memset(skb_tail_pointer(skb), 0, padding);
	return 0;
}

''' + anchor)
    write_source(common_path, common)

    wifi7_path = path / 'wifi7/dp_tx.c'
    source = replace_once(wifi7_path.read_text(), '#include "../peer.h"\n',
        '#include "../peer.h"\n#include "../pci.h"\n')
    source = replace_once(source,
        'int ath12k_wifi7_dp_tx(struct ath12k_pdev_dp *dp_pdev, struct ath12k_link_vif *arvif,\n',
        r"""struct peach_tx_hist_entry {
	u32 seq;
	u32 desc;
	u32 len;
	u16 proto;
	u8 da0;
	u8 da5;
	u64 pa;
};
static struct peach_tx_hist_entry peach_tx_hist[4];
static unsigned peach_tx_hist_seq;

void nw_peach_tx_hist(char *buf, size_t cap);
void nw_peach_tx_hist(char *buf, size_t cap)
{
	unsigned total = peach_tx_hist_seq;
	unsigned count = total < 4u ? total : 4u;
	size_t off = 0;

	if (!buf || !cap)
		return;
	buf[0] = '\0';
	for (unsigned i = 0; i < count && off < cap; i++) {
		unsigned idx = (total - count + i) % 4u;
		const struct peach_tx_hist_entry *e = &peach_tx_hist[idx];

		off += snprintf(buf + off, cap - off,
				"%s#%u:d=%u,p=%04x,l=%u,da=%02x:%02x",
				i ? " " : "", e->seq, e->desc, e->proto, e->len,
				e->da0, e->da5);
	}
}

int ath12k_wifi7_dp_tx(struct ath12k_pdev_dp *dp_pdev, struct ath12k_link_vif *arvif,
""")
    source = replace_once(source, '\tu32 iova_mask = dp->hw_params->iova_mask;\n', r'''	u32 iova_mask = dp->hw_params->iova_mask;
	const bool peach = ab->hif.bus == ATH12K_BUS_PCI &&
			   ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID;
''')
    source = replace_once(source,
        '\tring_selector = dp->hw_params->hw_ops->get_ring_selector(skb);\n',
        r'''	/* Only TCL0 has reliably completed traffic on Peach. The station
	 * still sets the per-frame access category in its descriptor.
	 */
	ring_selector = peach && ahvif->vif->type == NL80211_IFTYPE_STATION ? 0 :
		dp->hw_params->hw_ops->get_ring_selector(skb);
''')
    source = replace_once(source, '\tif (iova_mask &&\n\t    (unsigned long)skb->data & iova_mask) {\n', r'''	if (peach) {
		ret = ath12k_dp_peach_align_payload(skb);
		if (ret)
			goto fail_remove_tx_buf;
		hdr = (void *)skb->data;
	} else if (iova_mask && (unsigned long)skb->data & iova_mask) {
''')
    source = replace_once(source, '\t\tti.paddr = dma_map_single(dp->dev, skb_ext_desc->data,\n',
        r'''		if (peach) {
			ret = ath12k_dp_peach_align_payload(skb_ext_desc);
			if (ret)
				goto fail_free_ext_skb;
		}
		ti.paddr = dma_map_single(dp->dev, skb_ext_desc->data,
''')
    source = replace_once(source, '\thal_ring_id = tx_ring->tcl_data_ring.ring_id;\n', r'''	if (peach && skb->protocol == cpu_to_be16(ETH_P_PAE))
		ath12k_info(ab, "dp: Peach EAPOL tx frame=%u dma-mod=%u desc-mod=%u ext=%u\n",
			    skb->len,
			    (u32)skb_cb->paddr & (ATH12K_PCIE_MAX_PAYLOAD_SIZE - 1),
			    (u32)ti.paddr & (ATH12K_PCIE_MAX_PAYLOAD_SIZE - 1),
			    msdu_ext_desc);

	hal_ring_id = tx_ring->tcl_data_ring.ring_id;
''')
    source = replace_once(source, '\tdp->device_stats.tx_enqueued[ti.ring_id]++;\n', r"""	dp->device_stats.tx_enqueued[ti.ring_id]++;
	if (peach) {
		static atomic_t tx_any = ATOMIC_INIT(0);
		int n = atomic_inc_return(&tx_any);
		const u8 *da = (ti.encap_type == HAL_TCL_ENCAP_TYPE_ETHERNET) ? skb->data : hdr->addr1;
		unsigned slot = ((unsigned)(n - 1)) % 4u;

		peach_tx_hist[slot].seq = (u32)n;
		peach_tx_hist[slot].desc = ti.desc_id;
		peach_tx_hist[slot].len = skb->len;
		peach_tx_hist[slot].proto = ntohs(skb->protocol);
		peach_tx_hist[slot].da0 = (da && skb->len >= 10) ? da[0] : 0;
		peach_tx_hist[slot].da5 = (da && skb->len >= 10) ? da[5] : 0;
		peach_tx_hist[slot].pa = (u64)ti.paddr;
		peach_tx_hist_seq = (u32)n;

		if (n <= 16)
			ath12k_info(ab, "wifi: Peach tx #%d desc=%u p=%04x len=%u r=%u enc=%u ext=%u b=%u ast=%u/%u f0=%x meta=%x pa=%llx\n",
				    n, ti.desc_id, ntohs(skb->protocol), skb->len, ti.ring_id,
				    ti.encap_type, msdu_ext_desc, ti.bank_id, ti.bss_ast_idx,
				    ti.bss_ast_hash, ti.flags0, ti.meta_data_flags,
				    (unsigned long long)ti.paddr);
	}
	if (peach && skb->protocol == cpu_to_be16(ETH_P_IP)) {
		static atomic_t submitted = ATOMIC_INIT(0);

		if (atomic_inc_return(&submitted) <= 20)
			ath12k_info(ab, "dp: Peach IPv4 queued desc=%u bytes=%u ring=%u\n",
				    ti.desc_id, skb->len, ti.ring_id);
	}
""")
    source = replace_once(source, '\t\tdp->device_stats.tqm_rel_reason[rel_status]++;\n', r"""		dp->device_stats.tqm_rel_reason[rel_status]++;
		if (ab->hif.bus == ATH12K_BUS_PCI && ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID) {
			static atomic_t txc_any = ATOMIC_INIT(0);
			int n = atomic_inc_return(&txc_any);

			if (n <= 16)
				ath12k_info(ab, "wifi: Peach txc #%d desc=%u p=%04x src=%u rsn=%u cnt=%u\n",
					    n, tx_desc->desc_id,
					    desc_params.skb ? ntohs(desc_params.skb->protocol) : 0,
					    buf_rel_source, rel_status,
					    le32_get_bits(tx_status->info1, HAL_WBM_COMPL_TX_INFO1_TRANSMIT_COUNT));
		}
		if (desc_params.skb && desc_params.skb->protocol == cpu_to_be16(ETH_P_IP) &&
		    ab->hif.bus == ATH12K_BUS_PCI && ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID) {
			static atomic_t completed = ATOMIC_INIT(0);

			if (atomic_inc_return(&completed) <= 20)
				ath12k_info(ab, "dp: Peach IPv4 completed desc=%u source=%u reason=%u count=%u\n",
					    tx_desc->desc_id, buf_rel_source, rel_status,
					    le32_get_bits(tx_status->info1, HAL_WBM_COMPL_TX_INFO1_TRANSMIT_COUNT));
		}
""")
    write_source(wifi7_path, source)


def stage_device_tables(path):
    common_path = path / 'dp.c'
    source = replace_once(common_path.read_text(), '#include "peer.h"\n',
        '#include "peer.h"\n#include "pci.h"\n')
    anchor = '\tret = ath12k_dp_cc_desc_init(ab);\n\tif (ret) {\n\t\tath12k_warn(ab, "HW CC desc init failed %d", ret);\n\t\tgoto free;\n\t}\n'
    source = replace_once(source, anchor, anchor + r'''
	/* Peach's DMA arena is mapped cacheable in XNU. Publish the secondary
	 * descriptor tables to WBM after populating them.
	 */
	if (ab->hif.bus == ATH12K_BUS_PCI && ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID) {
		for (i = 0; i < dp->num_spt_pages; i++)
			dma_sync_single_for_device(ab->dev, dp->spt_info[i].paddr,
						   ATH12K_PAGE_SIZE, DMA_TO_DEVICE);
		ath12k_info(ab, "wifi: Peach DMA published %u cookie table pages\n", dp->num_spt_pages);
	}
''')
    write_source(common_path, source)

    hal_path = path / 'wifi7/hal.c'
    source = replace_once(hal_path.read_text(), '#include "../hif.h"\n',
        '#include "../hif.h"\n#include "../pci.h"\n')
    anchor = '\tval = u32_encode_bits(reg_scatter_buf_sz, HAL_WBM_SCATTER_BUFFER_SIZE) |\n'
    source = replace_once(source, anchor, r'''	/* Include the link to the next buffer before starting the idle list. */
	if (ab->hif.bus == ATH12K_BUS_PCI && ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID) {
		for (i = 0; i < nsbufs; i++)
			dma_sync_single_for_device(ab->dev, sbuf[i].paddr,
						   HAL_WBM_IDLE_SCATTER_BUF_SIZE_MAX, DMA_TO_DEVICE);
		ath12k_info(ab, "wifi: Peach DMA published %u idle-list buffers\n", nsbufs);
	}

''' + anchor)
    write_source(hal_path, source)


def stage_station_queue_reports(path):
    source = replace_once(path.read_text(), '#include "dp_cmn.h"\n',
        '#include "dp_cmn.h"\n#include "hif.h"\n#include "wifi7/hal.h"\n')
    anchor = 'static void receive_report(void) {\n'
    source = replace_once(source, anchor, r'''static void peach_station_queue_report(const struct nw_wifi_status *state, u64 now)
{
  static const u64 offsets_ms[4] = { 500, 2500, 7000, 14000 };
  static u64 up_at;
  static unsigned samples;
  if (state->state != NW_STA_UP) {
    up_at = 0;
    samples = 0;
    return;
  }
  if (!up_at)
    up_at = now;
  if (samples >= 4 || now < up_at + offsets_ms[samples])
    return;

  struct ath12k_base *ab = ath12k_ah_to_ar(g_hw->priv, 0)->ab;
  if (ab->hif.bus != ATH12K_BUS_PCI || ath12k_pci_priv(ab)->dev_id != PEACH_DEVICE_ID)
    return;

  struct ath12k_dp *dp = ath12k_ab_to_dp(ab);
  struct ath12k_pci *ab_pci = ath12k_pci_priv(ab);
  ++samples;

  u32 mhi_st = ab->mem ? ioread32(ab->mem + 0x48u) : 0xffffffffu;
  u32 mhi_ct = ab->mem ? ioread32(ab->mem + 0x38u) : 0xffffffffu;
  u32 bhi_ee = ab->mem ? ioread32(ab->mem + 0x128u) : 0xffffffffu;
  u32 bhi_st = ab->mem ? ioread32(ab->mem + 0x12cu) : 0xffffffffu;
  u32 bhi_er = ab->mem ? ioread32(ab->mem + 0x130u) : 0xffffffffu;
  u32 soc_wk = ab->mem ? ioread32(ab->mem + 0x3004u) : 0xffffffffu;
  u32 win_rd = (ab->mem && ab_pci) ? ioread32(ab->mem + ab_pci->window_reg_addr) : 0xffffffffu;
  if (samples == 1 && mhi_st != 0xffffffffu) {
    u32 bank0 = ath12k_hif_read32(ab, HAL_TCL_SW_CONFIG_BANK_ADDR);
    lx_log(6, "wifi: Peach bank0=%08x", bank0);
  }
  u32 pcmd = 0xffffffffu, pdev = 0xffffffffu, plnk = 0xffffffffu;
  u32 pdev2 = 0xffffffffu, aer_ue = 0xffffffffu, aer_ce = 0xffffffffu;
  if (nw_board && nw_board->cfg_read) {
    nw_board->cfg_read(0x04, 4, &pcmd);
    nw_board->cfg_read(0x80000008, 4, &pdev);
    nw_board->cfg_read(0x80000010, 4, &plnk);
    nw_board->cfg_read(0x80000028, 4, &pdev2);
    nw_board->cfg_read(0x104, 4, &aer_ue);
    nw_board->cfg_read(0x110, 4, &aer_ce);
  }
  lx_log(6, "wifi: Peach hw sample=%u mhi=%08x/%08x ee=%08x bhi=%08x/%08x wk=%08x win=%08x/%08x",
    samples, mhi_st, mhi_ct, bhi_ee, bhi_st, bhi_er, soc_wk, win_rd,
    ab_pci ? ab_pci->register_window : 0u);
  lx_log(6, "wifi: Peach pci sample=%u cmd=%08x dev=%08x lnk=%08x dev2=%08x aer=%08x/%08x",
    samples, pcmd, pdev, plnk, pdev2, aer_ue, aer_ce);

  bool ring0_stalled = false;
  for (unsigned int i = 0; i < ab->hw_params->max_tx_ring; ++i) {
    const struct dp_tx_ring *tx = &dp->tx_ring[i];
    struct hal_srng *source = &ab->hal.srng_list[tx->tcl_data_ring.ring_id];
    struct hal_srng *completion = &ab->hal.srng_list[tx->tcl_comp_ring.ring_id];

    spin_lock_bh(&source->lock);
    ath12k_hal_srng_access_begin(ab, source);
    const u32 host_head = source->u.src_ring.hp;
    const u32 device_tail = source->u.src_ring.cached_tp;
    spin_unlock_bh(&source->lock);

    spin_lock_bh(&completion->lock);
    ath12k_hal_srng_access_begin(ab, completion);
    const u32 device_head = completion->u.dst_ring.cached_hp;
    const u32 host_tail = completion->u.dst_ring.tp;
    spin_unlock_bh(&completion->lock);

    const u32 source_head_reg = source->hwreg_base[HAL_SRNG_REG_GRP_R2];
    const u32 completion_head_reg = completion->hwreg_base[HAL_SRNG_REG_GRP_R2];
    const u32 source_hw_head = ath12k_hif_read32(ab, source_head_reg);
    const u32 source_hw_tail = ath12k_hif_read32(ab, source_head_reg + HAL_TCL1_RING_TP_OFFSET);
    const u32 completion_hw_head = ath12k_hif_read32(ab, completion_head_reg);
    const u32 completion_hw_tail = ath12k_hif_read32(ab, completion_head_reg +
      HAL_REO1_RING_TP - HAL_REO1_RING_HP);
    if (i == 0 && (host_head != device_tail || host_head != device_head || source_hw_head == 0xffffffffu))
      ring0_stalled = true;

    lx_log(6, "wifi: Peach queues sample=%u ring=%u submit=%u/%u complete=%u/%u",
      samples, i, host_head, device_tail, device_head, host_tail);
    lx_log(6, "wifi: Peach MMIO queues sample=%u ring=%u submit=%u/%u complete=%u/%u",
      samples, i, source_hw_head, source_hw_tail, completion_hw_head, completion_hw_tail);

    if (i == 0 && source_hw_head == 0xffffffffu && mhi_st != 0xffffffffu && ab->mem) {
      u32 wk_ro = ioread32(ab->mem + 0x3004u);
      u32 win_ro = ab_pci ? ioread32(ab->mem + ab_pci->window_reg_addr) : 0xffffffffu;
      lx_log(6, "wifi: Peach mmio-ro sample=%u wk=%08x win=%08x",
        samples, wk_ro, win_ro);
    }
  }

  char buf[240];
  nw_wifi_tx_reasons(buf, sizeof(buf));
  lx_log(6, "wifi: Peach txr sample=%u %s", samples, buf);
  nw_wifi_ring_state(buf, sizeof(buf));
  lx_log(6, "wifi: Peach rings sample=%u %s", samples, buf);
  nw_wifi_rx_state(buf, sizeof(buf));
  lx_log(6, "wifi: Peach rxs sample=%u %s", samples, buf);
  if (ring0_stalled && samples >= 1 && samples <= 4) {
    static const int stat_types[4] = { 1, 6, 8, 5 };
    extern unsigned int peach_htt_t2h_count;
    extern unsigned int peach_htt_t2h_last;
    extern unsigned int peach_htt_ext_stats_count;
    lx_log(6, "wifi: Peach htt sample=%u t2h=%u last=%u ext=%u",
      samples, peach_htt_t2h_count, peach_htt_t2h_last, peach_htt_ext_stats_count);
    for (int p = 1; p <= 4; ++p) {
      struct ath12k_ce_pipe *pipe = &ab->ce.ce_pipe[p];
      u32 s_sw = 0, s_wr = 0, s_hp = 0, s_tp = 0;
      u32 s_hw_hp = 0xffffffffu, s_hw_tp = 0xffffffffu;
      u32 d_hp = 0, d_tp = 0, st_sw = 0, st_hp = 0, st_tp = 0;
      if (pipe->src_ring) {
        struct hal_srng *s = &ab->hal.srng_list[pipe->src_ring->hal_ring_id];
        spin_lock_bh(&s->lock);
        ath12k_hal_srng_access_begin(ab, s);
        s_sw = pipe->src_ring->sw_index;
        s_wr = pipe->src_ring->write_index;
        s_hp = s->u.src_ring.hp;
        s_tp = s->u.src_ring.cached_tp;
        spin_unlock_bh(&s->lock);
        const u32 reg = s->hwreg_base[HAL_SRNG_REG_GRP_R2];
        s_hw_hp = ath12k_hif_read32(ab, reg);
        s_hw_tp = ath12k_hif_read32(ab, reg + 4u);
      }
      if (pipe->dest_ring) {
        struct hal_srng *s = &ab->hal.srng_list[pipe->dest_ring->hal_ring_id];
        spin_lock_bh(&s->lock);
        ath12k_hal_srng_access_begin(ab, s);
        d_hp = s->u.src_ring.hp;
        d_tp = s->u.src_ring.cached_tp;
        spin_unlock_bh(&s->lock);
      }
      if (pipe->status_ring) {
        struct hal_srng *s = &ab->hal.srng_list[pipe->status_ring->hal_ring_id];
        spin_lock_bh(&s->lock);
        ath12k_hal_srng_access_begin(ab, s);
        st_sw = pipe->status_ring->sw_index;
        st_hp = s->u.dst_ring.cached_hp;
        st_tp = s->u.dst_ring.tp;
        spin_unlock_bh(&s->lock);
      }
      lx_log(6, "wifi: Peach ce%d sample=%u src=%u/%u/%u/%u mmio=%u/%u dst=%u/%u st=%u/%u/%u",
        p, samples, s_sw, s_wr, s_hp, s_tp, s_hw_hp, s_hw_tp, d_hp, d_tp, st_sw, st_hp, st_tp);
    }
    {
      u32 ec = ab->mem ? ioread32(ab->mem + 0x130u) : 0xffffffffu;
      u32 ed1 = ab->mem ? ioread32(ab->mem + 0x134u) : 0xffffffffu;
      u32 ed2 = ab->mem ? ioread32(ab->mem + 0x138u) : 0xffffffffu;
      u32 ed3 = ab->mem ? ioread32(ab->mem + 0x13cu) : 0xffffffffu;
      u32 q6c = ath12k_hif_read32(ab, PCIE_Q6_COOKIE_ADDR);
      u32 wsw = ath12k_hif_read32(ab, WLAON_WARM_SW_ENTRY);
      u32 pwr = ath12k_hif_read32(ab, 0x01f8002cu);
      u32 rst_sh = ath12k_hif_read32(ab, 0x01f80608u);
      u32 rst = ath12k_hif_read32(ab, WLAON_SOC_RESET_CAUSE_REG);
      lx_log(6, "wifi: Peach q6dbg sample=%u ec=%08x dbg=%08x/%08x/%08x cookie=%08x warm=%08x pwr=%08x rst=%08x/%08x",
        samples, ec, ed1, ed2, ed3, q6c, wsw, pwr, rst_sh, rst);
    }
    {
      u32 scr0 = ath12k_hif_read32(ab, 0x01e04040u);
      u32 scr1 = ath12k_hif_read32(ab, 0x01e04044u);
      u32 scr2 = ath12k_hif_read32(ab, 0x01e04048u);
      u32 tcl_lpm = ath12k_hif_read32(ab, 0x00a44914u);
      u32 tcl0_misc = ath12k_hif_read32(ab, 0x00a44928u);
      u32 wbm_misc = ath12k_hif_read32(ab, 0x00a3407cu);
      u32 wbm_lpm = ath12k_hif_read32(ab, 0x00a35418u);
      u32 ce4s_misc = ath12k_hif_read32(ab, 0x01b88010u);
      u32 ce1s_hp = ath12k_hif_read32(ab, 0x01b82400u);
      u32 ce1s_tp = ath12k_hif_read32(ab, 0x01b82404u);
      u32 ce2s_hp = ath12k_hif_read32(ab, 0x01b84400u);
      u32 ce2s_tp = ath12k_hif_read32(ab, 0x01b84404u);
      u32 ce3d_hp = ath12k_hif_read32(ab, 0x01b87400u);
      u32 ce3d_tp = ath12k_hif_read32(ab, 0x01b87404u);
      u32 ce4d_hp = ath12k_hif_read32(ab, 0x01b89400u);
      u32 ce4d_tp = ath12k_hif_read32(ab, 0x01b89404u);
      lx_log(6, "wifi: Peach hwst sample=%u scr=%08x/%08x/%08x tcl=%08x/%08x wbm=%08x/%08x ce4m=%08x",
        samples, scr0, scr1, scr2, tcl_lpm, tcl0_misc, wbm_misc, wbm_lpm, ce4s_misc);
      lx_log(6, "wifi: Peach cetgt sample=%u ce1s=%u/%u ce2s=%u/%u ce3d=%u/%u ce4d=%u/%u",
        samples, ce1s_hp, ce1s_tp, ce2s_hp, ce2s_tp, ce3d_hp, ce3d_tp, ce4d_hp, ce4d_tp);
      u32 gxi_err = ath12k_hif_read32(ab, 0x01b98014u);
      u32 gxi_stat = ath12k_hif_read32(ab, 0x01b98018u);
      u32 gxi_wdog = ath12k_hif_read32(ab, 0x01b9802cu);
      u32 ce_idle = ath12k_hif_read32(ab, 0x01b980a8u);
      u32 gxi_b0 = ath12k_hif_read32(ab, 0x01b980b0u);
      u32 gxi_b1 = ath12k_hif_read32(ab, 0x01b980b4u);
      u32 gxi_b2 = ath12k_hif_read32(ab, 0x01b980b8u);
      u32 gxi_b3 = ath12k_hif_read32(ab, 0x01b980bcu);
      u32 gxi_b4 = ath12k_hif_read32(ab, 0x01b980c0u);
      u32 ce4_st = ath12k_hif_read32(ab, 0x01b8800cu);
      u32 ce4_is = ath12k_hif_read32(ab, 0x01b8805cu);
      u32 pcie_sr_hi = ath12k_hif_read32(ab, 0x01e03214u);
      u32 pcie_sr_lo = ath12k_hif_read32(ab, 0x01e03218u);
      u32 pcie_dbg_hi = ath12k_hif_read32(ab, 0x01e03280u);
      u32 pcie_dbg_lo = ath12k_hif_read32(ab, 0x01e03284u);
      lx_log(6, "wifi: Peach gxi sample=%u err=%08x/%08x wdog=%08x idle=%08x ce4=%08x/%08x",
        samples, gxi_err, gxi_stat, gxi_wdog, ce_idle, ce4_st, ce4_is);
      lx_log(6, "wifi: Peach gxib sample=%u b=%08x/%08x/%08x/%08x/%08x sr=%08x/%08x dbg=%08x/%08x",
        samples, gxi_b0, gxi_b1, gxi_b2, gxi_b3, gxi_b4, pcie_sr_hi, pcie_sr_lo, pcie_dbg_hi, pcie_dbg_lo);
      u32 w_ppc = ath12k_hif_read32(ab, 0x01f806bcu);
      u32 w_intr = ath12k_hif_read32(ab, 0x01f80700u);
      u32 w_dbg0 = ath12k_hif_read32(ab, 0x01f80720u);
      u32 w_dbg1 = ath12k_hif_read32(ab, 0x01f80724u);
      u32 p_wrap = ath12k_hif_read32(ab, 0x01e04058u);
      lx_log(6, "wifi: Peach wlaon2 sample=%u ppc=%08x intr=%08x dbg=%08x/%08x wrap=%08x",
        samples, w_ppc, w_intr, w_dbg0, w_dbg1, p_wrap);
    }
    {
      static bool diag_tail_dumped = false;
      if (!diag_tail_dumped) {
        diag_tail_dumped = true;
        size_t nw_wifi_diag_tail_read(unsigned age, u32 *seq, size_t offset, u8 *out, size_t capacity);
        static const char hx[] = "0123456789abcdef";
        u32 dseq = 0;
        u8 raw[48];
        char hex[97];
        size_t total = 0;
        for (;;) {
          size_t n = nw_wifi_diag_tail_read(0u, &dseq, total, raw, sizeof(raw));
          if (!n) break;
          total += n;
        }
        size_t off = total > 384u ? ((total - 384u) & ~(size_t)3u) : 0u;
        while (off < total) {
          size_t n = nw_wifi_diag_tail_read(0u, &dseq, off, raw, sizeof(raw));
          if (!n) break;
          for (size_t k = 0; k < n; ++k) {
            hex[2 * k] = hx[raw[k] >> 4];
            hex[2 * k + 1] = hx[raw[k] & 0xf];
          }
          hex[2 * n] = '\0';
          lx_log(6, "wifi: Peach diag_tail seq=%u off=%u bytes=%s", dseq, (unsigned)off, hex);
          off += n;
        }
      }
    }
    {
      static bool stall_detail_dumped = false;
      if (!stall_detail_dumped) {
        stall_detail_dumped = true;
        void nw_peach_tx_hist(char *buf, size_t cap);
        nw_peach_tx_hist(buf, sizeof(buf));
        lx_log(6, "wifi: Peach tx_last %s", buf);
        struct hal_srng *s0 = &ab->hal.srng_list[dp->tx_ring[0].tcl_data_ring.ring_id];
        u32 tp0 = s0->ring_size ? (s0->u.src_ring.cached_tp % s0->ring_size) : 0u;
        if (s0->ring_base_vaddr && tp0 + 8u <= s0->ring_size) {
          u32 *d = s0->ring_base_vaddr + tp0;
          lx_log(6, "wifi: Peach tcl0_desc tp=%u w=%08x/%08x/%08x/%08x/%08x/%08x/%08x/%08x",
            tp0, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
        }
        if (s0->ring_base_vaddr && s0->ring_size >= 8u) {
          u32 prev = (tp0 + s0->ring_size - 8u) % s0->ring_size;
          u32 *d = s0->ring_base_vaddr + prev;
          lx_log(6, "wifi: Peach tcl0_prev idx=%u w=%08x/%08x/%08x/%08x/%08x/%08x/%08x/%08x",
            prev, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
        }
        lx_log(6, "wifi: Peach tcl0_base pa=%08x", (u32)s0->ring_base_paddr);
        for (unsigned c = 0; c < 9u; ++c) {
          u32 cb = 0x01b80000u + c * 0x2000u;
          u32 sb = ath12k_hif_read32(ab, cb);
          u32 sis = ath12k_hif_read32(ab, cb + 0x5cu);
          u32 db = ath12k_hif_read32(ab, cb + 0x1000u);
          u32 dis = ath12k_hif_read32(ab, cb + 0x10b4u);
          lx_log(6, "wifi: Peach ce_base c=%u sb=%08x sis=%08x db=%08x dis=%08x",
            c, sb, sis, db, dis);
        }
      }
    }
    {
      struct hal_srng *wi = &ab->hal.srng_list[dp->wbm_idle_ring.ring_id];
      struct hal_srng *rs = &ab->hal.srng_list[dp->reo_status_ring.ring_id];
      u32 wi_hp = 0, wi_tp = 0, rs_hp = 0, rs_tp = 0;
      spin_lock_bh(&wi->lock);
      ath12k_hal_srng_access_begin(ab, wi);
      wi_hp = wi->u.src_ring.hp;
      wi_tp = wi->u.src_ring.cached_tp;
      spin_unlock_bh(&wi->lock);
      spin_lock_bh(&rs->lock);
      ath12k_hal_srng_access_begin(ab, rs);
      rs_hp = rs->u.dst_ring.cached_hp;
      rs_tp = rs->u.dst_ring.tp;
      spin_unlock_bh(&rs->lock);
      lx_log(6, "wifi: Peach aux sample=%u idle=%u/%u reost=%u/%u",
        samples, wi_hp, wi_tp, rs_hp, rs_tp);
    }
    void nw_wifi_htt_stats(int type);
    nw_wifi_htt_stats(stat_types[samples - 1]);
  }
}

''' + anchor)
    anchor = '    char link[128]; nw_wifi_link_state(link, sizeof(link));\n'
    source = replace_once(source, anchor, anchor + r'''    struct nw_wifi_status state;
    nw_wifi_status_get(&state);
    peach_station_queue_report(&state, lx_now_ms());
''')
    write_source(path, source)


def stage_link_phy(module):
    abi_path = module / 'include/nw_abi.h'
    abi = abi_path.read_text()
    abi = replace_once(abi, 'struct nw_wifi_status {', r'''enum nw_wifi_phy_mode {
  NW_WIFI_PHY_UNKNOWN, NW_WIFI_PHY_11A, NW_WIFI_PHY_11B, NW_WIFI_PHY_11G,
  NW_WIFI_PHY_11N, NW_WIFI_PHY_11AC, NW_WIFI_PHY_11AX,
};
struct nw_wifi_status {''')
    abi = replace_once(abi, 'uint8_t ssid[32]; uint32_t freq_mhz; int8_t signal_dbm; uint8_t mac[6];',
        'uint8_t ssid[32]; uint8_t phy_caps; uint32_t freq_mhz; int8_t signal_dbm; uint8_t mac[6]; uint8_t phy_mode;')
    write_source(abi_path, abi)

    api_path = module / 'src/nw_mainline.h'
    api = replace_once(api_path.read_text(), 'void nw_mainline_rate_update(',
        'void nw_mainline_phy_update(unsigned mode);\nvoid nw_mainline_rate_update(')
    write_source(api_path, api)

    main_path = module / 'src/nw_mainline.c'
    main = replace_once(main_path.read_text(), 'static void ready(struct net_device *dev) {', r'''static u8 station_phy_caps(struct wiphy *wiphy)
{
  u8 caps = 0;
  for (unsigned int i = 0; i < NUM_NL80211_BANDS; ++i) {
    const struct ieee80211_supported_band *band = wiphy->bands[i];
    if (!band)
      continue;
    if (i == NL80211_BAND_2GHZ)
      caps |= BIT(NW_WIFI_PHY_11B) | BIT(NW_WIFI_PHY_11G);
    if (i == NL80211_BAND_5GHZ)
      caps |= BIT(NW_WIFI_PHY_11A);
    if (band->ht_cap.ht_supported)
      caps |= BIT(NW_WIFI_PHY_11N);
    if (band->vht_cap.vht_supported)
      caps |= BIT(NW_WIFI_PHY_11AC);
    if (ieee80211_get_he_iftype_cap(band, NL80211_IFTYPE_STATION))
      caps |= BIT(NW_WIFI_PHY_11AX);
  }
  return caps;
}

static void ready(struct net_device *dev) {''')
    main = replace_once(main, '  status.channels = ieee80211_get_num_supported_channels(dev->ieee80211_ptr->wiphy);',
        '  status.channels = ieee80211_get_num_supported_channels(dev->ieee80211_ptr->wiphy);\n'
        '  status.phy_caps = station_phy_caps(dev->ieee80211_ptr->wiphy);')
    main = replace_once(main, '  status.tx_rate_100kbps = 0;\n',
        '  status.phy_mode = NW_WIFI_PHY_UNKNOWN;\n  status.tx_rate_100kbps = 0;\n')
    main = replace_once(main, 'void nw_mainline_rate_update(', r'''void nw_mainline_phy_update(unsigned mode)
{
  lx_shared_spin_lock(&boundary_lock);
  if (status.state >= NW_STA_AUTH && status.state <= NW_STA_UP)
    status.phy_mode = mode;
  lx_shared_spin_unlock(&boundary_lock);
}
void nw_mainline_rate_update(''')
    write_source(main_path, main)

    mac_path = module / 'out/ath12k-src/mac.c'
    mac = replace_once(mac_path.read_text(), '#include "pci.h"\n',
        '#include "pci.h"\n#include "nw_abi.h"\n#include "nw_mainline.h"\n')
    anchor = 'static void ath12k_bss_assoc(struct ath12k *ar,\n'
    mac = replace_once(mac, anchor, r'''static enum nw_wifi_phy_mode ath12k_station_phy(enum wmi_phy_mode mode)
{
	if (mode == MODE_11A)
		return NW_WIFI_PHY_11A;
	if (mode == MODE_11B)
		return NW_WIFI_PHY_11B;
	if (mode == MODE_11G || mode == MODE_11GONLY)
		return NW_WIFI_PHY_11G;
	if (mode >= MODE_11NA_HT20 && mode <= MODE_11NG_HT40)
		return NW_WIFI_PHY_11N;
	if (mode >= MODE_11AC_VHT20 && mode <= MODE_11AC_VHT160)
		return NW_WIFI_PHY_11AC;
	if (mode >= MODE_11AX_HE20 && mode <= MODE_11AX_HE80_2G)
		return NW_WIFI_PHY_11AX;
	return NW_WIFI_PHY_UNKNOWN;
}

''' + anchor)
    start = mac.index(anchor)
    end = mac.index('\nstatic void ath12k_bss_disassoc(', start)
    assoc = replace_once(mac[start:end], '\tarvif->is_up = true;\n', r'''	arvif->is_up = true;
	if (ar->ab->hif.bus == ATH12K_BUS_PCI &&
	    ath12k_pci_priv(ar->ab)->dev_id == PEACH_DEVICE_ID &&
	    !ieee80211_vif_is_mld(vif)) {
		/* Apply the normal awake state after the vdev is up. The Peach
		 * port defers the STA power-save setup during vdev creation.
		 */
		int ps_ret = ath12k_wmi_pdev_set_ps_mode(ar, arvif->vdev_id,
						   WMI_STA_PS_MODE_DISABLED);
		ath12k_info(ar->ab, "mac: Peach station power-save disabled rc=%d\n", ps_ret);
		nw_mainline_phy_update(ath12k_station_phy(peer_arg->peer_phymode));
		ath12k_info(ar->ab, "mac: Peach associated PHY %s mode=%u\n",
			    ath12k_mac_phymode_str(peer_arg->peer_phymode), peer_arg->peer_phymode);
	}
''')
    mac = mac[:start] + assoc + mac[end:]
    reg_anchor = ('\t\tif (ath12k_wmi_supports_6ghz_cc_ext(ar) &&\n'
                  '\t\t    arvif->ahvif->vdev_type == WMI_VDEV_TYPE_STA) {')
    mac = replace_once(mac, reg_anchor, r'''		/* Authorization changes only the 6 GHz client power-mode rules.
		 * The board keeps its current regulatory domain for lower bands.
		 */
		if (ab->hif.bus == ATH12K_BUS_PCI &&
		    ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID &&
		    arvif->ahvif->vdev_type == WMI_VDEV_TYPE_STA &&
		    ar->freq_range.end_freq && ar->freq_range.end_freq < MHZ_TO_KHZ(5925)) {
			ath12k_info(ab, "mac: Peach 6 GHz station rules outside PHY range ending at %u MHz\n",
				    KHZ_TO_MHZ(ar->freq_range.end_freq));
		} else ''' + reg_anchor.lstrip('\t'))
    scan_flag = """	if (ah->num_radio == 1 &&
	    wiphy->bands[NL80211_BAND_2GHZ] &&
	    wiphy->bands[NL80211_BAND_5GHZ] &&
	    wiphy->bands[NL80211_BAND_6GHZ])
		ieee80211_hw_set(hw, SINGLE_SCAN_ON_ALL_BANDS);"""
    mac = replace_once(mac, scan_flag, """	if (ab->hif.bus == ATH12K_BUS_PCI &&
	    ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID) {
		ath12k_info(ab, "mac: Peach uses separate passive 5 GHz channels\\n");
	} else """ + scan_flag.lstrip('\t'))
    write_source(mac_path, mac)


def stage_wmi(path):
    source = path.read_text()
    start = source.index('int ath12k_wmi_cmd_send(struct ath12k_wmi_pdev *wmi,')
    end = source.index('\nstatic int ath12k_pull_svc_ready_ext(', start)
    old = source[start:end]
    patch = replace_once(old, '\tint ret = -EOPNOTSUPP;\n', '\tstatic u32 last_submitted;\n\tint ret = -EOPNOTSUPP;\n')
    patch = replace_once(patch, r'''
	if (ret == -EAGAIN)
		ath12k_warn(wmi_ab->ab, "wmi command %d timeout\n", cmd_id);
''', r'''
	if (!ret)
		last_submitted = cmd_id;
	else if (ret == -EAGAIN)
		ath12k_warn(wmi_ab->ab, "wmi command %d timeout after %u\n",
			    cmd_id, last_submitted);
''')
    source = source[:start] + patch + source[end:]
    source = replace_once(source, '#include "p2p.h"\n', '#include "p2p.h"\n#include "pci.h"\n')
    source = replace_once(source, '\tcmd->notify_scan_events = cpu_to_le32(arg->notify_scan_events);\n', r'''	cmd->notify_scan_events = cpu_to_le32(arg->notify_scan_events);
	if (ar->ab->hif.bus == ATH12K_BUS_PCI &&
	    ath12k_pci_priv(ar->ab)->dev_id == PEACH_DEVICE_ID) {
		/* WMI_SCAN_DBS_POLICY_FORCE_NONDBS selects the configured RX MAC. */
		const u32 force_non_dbs = 1;

		cmd->scan_ctrl_flags_ext = cpu_to_le32(force_non_dbs);
		ath12k_info(ar->ab, "wmi: Peach single-MAC scan channels=%u\n",
			    arg->num_chan);
	}
''')
    start = source.index('int ath12k_wmi_mgmt_send(struct ath12k_link_vif *arvif,')
    end = source.index('\nint ath12k_wmi_send_stats_request_cmd(', start)
    mgmt = source[start:end]
    layout = r'''
/*
 * The Peach vendor WMI ABI extends the fixed management TX header with
 * TX flags and an optional peer RSSI. It carries the TX parameter TLV
 * even when tx_params_valid is clear.
 */
struct peach_wmi_mgmt_send_cmd {
	struct wmi_mgmt_send_cmd base;
	__le32 tx_flags;
	__le32 peer_rssi;
} __packed;

'''
    mgmt = replace_once(mgmt, '\tstruct ath12k_base *ab = ar->ab;\n', r'''	struct ath12k_base *ab = ar->ab;
	const bool peach = ab->hif.bus == ATH12K_BUS_PCI &&
			   ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID;
	const size_t header_len = peach ? sizeof(struct peach_wmi_mgmt_send_cmd) : sizeof(*cmd);
''')
    mgmt = replace_once(mgmt,
        '\tlen = sizeof(*cmd) + sizeof(*frame_tlv) + buf_len_aligned;\n',
        '\tlen = header_len + sizeof(*frame_tlv) + buf_len_aligned;\n')
    mgmt = replace_once(mgmt, 'len += cmd_len + TLV_HDR_SIZE', 'len += TLV_HDR_SIZE')
    mgmt = replace_once(mgmt, '\tskb = ath12k_wmi_alloc_skb(wmi->wmi_ab, len);\n',
        '\tif (peach || link_agnostic)\n\t\tlen += cmd_len;\n\n'
        '\tskb = ath12k_wmi_alloc_skb(wmi->wmi_ab, len);\n')
    mgmt = replace_once(mgmt, 'sizeof(*cmd));\n\tcmd->vdev_id', 'header_len);\n\tcmd->vdev_id')
    mgmt = replace_once(mgmt, 'skb->data + sizeof(*cmd));', 'skb->data + header_len);')
    mgmt = replace_once(mgmt, r'''
	if (!link_agnostic)
		goto send;

	ptr = skb->data + sizeof(*cmd) + sizeof(*frame_tlv) + buf_len_aligned;

	tlv = ptr;

	/* Tx params not used currently */
	tlv->header = ath12k_wmi_tlv_cmd_hdr(WMI_TAG_TX_SEND_PARAMS, cmd_len);
	ptr += cmd_len;
''', r'''
	ptr = frame_tlv->value + buf_len_aligned;
	if (peach || link_agnostic) {
		tlv = ptr;
		tlv->header = ath12k_wmi_tlv_cmd_hdr(WMI_TAG_TX_SEND_PARAMS, cmd_len);
		ptr += cmd_len;
	}
	if (!link_agnostic)
		goto send;
''')
    mgmt = replace_once(mgmt, 'send:\n\tret = ath12k_wmi_cmd_send', r'''send:
	if (peach && (ieee80211_is_auth(hdr->frame_control) ||
		      ieee80211_is_assoc_req(hdr->frame_control) ||
		      ieee80211_is_reassoc_req(hdr->frame_control)))
		ath12k_info(ab, "wmi: Peach mgmt tx id=%u frame=%u inline=%u freq=%u dma-align=%u\n",
			    buf_id, frame->len, buf_len, le32_to_cpu(cmd->chanfreq),
			    le32_to_cpu(cmd->paddr_lo) & (ATH12K_PCIE_MAX_PAYLOAD_SIZE - 1));
	ret = ath12k_wmi_cmd_send''')
    source = source[:start] + layout.lstrip('\n') + mgmt + source[end:]
    completion = '\twmi_process_mgmt_tx_comp(ar, le32_to_cpu(tx_compl_param.desc_id),\n'
    source = replace_once(source, completion, r'''	if (ab->hif.bus == ATH12K_BUS_PCI && ath12k_pci_priv(ab)->dev_id == PEACH_DEVICE_ID)
		ath12k_info(ab, "wmi: Peach mgmt done id=%u status=%u ppdu=%u ack-rssi=%d\n",
		    le32_to_cpu(tx_compl_param.desc_id), le32_to_cpu(tx_compl_param.status),
		    le32_to_cpu(tx_compl_param.ppdu_id), (s32)le32_to_cpu(tx_compl_param.ack_rssi));
''' + completion)
    source = replace_once(source, r'''static struct {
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
}''', r'''static struct {
	u16 length;
	u8 data[2048];
} nw_diag_packets[16];
static unsigned nw_diag_count;

static struct {
	u16 length;
	u32 seq;
	u8 data[2048];
} nw_diag_tail[4];
static unsigned nw_diag_tail_seq;

size_t nw_wifi_diag_read(unsigned packet, size_t offset, u8 *out, size_t capacity)
{
	if (packet >= nw_diag_count || offset >= nw_diag_packets[packet].length)
		return 0;
	size_t count = min_t(size_t, capacity,
			     nw_diag_packets[packet].length - offset);
	memcpy(out, nw_diag_packets[packet].data + offset, count);
	return count;
}

size_t nw_wifi_diag_tail_read(unsigned age, u32 *seq, size_t offset, u8 *out, size_t capacity)
{
	if (age >= ARRAY_SIZE(nw_diag_tail) || age >= nw_diag_tail_seq)
		return 0;
	unsigned slot = (nw_diag_tail_seq - 1u - age) % ARRAY_SIZE(nw_diag_tail);
	if (seq)
		*seq = nw_diag_tail[slot].seq;
	if (offset >= nw_diag_tail[slot].length)
		return 0;
	size_t count = min_t(size_t, capacity, nw_diag_tail[slot].length - offset);
	memcpy(out, nw_diag_tail[slot].data + offset, count);
	return count;
}

static void
ath12k_wmi_diag_event(struct ath12k_base *ab, struct sk_buff *skb)
{
	trace_ath12k_wmi_diag(ab, skb->data, skb->len);
	if (skb->len && skb->len <= sizeof(nw_diag_tail[0].data)) {
		unsigned slot = nw_diag_tail_seq % ARRAY_SIZE(nw_diag_tail);
		memcpy(nw_diag_tail[slot].data, skb->data, skb->len);
		nw_diag_tail[slot].length = skb->len;
		nw_diag_tail[slot].seq = nw_diag_tail_seq;
		nw_diag_tail_seq++;
	}
	if (nw_diag_count >= ARRAY_SIZE(nw_diag_packets) ||
	    !skb->len || skb->len > sizeof(nw_diag_packets[0].data))
		return;
	memcpy(nw_diag_packets[nw_diag_count].data, skb->data, skb->len);
	nw_diag_packets[nw_diag_count].length = skb->len;
	nw_diag_count++;
}''')
    write_source(path, source)



def stage_passive_scan(path):
    header = path / 'ieee80211_i.h'
    source = header.read_text()
    source = replace_once(source, '\tenum nl80211_band hw_scan_band;\n',
        '\tenum nl80211_band hw_scan_band;\n\tu32 hw_scan_5ghz_index;\n')
    write_source(header, source)

    scan = path / 'scan.c'
    source = scan.read_text()
    source = replace_once(source, '\t\tlocal->hw_scan_band = 0;\n',
        '\t\tlocal->hw_scan_band = 0;\n\t\tlocal->hw_scan_5ghz_index = 0;\n')
    anchor = """	if (ieee80211_hw_check(&local->hw, SINGLE_SCAN_ON_ALL_BANDS)) {
		local->hw_scan_req->req.n_channels = req->n_channels;"""
    source = replace_once(source, anchor, """	const bool single_scan = ieee80211_hw_check(&local->hw, SINGLE_SCAN_ON_ALL_BANDS);
	const bool split_5ghz = !single_scan && !req->n_ssids;

	/* Peach receives 5 GHz beacons when the firmware tunes one channel
	 * per command. Hold the cfg80211 request open across those commands
	 * so Settings gets both bands in one completion.
	 */
	while (split_5ghz && local->hw_scan_5ghz_index < req->n_channels) {
		struct ieee80211_channel *chan = req->channels[local->hw_scan_5ghz_index++];

		if (chan->band != NL80211_BAND_5GHZ)
			continue;
		local->hw_scan_req->req.channels[0] = chan;
		local->hw_scan_req->req.n_channels = 1;
		bands_used = BIT(NL80211_BAND_5GHZ);
		goto prepare_ies;
	}

	if (single_scan) {
		local->hw_scan_req->req.n_channels = req->n_channels;""")
    anchor = """				if (req->channels[i]->band !=
				    local->hw_scan_band)"""
    source = replace_once(source, anchor, """				if (req->channels[i]->band != local->hw_scan_band ||
				    (split_5ghz && local->hw_scan_band == NL80211_BAND_5GHZ))""")
    pos = source.index('\tieee80211_prepare_scan_chandef(&chandef);', source.index('const bool split_5ghz'))
    source = source[:pos] + 'prepare_ies:\n' + source[pos:]
    write_source(scan, source)


def stage_htt_diag(path):
    source = replace_once(path.read_text(),
        'void ath12k_dp_htt_htc_t2h_msg_handler(struct ath12k_base *ab,\n',
        'unsigned int peach_htt_t2h_count;\n'
        'unsigned int peach_htt_t2h_last;\n'
        'unsigned int peach_htt_ext_stats_count;\n\n'
        'void ath12k_dp_htt_htc_t2h_msg_handler(struct ath12k_base *ab,\n')
    source = replace_once(source,
        '\ttype = le32_get_bits(resp->version_msg.version, HTT_T2H_MSG_TYPE);\n',
        '\ttype = le32_get_bits(resp->version_msg.version, HTT_T2H_MSG_TYPE);\n'
        '\tpeach_htt_t2h_count++;\n'
        '\tpeach_htt_t2h_last = type;\n')
    source = replace_once(source,
        '\tcase HTT_T2H_MSG_TYPE_EXT_STATS_CONF:\n',
        '\tcase HTT_T2H_MSG_TYPE_EXT_STATS_CONF:\n'
        '\t\tpeach_htt_ext_stats_count++;\n')
    write_source(path, source)


if __name__ == '__main__':
    mode, target = sys.argv[1:]
    path = Path(target)
    if mode == 'source':
        stage_rings(path / 'dp_rx.c')
        stage_filters(path / 'wifi7/dp_rx.c')
        stage_data_dma(path)
        stage_device_tables(path)
        stage_htt_diag(path / 'dp_htt.c')
        stage_station_queue_reports(path.parent.parent / 'src/nw_wifi.c')
        stage_mgmt_dma(path / 'mac.c')
        stage_link_phy(path.parent.parent)
        stage_wmi(path / 'wmi.c')
        stage_passive_scan(path.parent / 'mac80211')
    elif mode == 'builder':
        anchor = 'python3 /mnt/d/unixnu/.build/host-inputs/work-bh547/patch_ath12k_peach.py "$MOD"\n'
        line = 'python3 -B /mnt/d/unixnu/.build/host-inputs/work-bh547/history/stage-peach-station-rx.py source "$MOD/out/ath12k-src"\n'
        sys.stdout.write(replace_once(path.read_text(), anchor, anchor + line))
    else:
        raise ValueError('Expected station source or isolated archive builder')
