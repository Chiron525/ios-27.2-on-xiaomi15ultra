#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Compile the live Mav25 request and QRTR handlers with host transport shims."""

import os
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
baseband = root / 'baseband'
source = (baseband / 'coachz_baseband.cpp').read_text()


def at_top_level(start, end, text=source):
    match = re.search(r'^' + start + r'.*?' + end, text, re.M | re.S)
    if match is None:
        raise ValueError(f'Production definition missing: {start}')
    return match.group()


# The production entry points use XNU IOKit callbacks. Extract complete definitions
# so the host executable runs the driver logic with no kernel headers or device.
parts = [at_top_level(r'struct ' + name + r' \{', r'\};') for name in ('bb_sim_read', 'bb_qmi_event', 'bb_diag_buffer')]
parts.append(at_top_level(r'static constexpr unsigned BB_RAD_DOMAIN_HISTORY_COUNT ', r'static_assert\(CBQ_NAS_POOL_SUBS == 2u\);'))
parts.extend(at_top_level(r'static [^\n;]*\b' + name + r'\b', r';') for name in (
    'bb_pdp_dad', 'bb_dad_5561_tx', 'bb_dad_log_count', 'bb_wds_diag_events',
    'bb_nas_merge_events', 'bb_nas_config_requests', 'bb_nas_status_events',
    'bb_nas_rat_requests', 'BB_NAS_RAT_DIAG_LIMIT',
    'BB_PDP_UNSUPPORTED_IOCTL_SLOTS', 'BB_PDP_IOCTL_LOG_CAPACITY', 'BB_DIAG_LOG_CAPACITY', 'BB_WDS_CALL_LOG_CAPACITY', 'BB_WDS_CALL_TAG_CAPACITY',
    'BB_WDS_CALL_DIAG_LIMIT', 'bb_diag_text', 'bb_diag_log', 'bb_wds_call_log', 'bb_sim_identity',
    'bb_act_known', 'bb_sim_reads',
    'BB_SVC_DMS', 'bb_dms_get_replies', 'BB_QMI_TAIL_ENTRIES', 'BB_QMI_TOP_CAPACITY',
    'bb_qmi_log', 'bb_qmi_log_len', 'bb_qmi_tops', 'bb_qmi_top_replace_next',
    'bb_qmi_tail', 'bb_qmi_tail_head', 'bb_modem_seen', 'bb_qmi_tail_text',
    'bb_wds_call_reqs',
    'bb_appender_sel_mask', 'bb_appender_en', 'bb_wds_diag_reqs',
))
parts.append(at_top_level(r'static_assert\(BB_DIAG_LOG_CAPACITY ', r'COACHZ_BB_QMI_LOG_CAPACITY\);'))
pdp = (baseband / 'coachz_bb_pdp.cpp').read_text()
parts.extend(at_top_level(start, end, pdp) for start, end in (
    (r'struct bb_pdp_if \{', r'^\};'),
    (r'static IOLock \*bb_pdp_lock', r';'),
    (r'static uint32_t bb_pdp_initialized', r';'),
    (r'static constexpr int BB_PDP_MIN_MTU', r';'),
    (r'static constexpr int BB_PDP_MAX_MTU', r';'),
    (r'struct bb_pdp_unsupported_ioctls \{', r'^\};'),
    (r'static bb_pdp_unsupported_ioctls bb_pdp_ioctl_stats', r';'),
    (r'static void bb_pdp_note_unsupported_ioctl\(', r'^\}'),
    (r'static void bb_fmt_pdp_ioctls\(', r'^\}'),
    (r'static errno_t bb_pdp_ioctl\(', r'^\}'),
))
parts.append(at_top_level(r'\[\[clang::noinline\]\] void bb_diag_buffer::append\(', r'^\}'))
parts.extend(at_top_level(r'(?:\[\[[^\n]+?\]\] )?(?:static|extern "C") [^\n;]*\b' + name + r'\([^;{]*\n\{', r'^\}')
             for name in (
    'bb_diag_take', 'bb_fmt_tlv_tags', 'bb_radio_count', 'bb_radio_read_service',
    'bb_radio_sys_info', 'bb_radio_n33_queued', 'bb_fmt_radio_sub', 'bb_log_uim_map', 'bb_wds_call_message',
    'bb_dms_mode', 'bb_log_wds_request', 'bb_log_wds_response', 'bb_log_control_response',
    'bb_fmt_qmi_top', 'bb_fmt_qmi_token', 'bb_fmt_qmi_tail', 'bb_qmi_log_append',
    'bb_pdp_active', 'bb_pdp_push_dad', 'bb_pdp_notify_ipv6_dad', 'bb_pdp_note',
    'bb_push_local_reply', 'bb_note_qmi_rx', 'bb_mav25_appender', 'coachz_baseband_get_qmi_log',
    'bb_log_nas_request', 'bb_nas_status', 'bb_activation_indicate',
    'bb_sim_answer', 'bb_local_reply', 'bb_mav25_request', 'bb_nas_rx', 'coachz_baseband_qrtr',
    'bb_nas_reset', 'coachz_baseband_new_server', 'coachz_baseband_del_server',
))

with tempfile.TemporaryDirectory(prefix='qcom-mav25-production-') as scratch:
    work = Path(scratch)
    (work / 'mav25_production.inc').write_text('\n\n'.join(parts) + '\n')
    binary = work / 'mav25_production'
    subprocess.run([
        'clang++', '-std=c++17', '-g', '-Wall', '-Wextra', '-Werror',
        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer',
        '-DCBD_SM8750_DATA=1', '-I', str(baseband), '-I', str(work),
        str(root / 'tests/coachz_bb_mav25_production_test.cpp'), '-o', str(binary),
    ], check=True)
    subprocess.run([str(binary)], check=True, env={
        **os.environ,
        'ASAN_OPTIONS': 'detect_leaks=1:halt_on_error=1',
        'UBSAN_OPTIONS': 'halt_on_error=1',
    })
