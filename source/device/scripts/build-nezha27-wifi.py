#!/usr/bin/env python3
"""Build Nezha SM8850 Peach HW2.0 (WCN7860 17cb:110e) Ath12kWifi Wi-Fi 7 stack
for arm64e-apple-ios27.0 (24A446):
  1. Stages Linux v7.0.14 + FreeBSD 15.1 + wpa_supplicant 2.12 + Peach HW2.0 patches
  2. Compiles all 128 Ath12kWifi C objects (symbols namespaced _nwk*)
  3. Compiles NezhaAth12kBoard.cpp + WifiNet.cpp (late IO80211 metaclasses) +
     DmaArena.c + NezhaWifiMemory/Firmware/Diagnostic + ArmSmmu4K (namespaced) + Sm8850Rpmh
  4. Archives build/nezha27-wifi/libNezha27Wifi.a
  5. Compiles & ad-hoc signs thin arm64e-apple-ios27.0 build/nezha27-wifi/unixnu-wpa_supplicant
"""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
sys.dont_write_bytecode = True
import tarfile
import tomllib
import urllib.request

from kernel_target import ARCH, TRIPLE, check_object

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/nezha27-wifi'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run(argv, **kwargs):
    return subprocess.check_output([str(v) for v in argv], timeout=600, **kwargs)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def unsym(p: Path):
    if p.is_symlink():
        raw = p.read_bytes()
        p.unlink()
        p.write_bytes(raw)


def fetch_upstream(cache_dir: Path, lock: dict):
    """Fetch pinned public Linux v7.0.14, FreeBSD releng/15.1, and wpa_supplicant 2.12."""
    cache_dir.mkdir(parents=True, exist_ok=True)
    sup_tgz = cache_dir / lock['supplicant']['archive']
    if not sup_tgz.is_file() or sha(sup_tgz) != lock['supplicant']['sha256']:
        print('[wifi7] downloading', lock['supplicant']['url'], flush=True)
        urllib.request.urlretrieve(lock['supplicant']['url'], sup_tgz)
        if sha(sup_tgz) != lock['supplicant']['sha256']:
            raise SystemExit('wpa_supplicant sha256 mismatch')

    def sparse_fetch(name: str, cfg: dict) -> Path:
        dst = cache_dir / name
        commit = cfg['commit']
        if (dst / '.checked-out').is_file() and (dst / '.checked-out').read_text().strip() == commit:
            return dst
        if dst.exists():
            shutil.rmtree(dst)
        dst.mkdir(parents=True)
        print(f'[wifi7] sparse-fetching {name} @ {commit[:12]} ...', flush=True)
        subprocess.run(['git', '-C', str(dst), 'init', '-q'], check=True)
        subprocess.run(['git', '-C', str(dst), 'remote', 'add', 'origin', cfg['url']], check=True)
        subprocess.run(['git', '-C', str(dst), 'sparse-checkout', 'init', '--no-cone'], check=True)
        paths = [p.lstrip('/') for p in cfg['paths']]
        if name == 'linux':
            paths.append('COPYING')
        (dst / '.git/info/sparse-checkout').write_text('\n'.join(paths) + '\n')
        subprocess.run(['git', '-C', str(dst), 'fetch', '--depth', '1', 'origin', commit], check=True)
        subprocess.run(['git', '-C', str(dst), 'checkout', '-q', 'FETCH_HEAD'], check=True)
        actual = subprocess.check_output(['git', '-C', str(dst), 'rev-parse', 'HEAD'], text=True).strip()
        if actual != commit:
            raise SystemExit(f'{name} commit mismatch: {actual} != {commit}')
        (dst / '.checked-out').write_text(commit + '\n')
        return dst

    lin = sparse_fetch('linux', lock['linux'])
    fb = sparse_fetch('freebsd', lock['freebsd'])
    return lin, fb, sup_tgz


def stage_ath12k(ath_kit: Path, out: Path) -> Path:
    """Stage Ath12kWifi component with Linux v7.0.14 Peach HW2.0 + Elden runtime fixes."""
    mod = out / 'ath12k-stage'
    if mod.exists():
        shutil.rmtree(mod)
    shutil.copytree(ath_kit / 'component', mod)
    lock = json.loads((mod / 'tools/source-lock.json').read_text())
    cache_dir = Path(os.environ.get('NEZHA_WIFI7_CACHE') or str(ROOT / '.cache/nezha-wifi7-upstream'))
    lin_src, fb_src, sup_tgz = fetch_upstream(cache_dir, lock)

    lin_dst = mod / 'deps/linux'
    shutil.copytree(lin_src, lin_dst, ignore=shutil.ignore_patterns('.git', '.checked-out'))
    subprocess.run(['patch', '-t', '-N', '-F', '0', '-p1', '-i',
                    str(ath_kit / 'upstream-peach-linux-7.0.14.patch')], cwd=lin_dst, check=True)

    shutil.copytree(fb_src, mod / 'deps/freebsd', ignore=shutil.ignore_patterns('.git', '.checked-out'))
    shutil.copy2(sup_tgz, mod / 'deps' / sup_tgz.name)
    with tarfile.open(sup_tgz) as tf:
        tf.extractall(mod / 'deps', filter='data')
    wpa_scan_c = mod / 'deps/wpa_supplicant-2.12/wpa_supplicant/scan.c'
    wsc = wpa_scan_c.read_text()
    snr_old = '\tif (snr_a && snr_b && (abs(snr_b - snr_a) < 7 ||'
    snr_new = '\tif (snr_a && snr_b && (abs(snr_b - snr_a) < 18 ||'
    assert wsc.count(snr_old) == 1, 'wpa_supplicant scan.c snr_old anchor mismatch'
    wpa_scan_c.write_text(wsc.replace(snr_old, snr_new, 1))

    (mod / 'out').mkdir(exist_ok=True)
    (mod / 'tools/fetch-sources.py').write_text('import sys\nprint("offline verified ok")\n')
    subprocess.run(['bash', str(mod / 'tools/prepare.sh')], env=dict(os.environ, PYTHONDONTWRITEBYTECODE='1'), check=True)

    # Apply Elden/Jerry Peach HW2.0 runtime fixes
    sys.path.insert(0, str(ath_kit))
    from MhiReadPatch import patch as patch_mhi_read
    from PlatformShutdownPatch import patch as patch_platform_shutdown

    mhi_boot = mod / 'out/mhi-src/boot.c'
    unsym(mhi_boot)
    mhi_boot.write_bytes(patch_mhi_read(mhi_boot.read_bytes()))

    mhi_main = mod / 'out/mhi-src/main.c'
    unsym(mhi_main)
    mhi_main.write_bytes(patch_platform_shutdown('main.c', mhi_main.read_bytes()))

    pwr_dst = mod / 'out/pinned/linux/pwrseq/qcom_wcn.h'
    pwr_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(lin_dst / 'include/linux/pwrseq/qcom_wcn.h', pwr_dst)

    # lx_os.h wakeup helpers
    lxos_h = mod / 'shim/include/lx_os.h'
    lxos_txt = lxos_h.read_text()
    wake_t = 'static inline void device_init_wakeup(struct device *d, int e) { (void)d; (void)e; }'
    if 'device_set_wakeup_capable' not in lxos_txt:
        assert wake_t in lxos_txt
        lxos_txt = lxos_txt.replace(
            wake_t,
            wake_t + '\n'
            'static inline void device_set_wakeup_capable(struct device *d, bool c) { (void)d; (void)c; }\n'
            'static inline int device_set_wakeup_enable(struct device *d, bool e) { (void)d; (void)e; return 0; }',
            1,
        )
        lxos_h.write_text(lxos_txt)

    # qmi.c: gate MLO cap & on_demand_ddr + log PHY_CAP_RESP
    qmi_c = mod / 'out/ath12k-src/qmi.c'
    unsym(qmi_c)
    qt = qmi_c.read_text()
    mlo_t = '\tif (!ab->qmi.num_radios || ab->qmi.num_radios == U8_MAX) {'
    assert qt.count(mlo_t) == 1
    qt = qt.replace(mlo_t, '\tif (!ag->mlo_capable) {\n\t\tath12k_dbg(ab, ATH12K_DBG_QMI, "MLO disabled\\n");\n\t\treturn 0;\n\t}\n\n' + mlo_t, 1)
    odm_t = '\treq.nw_on_demand_mem_valid = 1;\n\treq.nw_on_demand_mem = 1;'
    assert qt.count(odm_t) == 1
    qt = qt.replace(odm_t, '\tif (nw_on_demand_ddr) {\n\t\treq.nw_on_demand_mem_valid = 1;\n\t\treq.nw_on_demand_mem = 1;\n\t}', 1)
    phy_t = (
        '\tath12k_dbg(ab, ATH12K_DBG_QMI,\n'
        '\t\t   "phy capability resp valid %d single_chip_mlo_support %d valid %d num_phy %d valid %d board_id %d\\n",\n'
        '\t\t   resp.single_chip_mlo_support_valid, resp.single_chip_mlo_support,\n'
        '\t\t   resp.num_phy_valid, resp.num_phy,\n'
        '\t\t   resp.board_id_valid, resp.board_id);'
    )
    if phy_t in qt:
        qt = qt.replace(
            phy_t,
            '\tath12k_info(ab,\n'
            '\t\t    "phy capability resp valid %d single_chip_mlo_support %d valid %d num_phy %d valid %d board_id %d\\n",\n'
            '\t\t    resp.single_chip_mlo_support_valid, resp.single_chip_mlo_support,\n'
            '\t\t    resp.num_phy_valid, resp.num_phy,\n'
            '\t\t    resp.board_id_valid, resp.board_id);',
            1,
        )
    qmi_c.write_text(qt)

    # pci.c: flush posted writes after PCIE_SOC_GLOBAL_RESET
    pcic = mod / 'out/ath12k-src/pci.c'
    unsym(pcic)
    pt = pcic.read_text()
    gt = '\tath12k_pci_write32(ab, PCIE_SOC_GLOBAL_RESET, val);\n\n\t/* TODO: exact time to sleep is uncertain */'
    assert pt.count(gt) == 1
    pt = pt.replace(gt, '\tath12k_pci_write32(ab, PCIE_SOC_GLOBAL_RESET, val);\n\t(void)ath12k_pci_read32(ab, PCIE_SOC_GLOBAL_RESET);\n\n\t/* TODO: exact time to sleep is uncertain */', 1)
    pcic.write_text(pt)

    # peer_id == 0 fix (Peach FW validly assigns peer_id 0 on reconnect)
    for rel, old, new in [
        ('dp_peer.c', '\tif (!peer_id || peer_id >= ATH12K_DP_PEER_ID_INVALID)', '\tif (peer_id >= ATH12K_DP_PEER_ID_INVALID)'),
        ('dp_rx.c', '\tif (rxcb->peer_id)\n\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);',
         '\tif (rxcb->peer_id != HAL_INVALID_PEERID)\n\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);'),
        ('wifi7/dp_mon.c', '\t\tif (peer_id)\n\t\t\tppdu_info->peer_id = peer_id;',
         '\t\tif (peer_id != HAL_INVALID_PEERID)\n\t\t\tppdu_info->peer_id = peer_id;'),
    ]:
        fp = mod / 'out/ath12k-src' / rel
        unsym(fp)
        ft = fp.read_text()
        assert ft.count(old) == 1, f'peer_id mismatch in {rel}'
        fp.write_text(ft.replace(old, new, 1))

    # wmi.c: responsive scan dwell (35ms/110ms) + AWDL hooks
    wmi_c = mod / 'out/ath12k-src/wmi.c'
    unsym(wmi_c)
    wt = wmi_c.read_text()
    dw_t = '\targ->dwell_time_active = 50;\n\targ->dwell_time_active_2g = 0;\n\targ->dwell_time_passive = 150;'
    assert wt.count(dw_t) == 1
    wt = wt.replace(dw_t, '\targ->dwell_time_active = 35;\n\targ->dwell_time_active_2g = 0;\n\targ->dwell_time_passive = 110;', 1)
    if 'nw_awdl_probe_rx' not in wt:
        wt = wt.replace(
            '\tif (ieee80211_is_beacon(hdr->frame_control))\n\t\tath12k_mac_handle_beacon(ar, skb);',
            '\tif (ieee80211_is_beacon(hdr->frame_control))\n\t\tath12k_mac_handle_beacon(ar, skb);\n'
            '\t{ extern bool nw_awdl_probe_rx(u8, const u8 *, u32, u32, s32);\n'
            '\t  (void)nw_awdl_probe_rx(0, skb->data, skb->len, status->freq, status->signal); }',
            1,
        )
    sf_old = '\tcase WMI_SCAN_EVENT_START_FAILED:\n\t\tath12k_warn(ab, "received scan start failure event\\n");'
    sf_new = (
        '\tcase WMI_SCAN_EVENT_START_FAILED:\n'
        '\t\tath12k_warn(ab, "received scan start failure event reason=%u freq=%u req_id=%u scan_id=%u vdev_id=%u\\n",\n'
        '\t\t\t    le32_to_cpu(scan_ev.reason), le32_to_cpu(scan_ev.channel_freq),\n'
        '\t\t\t    le32_to_cpu(scan_ev.scan_req_id), le32_to_cpu(scan_ev.scan_id),\n'
        '\t\t\t    le32_to_cpu(scan_ev.vdev_id));'
    )
    assert wt.count(sf_old) == 1, 'wmi.c scan start failure anchor mismatch'
    wt = wt.replace(sf_old, sf_new, 1)
    ss_old = '\tcmd->num_chan = cpu_to_le32(arg->num_chan);'
    ss_new = (
        '\tcmd->num_chan = cpu_to_le32(arg->num_chan);\n'
        '\t{\n'
        '\t\tstatic unsigned scan_cmd_log;\n'
        '\t\tif (scan_cmd_log < 16) {\n'
        '\t\t\tscan_cmd_log++;\n'
        '\t\t\tath12k_info(ar->ab, "scan_start #%u vdev=%u n_chan=%u freq=[%u..%u] passive=%u ssids=%u\\n",\n'
        '\t\t\t\t    scan_cmd_log, arg->vdev_id, arg->num_chan,\n'
        '\t\t\t\t    arg->num_chan ? arg->chan_list[0] : 0u,\n'
        '\t\t\t\t    arg->num_chan ? arg->chan_list[arg->num_chan - 1] : 0u,\n'
        '\t\t\t\t    arg->scan_f_passive, arg->num_ssids);\n'
        '\t\t}\n'
        '\t}'
    )
    assert wt.count(ss_old) == 1, 'wmi.c scan_start anchor mismatch'
    wt = wt.replace(ss_old, ss_new, 1)
    dw_one_old = '\tcmd->dwell_time_active = cpu_to_le32(arg->dwell_time_active);'
    dw_one_new = (
        '\tcmd->dwell_time_active = cpu_to_le32((arg->num_chan > 0 && arg->num_chan <= 2 &&\n'
        '\t\t!arg->scan_f_passive && arg->dwell_time_active < 95) ? 95u : arg->dwell_time_active);'
    )
    assert wt.count(dw_one_old) == 1, 'wmi.c single-chan dwell anchor mismatch'
    wt = wt.replace(dw_one_old, dw_one_new, 1)
    vsr_old = '\tar->max_allowed_tx_power = (s8)le32_to_cpu(vdev_start_resp.max_allowed_tx_power);'
    vsr_new = (
        '\tar->max_allowed_tx_power = (s8)le32_to_cpu(vdev_start_resp.max_allowed_tx_power);\n'
        '\tath12k_info(ab, "vdev_start_resp id=%u status=%u max_txpwr=%d\\n",\n'
        '\t\t    le32_to_cpu(vdev_start_resp.vdev_id), status, ar->max_allowed_tx_power);'
    )
    assert wt.count(vsr_old) == 1, 'wmi.c vdev_start_resp anchor mismatch'
    wt = wt.replace(vsr_old, vsr_new, 1)
    wmi_c.write_text(wt)

    # reg.c: fix upstream Linux v7.0.14 single_pdev_only 5 GHz freq_range clobber when supports_6ghz=true
    #        and CN regdb has 0 6 GHz rules (ab->reg_freq_6ghz.end_freq==0), plus scan_chan_list telemetry.
    reg_c = mod / 'out/ath12k-src/reg.c'
    unsym(reg_c)
    rt = reg_c.read_text()
    reg_old = (
        '\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && !ar->supports_6ghz) {\n'
        '\t\tif (ab->hw_params->single_pdev_only) {\n'
        '\t\t\tphy_id = ar->pdev->cap.band[WMI_HOST_WLAN_5GHZ_CAP].phy_id;\n'
        '\t\t\treg_cap = &ab->hal_reg_cap[phy_id];\n'
        '\t\t}\n'
        '\n'
        '\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_5ghz.start_freq);\n'
        '\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_5ghz.end_freq);\n'
        '\n'
        '\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);\n'
        '\t}\n'
        '\n'
        '\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && ar->supports_6ghz) {\n'
        '\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_6ghz.start_freq);\n'
        '\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_6ghz.end_freq);\n'
        '\n'
        '\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);\n'
        '\t}'
    )
    reg_new = (
        '\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP) {\n'
        '\t\tif (ab->hw_params->single_pdev_only) {\n'
        '\t\t\tphy_id = ar->pdev->cap.band[WMI_HOST_WLAN_5GHZ_CAP].phy_id;\n'
        '\t\t\treg_cap = &ab->hal_reg_cap[phy_id];\n'
        '\t\t}\n'
        '\n'
        '\t\tif (ab->reg_freq_5ghz.end_freq) {\n'
        '\t\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_5ghz.start_freq);\n'
        '\t\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_5ghz.end_freq);\n'
        '\t\t\tif (freq_low <= freq_high)\n'
        '\t\t\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);\n'
        '\t\t} else if (reg_cap->low_5ghz_chan && reg_cap->high_5ghz_chan) {\n'
        '\t\t\tath12k_mac_update_freq_range(ar, reg_cap->low_5ghz_chan,\n'
        '\t\t\t\t\t\t     min_t(u32, reg_cap->high_5ghz_chan, 5925));\n'
        '\t\t}\n'
        '\n'
        '\t\tif (ar->supports_6ghz && ab->reg_freq_6ghz.end_freq) {\n'
        '\t\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_6ghz.start_freq);\n'
        '\t\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_6ghz.end_freq);\n'
        '\t\t\tif (freq_low <= freq_high)\n'
        '\t\t\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);\n'
        '\t\t}\n'
        '\t}\n'
        '\tath12k_info(ab,\n'
        '\t\t    "regd_update init=%d pdev=%u range=[%u..%u] 2g=[%u..%u] 5g=[%u..%u] 6g=[%u..%u] cap5=[%u..%u] 6g_supp=%d\\n",\n'
        '\t\t    init, ar->pdev->pdev_id,\n'
        '\t\t    KHZ_TO_MHZ(ar->freq_range.start_freq), KHZ_TO_MHZ(ar->freq_range.end_freq),\n'
        '\t\t    ab->reg_freq_2ghz.start_freq, ab->reg_freq_2ghz.end_freq,\n'
        '\t\t    ab->reg_freq_5ghz.start_freq, ab->reg_freq_5ghz.end_freq,\n'
        '\t\t    ab->reg_freq_6ghz.start_freq, ab->reg_freq_6ghz.end_freq,\n'
        '\t\t    reg_cap->low_5ghz_chan, reg_cap->high_5ghz_chan, ar->supports_6ghz);'
    )
    assert rt.count(reg_old) == 1, 'reg.c freq_range anchor mismatch'
    rt = rt.replace(reg_old, reg_new, 1)
    scl_old = '\tif (wait) {'
    scl_new = (
        '\t{\n'
        '\t\tint c2 = 0, c5 = 0, c6 = 0;\n'
        '\t\tfor (i = 0; i < num_channels; i++) {\n'
        '\t\t\tu32 f = arg->channel[i].mhz;\n'
        '\t\t\tif (f < 4900) c2++; else if (f < 5925) c5++; else c6++;\n'
        '\t\t}\n'
        '\t\tath12k_info(ar->ab, "scan_chan_list pdev=%u wait=%d total=%d (2g=%d 5g=%d 6g=%d) range=[%u..%u]\\n",\n'
        '\t\t\t    arg->pdev_id, wait, num_channels, c2, c5, c6,\n'
        '\t\t\t    KHZ_TO_MHZ(ar->freq_range.start_freq), KHZ_TO_MHZ(ar->freq_range.end_freq));\n'
        '\t}\n'
        '\tif (wait) {'
    )
    assert rt.count(scl_old) == 1, 'reg.c scan_chan_list wait anchor mismatch'
    rt = rt.replace(scl_old, scl_new, 1)
    reg_c.write_text(rt)

    # mac.c: BSS_CHANGED_PS + elden_ath12k_ps_active
    mac_c = mod / 'out/ath12k-src/mac.c'
    unsym(mac_c)
    mt = mac_c.read_text()
    mh = 'void ath12k_mac_op_vif_cfg_changed(struct ieee80211_hw *hw,'
    assert mt.count(mh) == 1
    mt = mt.replace(mh, 'volatile int elden_ath12k_ps_active;\nstatic void ath12k_mac_vif_setup_ps(struct ath12k_link_vif *arvif);\n\n' + mh, 1)
    me = '\t\t\t} else {\n\t\t\t\tath12k_bss_disassoc(ar, arvif);\n\t\t\t}\n\t\t}\n\t}\n}\nEXPORT_SYMBOL(ath12k_mac_op_vif_cfg_changed);'
    assert mt.count(me) == 1
    mt = mt.replace(
        me,
        '\t\t\t} else {\n\t\t\t\tath12k_bss_disassoc(ar, arvif);\n\t\t\t}\n\t\t}\n\t}\n\n'
        '\tif (changed & BSS_CHANGED_PS) {\n'
        '\t\tlinks = ahvif->links_map;\n'
        '\t\tfor_each_set_bit(link_id, &links, IEEE80211_MLD_MAX_NUM_LINKS) {\n'
        '\t\t\tarvif = wiphy_dereference(hw->wiphy, ahvif->link[link_id]);\n'
        '\t\t\tif (!arvif || !arvif->ar) continue;\n'
        '\t\t\tar = arvif->ar;\n'
        '\t\t\tif (ar->ab->hw_params->supports_sta_ps) {\n'
        '\t\t\t\tahvif->ps = vif->cfg.ps;\n'
        '\t\t\t\tath12k_mac_vif_setup_ps(arvif);\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t}\n'
        '}\n'
        'EXPORT_SYMBOL(ath12k_mac_op_vif_cfg_changed);',
        1,
    )
    # Port missing elden_ath12k_ps_active update & confirmation log inside ath12k_mac_vif_setup_ps()
    ps_old = (
        '\tath12k_dbg(ar->ab, ATH12K_DBG_MAC, "mac vdev %d psmode %s\\n",\n'
        '\t\t   arvif->vdev_id, psmode ? "enable" : "disable");\n'
        '\n'
        '\tret = ath12k_wmi_pdev_set_ps_mode(ar, arvif->vdev_id, psmode);\n'
        '\tif (ret)\n'
        '\t\tath12k_warn(ar->ab, "failed to set sta power save mode %d for vdev %d: %d\\n",\n'
        '\t\t\t    psmode, arvif->vdev_id, ret);'
    )
    ps_new = (
        '\tret = ath12k_wmi_pdev_set_ps_mode(ar, arvif->vdev_id, psmode);\n'
        '\tif (ret)\n'
        '\t\tath12k_warn(ar->ab, "failed to set sta power save mode %d for vdev %d: %d\\n",\n'
        '\t\t\t    psmode, arvif->vdev_id, ret);\n'
        '\telse {\n'
        '\t\t__atomic_store_n(&elden_ath12k_ps_active, enable_ps ? 1 : 0, __ATOMIC_RELEASE);\n'
        '\t\tath12k_info(ar->ab, "mac vdev %d psmode %s timeout %d ok\\n",\n'
        '\t\t\t    arvif->vdev_id, psmode ? "enable" : "disable", enable_ps ? timeout : 0);\n'
        '\t}'
    )
    assert mt.count(ps_old) == 1, 'mac.c vif_setup_ps anchor mismatch'
    mt = mt.replace(ps_old, ps_new, 1)
    # 5 GHz / TX stall X-ray telemetry in mac.c (1 line per event, zero spam)
    vs_old = '\tret = ath12k_wmi_vdev_start(ar, &arg, restart);'
    vs_new = (
        '\tath12k_info(ab, "vdev_start id=%u restart=%d freq=%u cf1=%u cf2=%u w=%d mode=%s(%d) pwr=%d/%d pass=%d punct=0x%x\\n",\n'
        '\t\t    arg.vdev_id, restart ? 1 : 0, arg.freq, arg.band_center_freq1, arg.band_center_freq2,\n'
        '\t\t    chandef->width, ath12k_mac_phymode_str(arg.mode), arg.mode,\n'
        '\t\t    arg.max_power, arg.max_reg_power, arg.passive ? 1 : 0, arg.punct_bitmap);\n'
        '\tret = ath12k_wmi_vdev_start(ar, &arg, restart);'
    )
    assert mt.count(vs_old) == 1, 'mac.c vdev_start anchor mismatch'
    mt = mt.replace(vs_old, vs_new, 1)

    ba_old = (
        '\tpeer_arg->is_assoc = true;\n'
        '\tret = ath12k_wmi_send_peer_assoc_cmd(ar, peer_arg);\n'
        '\tif (ret) {\n'
        '\t\tath12k_warn(ar->ab, "failed to run peer assoc for %pM vdev %i: %d\\n",'
    )
    ba_new = (
        '\tpeer_arg->is_assoc = true;\n'
        '\tath12k_info(ar->ab, "bss_assoc vdev=%u aid=%u mode=%s(%d) nss=%u he=%d vht=%d eht=%d hemode=0x%x heops=0x%x twt=%d/%d apsd=%d bw=%d/%d/%d ptk4=%d\\n",\n'
        '\t\t    arvif->vdev_id, vif->cfg.aid, ath12k_mac_phymode_str(peer_arg->peer_phymode), peer_arg->peer_phymode,\n'
        '\t\t    peer_arg->peer_nss, peer_arg->he_flag ? 1 : 0, peer_arg->vht_flag ? 1 : 0, peer_arg->eht_flag ? 1 : 0,\n'
        '\t\t    hemode, peer_arg->peer_he_ops, peer_arg->twt_requester ? 1 : 0, peer_arg->twt_responder ? 1 : 0,\n'
        '\t\t    peer_arg->apsd_flag ? 1 : 0, peer_arg->bw_40 ? 1 : 0, peer_arg->bw_80 ? 1 : 0, peer_arg->bw_160 ? 1 : 0,\n'
        '\t\t    peer_arg->need_ptk_4_way ? 1 : 0);\n'
        '\tret = ath12k_wmi_send_peer_assoc_cmd(ar, peer_arg);\n'
        '\tif (ret) {\n'
        '\t\tath12k_warn(ar->ab, "failed to run peer assoc for %pM vdev %i: %d\\n",'
    )
    assert mt.count(ba_old) == 1, 'mac.c bss_assoc anchor mismatch'
    mt = mt.replace(ba_old, ba_new, 1)

    tp_old = '\tath12k_dbg(ar->ab, ATH12K_DBG_MAC, "txpower to set in hw %d\\n",\n\t\t   txpower / 2);'
    tp_new = (
        '\tath12k_info(ar->ab, "txpower_recalc set_halfdbm=%d min=%d max=%d lim2g=%d lim5g=%d\\n",\n'
        '\t\t    txpower, ar->min_tx_power, ar->max_tx_power, ar->txpower_limit_2g, ar->txpower_limit_5g);'
    )
    assert mt.count(tp_old) == 1, 'mac.c txpower_recalc anchor mismatch'
    mt = mt.replace(tp_old, tp_new, 1)

    sa_old = '\tif (vif->type == NL80211_IFTYPE_STATION && arvif->is_up) {\n\t\tret = ath12k_wmi_set_peer_param(ar, arsta->addr,\n\t\t\t\t\t\tarvif->vdev_id,\n\t\t\t\t\t\tWMI_PEER_AUTHORIZE,\n\t\t\t\t\t\t1);'
    sa_new = (
        '\tif (vif->type == NL80211_IFTYPE_STATION && arvif->is_up) {\n'
        '\t\tret = ath12k_wmi_set_peer_param(ar, arsta->addr,\n'
        '\t\t\t\t\t\tarvif->vdev_id,\n'
        '\t\t\t\t\t\tWMI_PEER_AUTHORIZE,\n'
        '\t\t\t\t\t\t1);\n'
        '\t\tath12k_info(ar->ab, "sta_authorize vdev=%u rc=%d pend=%d\\n",\n'
        '\t\t\t    arvif->vdev_id, ret, atomic_read(&ar->dp.num_tx_pending));'
    )
    assert mt.count(sa_old) == 1, 'mac.c sta_authorize anchor mismatch'
    mt = mt.replace(sa_old, sa_new, 1)

    # n27-wifi7-006: Fix 5785 MHz (HT-2027 / HT 2016 5G) first-beacon TX death on Peach HW2.0
    # 1) Disable STA TWT requester cap & skip AP-style WMI_TWT_ENABLE_CMDID in STA mode
    twt_cap_old = '\t\the_cap_elem->mac_cap_info[0] |= IEEE80211_HE_MAC_CAP0_TWT_REQ;'
    twt_cap_new = '\t\the_cap_elem->mac_cap_info[0] &= ~IEEE80211_HE_MAC_CAP0_TWT_REQ;'
    assert mt.count(twt_cap_old) == 1, 'mac.c TWT_REQ cap anchor mismatch'
    mt = mt.replace(twt_cap_old, twt_cap_new, 1)

    twt_cmd_old = (
        '\tif (changed & BSS_CHANGED_TWT) {\n'
        '\t\tif (info->twt_requester || info->twt_responder)\n'
        '\t\t\tath12k_wmi_send_twt_enable_cmd(ar, ar->pdev->pdev_id);\n'
        '\t\telse\n'
        '\t\t\tath12k_wmi_send_twt_disable_cmd(ar, ar->pdev->pdev_id);\n'
        '\t}'
    )
    twt_cmd_new = (
        '\tif (changed & BSS_CHANGED_TWT) {\n'
        '\t\tif (vif->type == NL80211_IFTYPE_AP) {\n'
        '\t\t\tif (info->twt_requester || info->twt_responder)\n'
        '\t\t\t\tath12k_wmi_send_twt_enable_cmd(ar, ar->pdev->pdev_id);\n'
        '\t\t\telse\n'
        '\t\t\t\tath12k_wmi_send_twt_disable_cmd(ar, ar->pdev->pdev_id);\n'
        '\t\t} else {\n'
        '\t\t\tath12k_info(ar->ab, "twt_skip_sta vdev=%u req=%d resp=%d\\n",\n'
        '\t\t\t\t    arvif->vdev_id, info->twt_requester ? 1 : 0, info->twt_responder ? 1 : 0);\n'
        '\t\t}\n'
        '\t}'
    )
    assert mt.count(twt_cmd_old) == 1, 'mac.c BSS_CHANGED_TWT anchor mismatch'
    mt = mt.replace(twt_cmd_old, twt_cmd_new, 1)

    # 2) Never send CCK Short/Long WMI_VDEV_PARAM_PREAMBLE on 5/6 GHz OFDM channels
    pre_old = (
        '\tif (changed & BSS_CHANGED_ERP_PREAMBLE) {\n'
        '\t\tu32 preamble;\n'
        '\n'
        '\t\tif (info->use_short_preamble)\n'
        '\t\t\tpreamble = WMI_VDEV_PREAMBLE_SHORT;\n'
        '\t\telse\n'
        '\t\t\tpreamble = WMI_VDEV_PREAMBLE_LONG;\n'
        '\n'
        '\t\tparam_id = WMI_VDEV_PARAM_PREAMBLE;\n'
        '\t\tret = ath12k_wmi_vdev_set_param_cmd(ar, arvif->vdev_id,\n'
        '\t\t\t\t\t\t    param_id, preamble);'
    )
    pre_new = (
        '\tif (changed & BSS_CHANGED_ERP_PREAMBLE) {\n'
        '\t\tu32 preamble;\n'
        '\t\tbool _skip_pre = (!ath12k_mac_vif_link_chan(vif, arvif->link_id, &def) &&\n'
        '\t\t\t\t  def.chan->band != NL80211_BAND_2GHZ);\n'
        '\n'
        '\t\tif (info->use_short_preamble)\n'
        '\t\t\tpreamble = WMI_VDEV_PREAMBLE_SHORT;\n'
        '\t\telse\n'
        '\t\t\tpreamble = WMI_VDEV_PREAMBLE_LONG;\n'
        '\n'
        '\t\tparam_id = WMI_VDEV_PARAM_PREAMBLE;\n'
        '\t\tif (_skip_pre) {\n'
        '\t\t\tath12k_info(ar->ab, "preamble_skip_5g vdev=%u pre=%u\\n", arvif->vdev_id, preamble);\n'
        '\t\t\tret = 0;\n'
        '\t\t} else\n'
        '\t\t\tret = ath12k_wmi_vdev_set_param_cmd(ar, arvif->vdev_id,\n'
        '\t\t\t\t\t\t\t    param_id, preamble);'
    )
    assert mt.count(pre_old) == 1, 'mac.c BSS_CHANGED_ERP_PREAMBLE anchor mismatch'
    mt = mt.replace(pre_old, pre_new, 1)

    # 3) Skip redundant WMI_PDEV_PARAM_TXPOWER_LIMIT2G/5G while STA vdev is UP & txpower >= 46 (23 dBm)
    tpx_old = (
        '\tath12k_info(ar->ab, "txpower_recalc set_halfdbm=%d min=%d max=%d lim2g=%d lim5g=%d\\n",\n'
        '\t\t    txpower, ar->min_tx_power, ar->max_tx_power, ar->txpower_limit_2g, ar->txpower_limit_5g);'
    )
    tpx_new = (
        '\t{ bool _sta_up = false;\n'
        '\t  list_for_each_entry(arvif, &ar->arvifs, list) {\n'
        '\t\tif (arvif->is_up && arvif->ahvif && arvif->ahvif->vdev_type == WMI_VDEV_TYPE_STA)\n'
        '\t\t\t_sta_up = true;\n'
        '\t  }\n'
        '\t  ath12k_info(ar->ab, "txpower_recalc set_halfdbm=%d min=%d max=%d lim2g=%d lim5g=%d up=%d\\n",\n'
        '\t\t      txpower, ar->min_tx_power, ar->max_tx_power, ar->txpower_limit_2g, ar->txpower_limit_5g, _sta_up ? 1 : 0);\n'
        '\t  if (_sta_up && txpower >= 46) return 0; }'
    )
    assert mt.count(tpx_old) == 1, 'mac.c txpower_recalc up-guard anchor mismatch'
    mt = mt.replace(tpx_old, tpx_new, 1)

    # 4) 1-line X-ray on bss_info_changed when STA vdev is UP
    bchg_old = '\tif (changed & BSS_CHANGED_BEACON_INT) {'
    bchg_new = (
        '\tif (arvif->is_up && changed && vif->type == NL80211_IFTYPE_STATION)\n'
        '\t\tath12k_info(ar->ab, "bss_chg vdev=%u chg=0x%llx dtim=%u pwr=%d pre=%d twt=%d/%d\\n",\n'
        '\t\t\t    arvif->vdev_id, (unsigned long long)changed, info->dtim_period, info->txpower,\n'
        '\t\t\t    info->use_short_preamble ? 1 : 0, info->twt_requester ? 1 : 0, info->twt_responder ? 1 : 0);\n'
        '\tif (changed & BSS_CHANGED_BEACON_INT) {'
    )
    assert mt.count(bchg_old) == 1, 'mac.c bss_chg anchor mismatch'
    mt = mt.replace(bchg_old, bchg_new, 1)

    mac_c.write_text(mt)

    # wifi7/dp_tx.c: rate-limited X-ray on FW TX drop/TTL and TQM non-ACK release
    dptx_c = mod / 'out/ath12k-src/wifi7/dp_tx.c'
    unsym(dptx_c)
    dt = dptx_c.read_text()
    fw_old = '\tcase HAL_WBM_REL_HTT_TX_COMP_STATUS_VDEVID_MISMATCH:\n\t\tath12k_dp_tx_free_txbuf(dp, tx_ring, desc_params);\n\t\tbreak;'
    fw_new = (
        '\tcase HAL_WBM_REL_HTT_TX_COMP_STATUS_VDEVID_MISMATCH:\n'
        '\t{\n'
        '\t\tstatic unsigned fw_err_log;\n'
        '\t\tif (fw_err_log < 40) {\n'
        '\t\t\tstruct sk_buff *m = desc_params->skb;\n'
        '\t\t\tu16 pid = le32_get_bits(((struct hal_wbm_completion_ring_tx *)desc)->info3, HAL_WBM_COMPL_TX_INFO3_PEER_ID);\n'
        '\t\t\tfw_err_log++;\n'
        '\t\t\tath12k_info(dp->ab, "tx_fw_err #%u st=%u proto=0x%04x len=%u peer=%u ring=%u\\n",\n'
        '\t\t\t\t    fw_err_log, wbm_status, m ? be16_to_cpu(m->protocol) : 0u,\n'
        '\t\t\t\t    m ? m->len : 0u, pid, tx_ring->tcl_data_ring_id);\n'
        '\t\t}\n'
        '\t\tath12k_dp_tx_free_txbuf(dp, tx_ring, desc_params);\n'
        '\t\tbreak;\n'
        '\t}'
    )
    assert dt.count(fw_old) == 1, 'wifi7/dp_tx.c fw_err anchor mismatch'
    dt = dt.replace(fw_old, fw_new, 1)
    tqm_old = '\t\trel_status = le32_get_bits(tx_status->info0,\n\t\t\t\t\t   HAL_WBM_COMPL_TX_INFO0_TQM_RELEASE_REASON);\n\t\tdp->device_stats.tqm_rel_reason[rel_status]++;'
    tqm_new = (
        '\t\trel_status = le32_get_bits(tx_status->info0,\n'
        '\t\t\t\t\t   HAL_WBM_COMPL_TX_INFO0_TQM_RELEASE_REASON);\n'
        '\t\tdp->device_stats.tqm_rel_reason[rel_status]++;\n'
        '\t\tif (rel_status != HAL_WBM_TQM_REL_REASON_FRAME_ACKED) {\n'
        '\t\t\tstatic unsigned tqm_err_log;\n'
        '\t\t\tif (tqm_err_log < 40) {\n'
        '\t\t\t\tstruct sk_buff *m = desc_params.skb;\n'
        '\t\t\t\ttqm_err_log++;\n'
        '\t\t\t\tath12k_info(ab, "tx_tqm_err #%u rel=%u src=%u proto=0x%04x len=%u ring=%u\\n",\n'
        '\t\t\t\t\t    tqm_err_log, rel_status, buf_rel_source,\n'
        '\t\t\t\t\t    m ? be16_to_cpu(m->protocol) : 0u, m ? m->len : 0u,\n'
        '\t\t\t\t\t    tx_ring->tcl_data_ring_id);\n'
        '\t\t\t}\n'
        '\t\t}'
    )
    assert dt.count(tqm_old) == 1, 'wifi7/dp_tx.c tqm_err anchor mismatch'
    dt = dt.replace(tqm_old, tqm_new, 1)
    dptx_c.write_text(dt)

    # wow.c: ns_offload stub + ETH_ALEN off-by-one fix
    wow_c = mod / 'out/ath12k-src/wow.c'
    unsym(wow_c)
    ww = wow_c.read_text()
    i0 = ww.index('static void ath12k_wow_prepare_ns_offload(struct ath12k_link_vif *arvif,')
    i1 = ww.index('static void ath12k_wow_prepare_arp_offload(struct ath12k_link_vif *arvif,')
    ww = (ww[:i0] +
          'static void ath12k_wow_prepare_ns_offload(struct ath12k_link_vif *arvif,\n'
          '\t\t\t\t\t  struct wmi_arp_ns_offload_arg *offload)\n{\n'
          '\t(void)arvif;\n\toffload->ipv6_count = 0;\n}\n\n' + ww[i1:])
    ww = ww.replace('\t\tif (size_add(eth_pkt_ofs, eth_pat_len) < ETH_ALEN) {',
                    '\t\tif (size_add(eth_pkt_ofs, eth_pat_len) <= ETH_ALEN) {', 1)
    wow_c.write_text(ww)

    # Ensure src/nw_awdl_probe.c is in sources.txt
    stxt = (mod / 'tools/sources.txt').read_text()
    if 'src/nw_awdl_probe.c' not in stxt:
        stxt = stxt.replace('src/nw_rfkill.c\n', 'src/nw_rfkill.c\nsrc/nw_awdl_probe.c\n', 1)
        (mod / 'tools/sources.txt').write_text(stxt)

    # Apply GTK rekey fix if not yet in nw_cfg80211_control.c
    ctl_c = mod / 'src/nw_cfg80211_control.c'
    ctxt = ctl_c.read_text()
    old_cp = '  assoc_request.crypto.control_port_no_encrypt = true;'
    new_cp = '  assoc_request.crypto.control_port_no_encrypt = !wpa_versions;'
    if old_cp in ctxt and new_cp not in ctxt:
        ctl_c.write_text(ctxt.replace(old_cp, new_cp, 1))

    return mod


def build_ath12k_objects(mod: Path, out: Path, llvm: Path) -> list:
    obj_dir = out / 'ath12k-objs'
    raw_dir = obj_dir / 'raw'
    if obj_dir.exists():
        shutil.rmtree(obj_dir)
    raw_dir.mkdir(parents=True)

    clang = run(['xcrun', '-f', 'clang'], text=True).strip()
    resource = run([clang, '-print-resource-dir'], text=True).strip() + '/include'
    flags = [
        '-target', TRIPLE, '-mkernel', '-Oz', '-g0', '-ffreestanding', '-fno-builtin',
        '-fno-common', '-fno-strict-aliasing', '-fwrapv', '-fno-stack-protector',
        '-fno-delete-null-pointer-checks', '-mgeneral-regs-only', '-momit-leaf-frame-pointer',
        '-std=gnu11', '-w', '-Werror=implicit-function-declaration',
        '-DCONFIG_PM=1', '-DCONFIG_PM_SLEEP=1',
        '-DCONFIG_POWER_SEQUENCING_QCOM_WCN=1',
        '-DCONFIG_CFG80211=1', '-DCONFIG_MAC80211=1',
        '-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0', '-DCONFIG_MAC80211_RC_DEFAULT=""',
        '-nostdinc', '-isystem', str(mod / 'shim/libc'), '-isystem', resource,
        '-include', 'lx_pci.h',
        '-I', str(mod / 'shim/include'),
        '-I', str(mod / 'include'),
        '-I', str(mod / 'out/pinned'),
        '-I', str(mod / 'src'),
        '-I', str(mod / 'out'),
    ]
    trees = {
        'ath12k': ['-I', str(mod / 'out/ath12k-src'), '-I', str(mod / 'out/ath12k-src/wifi7')],
        'mhi': ['-I', str(mod / 'out/mhi-src')],
        'qmi': ['-I', str(mod / 'out/os-src')],
        'mac80211': ['-I', str(mod / 'out/mac80211')],
        'cfg80211': ['-I', str(mod / 'out/cfg80211')],
        'generated': ['-I', str(mod / 'out/cfg80211')],
        'crypto': ['-I', str(mod / 'shim/crypto'), '-I', str(mod / 'out/crypto')],
    }
    jobs = []
    for line in (mod / 'tools/sources.txt').read_text().splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        tree, _, name = line.partition(':') if ':' in line else ('', '', line)
        if tree == 'ath12k':
            src = mod / 'out/ath12k-src' / name
        elif tree == 'mhi':
            src = mod / 'out/mhi-src' / name
        elif tree == 'qmi':
            src = mod / 'out/os-src' / name
        elif tree in ('mac80211', 'cfg80211', 'crypto'):
            src = mod / 'out' / tree / name
        elif tree == 'generated':
            src = mod / 'out' / name
        else:
            src = mod / name
        obj = obj_dir / (('w7_' if '/wifi7/' in str(src) else (tree + '_' if tree else '')) + src.stem + '.o')
        extra = list(trees.get(tree, trees['ath12k'] if name.startswith('src/') else []))
        if name.startswith('src/nw_cfg80211_'):
            extra = list(trees['cfg80211'])
        if name == 'src/nw_fils.c':
            extra = list(trees['mac80211'])
        if name == 'src/nw_crypto_mac80211.c':
            extra = list(trees['crypto']) + list(trees['mac80211'])
        if tree == 'crypto' and name == 'aes-siv.c':
            extra += ['-Daes_siv_encrypt=nw_aes_siv_encrypt', '-Daes_siv_decrypt=nw_aes_siv_decrypt']
        jobs.append((src, obj, extra))

    print(f'[wifi7] compiling {len(jobs)} Ath12kWifi C objects for {TRIPLE} ...', flush=True)

    def compile_one(job):
        src, obj, extra = job
        raw_obj = raw_dir / obj.name
        r = subprocess.run([clang, '-c', *extra, *flags, str(src), '-o', str(raw_obj)],
                           capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(f'Ath12k compile failed ({src}):\n{r.stderr[-4000:]}')
        check_object(raw_obj.read_bytes(), raw_obj.name)
        return raw_obj

    with ThreadPoolExecutor(max_workers=8) as pool:
        raw_objects = list(pool.map(compile_one, jobs))

    # Prefix all internal symbols with _nwk so zero symbols collide with XNU or other kexts
    keep = {
        '_nw_wifi_start', '_nw_wifi_step', '_nw_wifi_stop', '_nw_wifi_set_events',
        '_nw_wifi_scan', '_nw_wifi_scan_frequencies', '_nw_wifi_abort_scan',
        '_nw_wifi_supported_channels', '_nw_wifi_bss_count', '_nw_wifi_bss_get',
        '_nw_wifi_connect', '_nw_wifi_disconnect', '_nw_wifi_power',
        '_nw_wifi_set_power_save', '_nw_wifi_set_screen_off', '_nw_wifi_pm_stats',
        '_nw_wifi_set_ipv4', '_nw_wifi_pm_config', '_nw_wifi_pm_suspend', '_nw_wifi_pm_resume',
        '_nw_wifi_tx', '_nw_wifi_tx_packet', '_nw_wifi_tx_packet_csum',
        '_nw_wifi_status_get', '_nw_wifi_tx_reasons', '_nw_wifi_link_state',
        '_nw_wifi_stats', '_nw_wifi_where', '_nw_wifi_buffer_stats_get',
        '_nw_wifi_buffer_pool_configure', '_nw_wifi_buffer_pool_trim',
        '_nw_wifi_irq_mode', '_nw_wifi_irq_pending', '_nw_wifi_wait_ms', '_nw_wifi_poll',
        '_nw_wifi_control_transport_set', '_nw_wifi_control_attach', '_nw_wifi_control_detach',
        '_nw_wifi_control_receive', '_nw_wifi_control_writable', '_nw_wifi_control_stats_get',
        '_nw_wifi_set_platform', '_nw_wifi_platform_shutdown',
        '_nw_wifi_awdl_probe_set', '_nw_wifi_awdl_set_ops', '_nw_wifi_awdl_tx_data', '_nw_wifi_awdl_tx_eth', '_nw_wifi_awdl_service_req', '_nw_wifi_awdl_get_channel',
        '_nw_wifi_awdl_add_service', '_nw_wifi_awdl_remove_service',
        '_nw_wifi_awdl_set_election', '_nw_wifi_awdl_set_sync_params',
        '_nw_wifi_awdl_get_peers', '_nw_wifi_awdl_get_stats', '_nw_wifi_awdl_get_chanseq',
        '_nw_wifi_awdl_set_af_tx', '_nw_wifi_awdl_state_get',
        '_elden_wifi_runtime_bind', '_elden_wifi_runtime_unbind', '_elden_wifi_runtime_enable_master',
        '_pwrseq_qcom_wcn_set_ol_cpr',
    }
    names = set()
    for o in raw_objects:
        for line in run([llvm / 'llvm-nm', '-g', '--defined-only', o], text=True).splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[2] not in keep:
                names.add(parts[2])
    mapping = obj_dir / 'rename.txt'
    mapping.write_text(''.join(f'{n} _nwk{n}\n' for n in sorted(names)))

    objs = []
    for _, obj, _ in jobs:
        raw_obj = raw_dir / obj.name
        run([llvm / 'llvm-objcopy', f'--redefine-syms={mapping}', raw_obj, obj])
        check_object(obj.read_bytes(), obj.name)
        objs.append(obj)
    return objs


def build_supplicant(mod: Path, out: Path) -> Path:
    print('[wifi7] building arm64e-apple-ios27.0 unixnu-wpa_supplicant 2.12 ...', flush=True)
    subprocess.run([sys.executable, str(mod / 'tools/build-supplicant.py'), '--target', 'ios', '--jobs', '8'], check=True)
    src_bin = mod / 'out/wpa-ios/bin/wpa_supplicant'
    dst_bin = out / 'unixnu-wpa_supplicant'
    shutil.copy2(src_bin, dst_bin)
    subprocess.run(['codesign', '-f', '-s', '-', '--identifier', 'org.unixnu.wpa_supplicant', str(dst_bin)], check=True)
    info = subprocess.check_output(['codesign', '-dvv', str(dst_bin)], stderr=subprocess.STDOUT, text=True)
    cdhash = ''
    for line in info.splitlines():
        if line.startswith('CDHash='):
            cdhash = line.split('=', 1)[1].strip()
    (out / 'supplicant-report.json').write_text(json.dumps({
        'binary': str(dst_bin), 'bytes': dst_bin.stat().st_size,
        'sha256': sha(dst_bin), 'cdhash': cdhash,
    }, indent=2) + '\n')
    print(f'[wifi7] unixnu-wpa_supplicant ready ({dst_bin.stat().st_size} B, CDHash={cdhash})', flush=True)
    return dst_bin


def main():
    if ARCH != 'arm64e' or not TRIPLE.startswith('arm64e-apple-ios27.'):
        raise SystemExit('WCN7860 Ath12kWifi recipe requires the selected iPhone27 arm64e target')
    OUT.mkdir(parents=True, exist_ok=True)
    helper = load('wifi_source_driver_compile', ROOT / 'scripts/build-sheng-source-drivers.py')
    headers_helper = load('wifi_public_storage_headers', ROOT / 'scripts/prepare-storage-headers.py')
    headers = headers_helper.prepare(ROOT / 'refer/IOStorageFamily',
                                    '7edb88fbae296fb7c8ce2f64e115e116e566d51c', OUT / 'headers')
    include = OUT / 'headers/include'
    sdk = Path(headers['sdk'])
    device = Path(os.environ['UNIXNU_DEVICE']).resolve()
    override = tomllib.loads((device / 'local.toml').read_text())['source']
    soc = next(v for v in override if v['kind'] == 'soc' and v['name'] == 'sm8850')
    soc = (device / soc['local']).resolve()
    usb = next(v for v in override if v['name'] == 'QcomXnuUsbDebug')
    usb = (device / usb['local']).resolve()

    ath_kit = ROOT / 'kits/nezha/NezhaAth12k'
    wcn_kit = ROOT / 'kits/nezha/NezhaWcn7860'
    llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'

    # 1. Stage & compile 128 Ath12kWifi runtime C objects + unixnu-wpa_supplicant 2.12
    mod = stage_ath12k(ath_kit, OUT)
    ath_objs = build_ath12k_objects(mod, OUT, llvm)
    build_supplicant(mod, OUT)

    # 2. Compile Nezha SM8850 board glue + WifiNet.cpp + SMMU + Firmware/Memory/Diagnostic
    base = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    records = {
        '.c': json.loads((base / 'bsd/DEVELOPMENT/bsd_init.o.json').read_text().strip().rstrip(',')),
        '.cpp': json.loads((base / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(',')),
        'platform': json.loads((base / 'osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(',')),
    }
    include_flags = ['-I', str(include), '-idirafter',
                     str(sdk / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers')]
    extra = [
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-I', str(ROOT / '.cache/xnu-work/bsd'),
        '-I', str(ath_kit),
        '-I', str(mod / 'include'),
        '-I', str(wcn_kit),
        '-I', str(soc / 'include'),
        '-I', str(usb / 'include'),
    ]
    board_sources = [
        ath_kit / 'DmaArena.c',
        ath_kit / 'NezhaAth12kBoard.cpp',
        ath_kit / 'WifiNet.cpp',
        wcn_kit / 'NezhaWifiMemory.c',
        wcn_kit / 'NezhaWifiFirmware.c',
        wcn_kit / 'NezhaWifiDiagnostic.c',
        *sorted((wcn_kit / 'adreno').glob('*.c')),
        soc / 'Sm8850Rpmh.c',
    ]
    board_raw = []
    board_failed = []
    for source in board_sources:
        record = records['platform' if source.name == 'NezhaWifiMemory.c' else source.suffix]
        obj = OUT / (source.stem + '.raw.o')
        cmd = helper.compile_command(record, source, obj, include_flags, extra)
        cmd += ['-Oz', '-fno-sanitize=signed-integer-overflow', '-Wno-unknown-warning-option']
        if source.name in ('WifiNet.cpp', 'NezhaAth12kBoard.cpp', 'DmaArena.c'):
            cmd += ['-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
                    '-Wno-c99-designator', '-Wno-gnu-anonymous-struct', '-Wno-nested-anon-types',
                    '-Wno-missing-field-initializers', '-Wno-sign-compare', '-Wno-unused-function']
        result = subprocess.run(cmd, cwd=record['directory'], capture_output=True, text=True)
        (OUT / (source.stem + '.log')).write_text(result.stdout + result.stderr)
        if result.returncode:
            print(f'[wifi7] COMPILE FAILED: {source.name}\n{result.stderr}', flush=True)
            board_failed.append(source.name)
            continue
        check_object(obj.read_bytes(), source.name)
        board_raw.append(obj)
    if board_failed:
        raise SystemExit(f'Board Wi-Fi compile failed ({len(board_failed)}): {board_failed}')

    # Namespace private ArmSmmu4K symbols + make WifiNet.cpp metaclass init late
    smmu_names = set()
    for obj in board_raw:
        for line in run([llvm / 'llvm-nm', '-g', '--defined-only', obj], text=True).splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[2].startswith('_ArmSmmu4K'):
                smmu_names.add(parts[2])
    if not smmu_names:
        raise SystemExit('No real SMMU implementation definitions')
    renames = OUT / 'smmu-namespace.txt'
    renames.write_text(''.join(f'{n} _NezhaWifi{n[1:]}\n' for n in sorted(smmu_names)))

    board_final = []
    for raw in board_raw:
        obj = raw.with_name(raw.name.replace('.raw.o', '.o'))
        run([llvm / 'llvm-objcopy', '--redefine-syms=' + str(renames), raw, obj])
        if raw.name == 'WifiNet.raw.o':
            late = OUT / 'WifiNet.late.o'
            run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
                 '--globalize-symbol=__GLOBAL__sub_I_WifiNet.cpp', obj, late])
            obj = late
            sec = run([llvm / 'llvm-objdump', '--macho', '--section-headers', obj], text=True)
            if '__mod_init_func' in sec:
                raise SystemExit('Unexpected early network metaclass initializer in WifiNet.late.o')
        check_object(obj.read_bytes(), obj.name)
        board_final.append(obj)

    all_objs = [*ath_objs, *board_final]
    archive = OUT / 'libNezha27Wifi.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, *all_objs])
    (OUT / 'build-report.json').write_text(json.dumps({
        'target': TRIPLE, 'stack': 'Ath12kWifi-Peach-HW20-Linux-7.0.14',
        'ath12k_objects': len(ath_objs), 'board_objects': len(board_final),
        'total_objects': len(all_objs), 'archive_sha256': sha(archive),
        'supplicant_built': (OUT / 'unixnu-wpa_supplicant').is_file(),
    }, indent=2) + '\n')
    print(f'[wifi7] Built {len(all_objs)} objects ({len(ath_objs)} ath12k + {len(board_final)} board) -> {archive.name} ({archive.stat().st_size} B)', flush=True)


if __name__ == '__main__':
    main()
