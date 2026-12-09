/*	$OpenBSD$	*/

/*
 * Copyright (c) 2026 The rtwb authors
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Power save: rtw89 ps.c, the RPWM/CPWM handshake of mac.c and the LPS
 * entry checks of core.c, for one station interface.
 *
 * Leisure power save (LPS) hands the radio to the firmware, which sleeps
 * between the AP's beacons and wakes for traffic the TIM announces
 * (legacy power save with "smart PS"). On top of it the chip may go into
 * a deep power mode (ps_mode): for the 8852B with firmware 0.29.29.19
 * that is clock gating, as RTW89_FW_FEATURE_NO_LPS_PG (0.29.26.0 and
 * later) rules out power gating, and the PCIe interface does not switch
 * modes (low_power_hci_modes is 0). Firmware features of later versions
 * (LPS_DACK_BY_C2H_REG, BEACON_TRACKING) do not apply, and the BE-only
 * messages (RF PS info, LPS ML info, TRX protect) are no-ops on the
 * 8852B, as is digital_pwr_comp.
 *
 * mac80211 lets the driver use LPS (vif->cfg.ps) once associated, when
 * power save is on, as it is by default; net80211's counterpart is
 * IEEE80211_F_PMGTON (`ifconfig rtwb0 powersave', on by default as for
 * iwx). rtw89 then enters LPS whenever traffic is below the MID level,
 * checking every 100 ms (track_ps_work) and at the end of every 2 s
 * track_work, which leaves LPS first to do its work.
 *
 * In deep power mode the chip's registers must not be touched: every
 * task that does leaves it first (rtwb_leave_ps_mode), as rtw89 does at
 * the start of the mac80211 operations.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#include <sys/task.h>
#include <sys/timeout.h>

#include <machine/bus.h>

#include <net/if.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>

#include <net80211/ieee80211_var.h>

#include <dev/pci/pcivar.h>

#include <dev/pci/if_rtwbreg.h>
#include <dev/pci/if_rtwbvar.h>

/*
 * rtw89_update_ps_mode: the deepest power mode the 8852B supports (power
 * gating, then clock gating, then RF off) that its firmware allows:
 * RTW89_FW_FEATURE_NO_LPS_PG (0.29.26.0 and later) rules out power
 * gating.
 */
void
rtwb_ps_update_mode(struct rtwb_softc *sc)
{
	const uint8_t *v = sc->sc_fw.ver;
	uint32_t ver = v[0] << 24 | v[1] << 16 | v[2] << 8 | v[3];

	if (ver >= (0 << 24 | 29 << 16 | 26 << 8 | 0))
		sc->sc_ps_mode = RTW89_PS_MODE_CLK_GATED;
	else
		sc->sc_ps_mode = RTW89_PS_MODE_PWR_GATED;
}

/* rtw89_mac_get_req_pwr_state */
static uint8_t
rtwb_mac_get_req_pwr_state(struct rtwb_softc *sc)
{
	switch (sc->sc_ps_mode) {
	case RTW89_PS_MODE_RFOFF:
		return RTW89_MAC_RPWM_REQ_PWR_STATE_BAND0_RFOFF;
	case RTW89_PS_MODE_CLK_GATED:
		return RTW89_MAC_RPWM_REQ_PWR_STATE_CLK_GATED;
	case RTW89_PS_MODE_PWR_GATED:
		return RTW89_MAC_RPWM_REQ_PWR_STATE_PWR_GATED;
	default:
		return RTW89_MAC_RPWM_REQ_PWR_STATE_ACTIVE;
	}
}

/*
 * rtw89_mac_send_rpwm: request a power state from the firmware. The
 * request is built from R_AX_RPWM and written to the PCIe HRPWM register.
 */
static void
rtwb_mac_send_rpwm(struct rtwb_softc *sc, uint8_t req_pwr_state,
    int notify_wake)
{
	uint16_t request;

	mtx_enter(&sc->sc_rpwm_mtx);

	request = rtwb_read16(sc, R_AX_RPWM);
	request ^= request | PS_RPWM_TOGGLE;
	request |= req_pwr_state;

	if (notify_wake) {
		request |= PS_RPWM_NOTIFY_WAKE;
	} else {
		sc->sc_rpwm_seq_num = (sc->sc_rpwm_seq_num + 1) &
		    RPWM_SEQ_NUM_MAX;
		request |= FIELD_PREP(PS_RPWM_SEQ_NUM, sc->sc_rpwm_seq_num);

		if (req_pwr_state < RTW89_MAC_RPWM_REQ_PWR_STATE_CLK_GATED)
			request |= PS_RPWM_ACK;
	}
	rtwb_write16(sc, R_AX_PCIE_HRPWM, request);

	mtx_leave(&sc->sc_rpwm_mtx);
}

/* rtw89_mac_check_cpwm_state: whether the firmware is in the state. */
static int
rtwb_mac_check_cpwm_state(struct rtwb_softc *sc, uint8_t req_pwr_state)
{
	int request_deep_mode, in_deep_mode;
	uint8_t cpwm_rsp_seq, cpwm_seq, cpwm_status;
	uint16_t cpwm;

	request_deep_mode =
	    req_pwr_state >= RTW89_MAC_RPWM_REQ_PWR_STATE_CLK_GATED;
	in_deep_mode = (rtwb_read32(sc, R_AX_LDM) & B_AX_EN_32K) != 0;

	if (request_deep_mode != in_deep_mode)
		return EPERM;

	if (request_deep_mode)
		return 0;

	cpwm_rsp_seq = FIELD_GET(PS_CPWM_RSP_SEQ_NUM,
	    rtwb_read16(sc, R_AX_CPWM));
	if (sc->sc_rpwm_seq_num != cpwm_rsp_seq)
		return EPERM;

	sc->sc_cpwm_seq_num = (sc->sc_cpwm_seq_num + 1) & CPWM_SEQ_NUM_MAX;

	cpwm = rtwb_read16(sc, R_AX_CPWM);
	cpwm_seq = FIELD_GET(PS_CPWM_SEQ_NUM, cpwm);
	if (cpwm_seq != sc->sc_cpwm_seq_num)
		return EPERM;

	cpwm = rtwb_read16(sc, R_AX_CPWM);
	cpwm_status = FIELD_GET(PS_CPWM_STATE, cpwm);
	if (cpwm_status != req_pwr_state)
		return EPERM;

	return 0;
}

/*
 * rtw89_mac_power_mode_change: enter or leave the deep power mode, with
 * read_poll_timeout_atomic's polling (check, then wait) up to 15 ms per
 * try. rtw89 then asks for a system error recovery (SER), which rtwb
 * does not have; the firmware is left to the next request.
 */
static void
rtwb_mac_power_mode_change(struct rtwb_softc *sc, int enter)
{
	uint8_t state;
	int delay_us = enter ? 10 : 150;
	int i, elapsed, error;

	if (enter)
		state = rtwb_mac_get_req_pwr_state(sc);
	else
		state = RTW89_MAC_RPWM_REQ_PWR_STATE_ACTIVE;

	for (i = 0; i < RPWM_TRY_CNT; i++) {
		rtwb_mac_send_rpwm(sc, state, 0);
		for (elapsed = 0; ; elapsed += delay_us) {
			error = rtwb_mac_check_cpwm_state(sc, state);
			if (error == 0 || elapsed >= 15000)
				break;
			delay(delay_us);
		}
		if (error == 0)
			break;

		if (i == RPWM_TRY_CNT - 1)
			printf("%s: firmware failed to ack for %s ps mode\n",
			    DEVNAME(sc), enter ? "entering" : "leaving");
		else
			DPRINTF(("%s: %d time firmware failed to ack for %s "
			    "ps mode\n", DEVNAME(sc), i + 1,
			    enter ? "entering" : "leaving"));
	}
}

/*
 * rtw89_mac_notify_wake: wake the firmware for a frame to send (TX_WAKE,
 * firmware 0.29.26.0 and later). rtw89_core_tx_wake does it on the
 * 8852B for management frames in the deep power mode. Called at IPL_NET.
 */
void
rtwb_mac_notify_wake(struct rtwb_softc *sc)
{
	if (!sc->sc_low_power)
		return;
	rtwb_mac_send_rpwm(sc, rtwb_mac_get_req_pwr_state(sc), 1);
}

/* __rtw89_enter_ps_mode */
static void
rtwb_enter_ps_mode(struct rtwb_softc *sc)
{
	int s;

	if (sc->sc_ps_mode == RTW89_PS_MODE_NONE || sc->sc_low_power)
		return;

	s = splnet();	/* the TX path tests sc_low_power */
	sc->sc_low_power = 1;
	splx(s);
	rtwb_mac_power_mode_change(sc, 1);
}

/*
 * rtw89_leave_ps_mode: leave the deep power mode, if in it, before
 * touching the chip. Called with sc_ioctl_rwl held.
 */
void
rtwb_leave_ps_mode(struct rtwb_softc *sc)
{
	int s;

	if (sc->sc_ps_mode == RTW89_PS_MODE_NONE || !sc->sc_low_power)
		return;

	s = splnet();
	sc->sc_low_power = 0;
	splx(s);
	rtwb_mac_power_mode_change(sc, 0);
}

/*
 * rtw89_fw_leave_lps_check: wait, up to 50 ms, until the firmware has
 * left power save for the station (read_poll_timeout_atomic, 1 ms steps).
 */
static int
rtwb_fw_leave_lps_check(struct rtwb_softc *sc, uint8_t macid)
{
	uint32_t chk_msk = 0xe << (4 * macid);

	if (rtwb_poll32(sc, R_AX_PPWRBIT_SETTING, chk_msk, 0, 1000, 50000,
	    NULL) != 0) {
		printf("%s: failed to leave lps state\n", DEVNAME(sc));
		return EBUSY;
	}
	return 0;
}

/*
 * rtw89_enter_lps (__rtw89_enter_lps_link) with ps_mode: hand the radio
 * to the firmware, then enter the deep power mode.
 */
static void
rtwb_enter_lps(struct rtwb_softc *sc)
{
	uint8_t macid = sc->sc_vif.mac_id;

	if (sc->sc_lps_on)
		return;
	sc->sc_lps_on = 1;

	rtwb_coex_ntfy_radio_state(sc, BTC_RFCTRL_FW_CTRL);
	rtwb_fw_h2c_lps_parm(sc, macid, RTW89_MAC_AX_PS_MODE_LEGACY,
	    RTW89_LAST_RPWM_PS);

	rtwb_enter_ps_mode(sc);
}

/*
 * rtw89_leave_lps: leave the deep power mode, re-initialize what the
 * firmware's power save changed (rtw89_phy_dm_reinit), then take the
 * radio back from the firmware.
 */
void
rtwb_leave_lps(struct rtwb_softc *sc)
{
	uint8_t macid = sc->sc_vif.mac_id;

	if (!sc->sc_lps_on)
		return;
	sc->sc_lps_on = 0;

	rtwb_leave_ps_mode(sc);

	rtwb_dm_env_monitor_init(sc);	/* rtw89_phy_dm_reinit */
	rtwb_dm_physts_parsing_init(sc);

	/* rtw89_leave_lps_vif: a station */
	rtwb_fw_h2c_lps_parm(sc, macid, RTW89_MAC_AX_PS_MODE_ACTIVE,
	    RTW89_LAST_RPWM_ACTIVE);
	rtwb_fw_leave_lps_check(sc, macid);
	rtwb_coex_ntfy_radio_state(sc, BTC_RFCTRL_WL_ON);
}

/*
 * rtw89_recalc_lps on mac80211's BSS_CHANGED_PS: whether rtw89 may use
 * LPS. mac80211 allows it on an associated station with power save on.
 */
void
rtwb_recalc_lps(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;

	if (ic->ic_opmode == IEEE80211_M_STA &&
	    ic->ic_state == IEEE80211_S_RUN && sc->sc_sta.assoc &&
	    (ic->ic_flags & IEEE80211_F_PMGTON)) {
		sc->sc_lps_enabled = 1;
		return;
	}

	rtwb_leave_lps(sc);
	sc->sc_lps_enabled = 0;
}

/*
 * Whether mac80211 has set vif->cfg.ps (ieee80211_powersave_allowed,
 * rechecked on the first beacon and when the station is authorized):
 * rtw89 may use LPS once a beacon of the BSS came in after association
 * and the station is authorized, after the 4-way handshake on RSN
 * networks.
 */
static int
rtwb_ps_allowed(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;

	if (!sc->sc_lps_enabled || !sc->sc_have_beacon)
		return 0;
	/* as ieee80211_recv_addba_req: without RSN the port is open */
	return !(ic->ic_flags & IEEE80211_F_RSNON) ||
	    (ic->ic_bss != NULL && ic->ic_bss->ni_port_valid);
}

/*
 * rtw89_enter_lps_track: enter LPS unless the traffic of the last 100 ms
 * (stats_ps, also when called from the 2 s track_work) is at the MID
 * level or above. On the 8852B rtw89_core_bcn_track_can_lps and
 * rtw89_core_proto_stats_can_lps always allow it, and there is no
 * thermal protection voltage level.
 */
void
rtwb_enter_lps_track(struct rtwb_softc *sc)
{
	const struct rtwb_traffic_stats *stats = &sc->sc_tfc_ps;

	if (!rtwb_ps_allowed(sc) || sc->sc_btc.btc_ctrl_lps)
		return;
	if (stats->tx_tfc_lv >= RTW89_TFC_MID ||
	    stats->rx_tfc_lv >= RTW89_TFC_MID)
		return;
	rtwb_enter_lps(sc);
}

/* rtw89_track_ps_work, every 100 ms while the core runs. */
void
rtwb_track_ps_timeout(void *arg)
{
	struct rtwb_softc *sc = arg;

	task_add(sc->sc_taskq, &sc->sc_track_ps_task);
}

void
rtwb_track_ps_task(void *arg)
{
	struct rtwb_softc *sc = arg;

	rw_enter_write(&sc->sc_ioctl_rwl);
	if (!(sc->sc_flags & RTWB_F_RUNNING))
		goto out;

	timeout_add_msec(&sc->sc_track_ps_to, RTWB_TRACK_PS_WORK_PERIOD);

	rtwb_traffic_stats_calc(sc, &sc->sc_tfc_ps, RTW89_TFC_INTERVAL_100MS);

	if (sc->sc_ic.ic_state == IEEE80211_S_SCAN)	/* rtwdev->scanning */
		goto out;

	rtwb_enter_lps_track(sc);
out:
	rw_exit_write(&sc->sc_ioctl_rwl);
}
