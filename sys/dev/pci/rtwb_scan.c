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
 * Firmware scan offload: rtw89's hardware scan (fw.c rtw89_hw_scan_*,
 * core.c rtw89_core_scan_start/complete, mac.c scan offload events) for
 * an AX chip with 2 GHz and 5 GHz only.
 *
 * The firmware walks a channel list, sending the uploaded probe request
 * templates where the list says so, and reports entering and leaving each
 * channel. The station is never connected (rtwb does not associate), so
 * the list has no operating channel entries, and there is no extra
 * operating channel (MCC) or beacon NoA to update; rtw89_chanctx_pause
 * and rtw89_chanctx_proceed only differ from a plain channel switch in
 * MCC mode. No frames are queued for transmission by the host, so
 * stopping and waking the mac80211 queues has no equivalent.
 *
 * net80211 makes the scan request: the channels with flags, and on an
 * active scan one SSID (the desired ESSID, or the wildcard SSID).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/rwlock.h>
#include <sys/task.h>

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
 * Header, SSID, Supported Rates, Extended Supported Rates, HT, VHT and
 * HE Capabilities (without 160 MHz MCS maps).
 */
#define RTWB_HE_CAPS_LEN	(1 + IEEE80211_HE_CAPS_FIXED_LEN + \
	IEEE80211_HE_MCS_NSS_80_LEN)
#define RTWB_PROBE_REQ_MAXLEN	(sizeof(struct ieee80211_frame) + \
	2 + IEEE80211_NWID_LEN + 2 + IEEE80211_RATE_SIZE + \
	2 + IEEE80211_RATE_MAXSIZE + 2 + 26 + 2 + 12 + 2 + RTWB_HE_CAPS_LEN)

/* ieee80211_add_hecaps with the band's HE capabilities */
static uint8_t *
rtwb_scan_add_hecaps(struct ieee80211com *ic, uint8_t *frm, int band)
{
	*frm++ = IEEE80211_ELEMID_EXTENSION;
	*frm++ = RTWB_HE_CAPS_LEN;
	*frm++ = IEEE80211_ELEMID_EXT_HECAPS;
	memcpy(frm, ic->ic_he_mac_cap, IEEE80211_HE_MAC_CAPS_LEN);
	frm += IEEE80211_HE_MAC_CAPS_LEN;
	memcpy(frm, ic->ic_he_phy_cap, IEEE80211_HE_PHY_CAPS_LEN);
	frm[0] = rtwb_he_phy_cap0(band);
	frm += IEEE80211_HE_PHY_CAPS_LEN;
	*frm++ = ic->ic_he_rxmcs_80 & 0xff;
	*frm++ = ic->ic_he_rxmcs_80 >> 8;
	*frm++ = ic->ic_he_txmcs_80 & 0xff;
	*frm++ = ic->ic_he_txmcs_80 >> 8;
	return frm;
}

/*
 * ieee80211_probereq_get with the band's elements (mac80211's
 * ieee80211_build_preq_ies): a broadcast probe request for `ssid' from
 * our address. The rates (like mac80211, none marked basic), then the
 * HT capabilities, on 5 GHz the VHT capabilities, and the band's HE
 * capabilities, as in our association requests. mac80211 adds no WMM
 * element (net80211's own probe requests do).
 */
static size_t
rtwb_scan_probe_req(struct rtwb_softc *sc, uint8_t *buf, int band,
    const uint8_t *ssid, u_int ssid_len)
{
	struct ieee80211com *ic = &sc->sc_ic;
	const struct ieee80211_rateset *rs;
	struct ieee80211_frame *wh = (struct ieee80211_frame *)buf;
	uint8_t *frm;
	int i, n;

	memset(wh, 0, sizeof(*wh));
	wh->i_fc[0] = IEEE80211_FC0_VERSION_0 | IEEE80211_FC0_TYPE_MGT |
	    IEEE80211_FC0_SUBTYPE_PROBE_REQ;
	wh->i_fc[1] = IEEE80211_FC1_DIR_NODS;
	IEEE80211_ADDR_COPY(wh->i_addr1, etherbroadcastaddr);
	IEEE80211_ADDR_COPY(wh->i_addr2, sc->sc_vif.mac_addr);
	IEEE80211_ADDR_COPY(wh->i_addr3, etherbroadcastaddr);

	rs = &ic->ic_sup_rates[band == RTW89_BAND_2G ?
	    IEEE80211_MODE_11G : IEEE80211_MODE_11A];
	frm = ieee80211_add_ssid((uint8_t *)&wh[1], ssid, ssid_len);

	n = MIN(rs->rs_nrates, IEEE80211_RATE_SIZE);
	*frm++ = IEEE80211_ELEMID_RATES;
	*frm++ = n;
	for (i = 0; i < n; i++)
		*frm++ = rs->rs_rates[i] & IEEE80211_RATE_VAL;
	if (rs->rs_nrates > IEEE80211_RATE_SIZE) {
		*frm++ = IEEE80211_ELEMID_XRATES;
		*frm++ = rs->rs_nrates - IEEE80211_RATE_SIZE;
		for (i = IEEE80211_RATE_SIZE; i < rs->rs_nrates; i++)
			*frm++ = rs->rs_rates[i] & IEEE80211_RATE_VAL;
	}
	if (ic->ic_flags & IEEE80211_F_HTON)
		frm = ieee80211_add_htcaps(frm, ic);
	if ((ic->ic_flags & IEEE80211_F_VHTON) && band == RTW89_BAND_5G)
		frm = ieee80211_add_vhtcaps(frm, ic);
	if ((ic->ic_flags & (IEEE80211_F_HTON | IEEE80211_F_HEON)) ==
	    (IEEE80211_F_HTON | IEEE80211_F_HEON))
		frm = rtwb_scan_add_hecaps(ic, frm, band);
	return frm - buf;
}

/*
 * rtw89_hw_scan_update_probe_req: rtw89_hw_scan_append_wildcard_probe_req
 * uploads a wildcard probe request per band, then rtw89_append_probe_req_ie
 * one per band for each SSID requested.
 */
static int
rtwb_scan_update_probe_req(struct rtwb_softc *sc)
{
	struct rtwb_hw_scan_info *scan = &sc->sc_scan;
	uint8_t buf[RTWB_PROBE_REQ_MAXLEN];
	size_t len;
	uint8_t id;
	int band, error;

	for (band = 0; band < RTWB_SCAN_NBANDS; band++) {
		len = rtwb_scan_probe_req(sc, buf, band, NULL, 0);
		error = rtwb_fw_h2c_add_pkt_offload(sc, &id, buf, len);
		if (error)
			return error;
		scan->wildcard_pkt_id[band] = id;
	}

	if (scan->n_ssids == 0)
		return 0;
	for (band = 0; band < RTWB_SCAN_NBANDS; band++) {
		len = rtwb_scan_probe_req(sc, buf, band, scan->ssid,
		    scan->ssid_len);
		error = rtwb_fw_h2c_add_pkt_offload(sc, &id, buf, len);
		if (error)
			return error;
		scan->pkt_list[band] = id;
	}
	return 0;
}

/* rtw89_hw_scan_release_pkt_list */
static void
rtwb_scan_release_pkt_list(struct rtwb_softc *sc)
{
	struct rtwb_hw_scan_info *scan = &sc->sc_scan;
	uint8_t id;
	int band;

	for (band = 0; band < RTWB_SCAN_NBANDS; band++) {
		if (scan->wildcard_pkt_id[band] != RTW89_SCANOFLD_PKT_NONE)
			rtwb_fw_h2c_del_pkt_offload(sc,
			    scan->wildcard_pkt_id[band]);

		id = scan->pkt_list[band];
		if (id != RTW89_SCANOFLD_PKT_NONE &&
		    isset(sc->sc_pkt_offload, id))
			rtwb_fw_h2c_del_pkt_offload(sc, id);
		scan->pkt_list[band] = RTW89_SCANOFLD_PKT_NONE;
	}
}

/* rtw89_hw_scan_cleanup, with rtw89_hw_scan_free_chan_list_ax */
static void
rtwb_scan_cleanup(struct rtwb_softc *sc)
{
	struct rtwb_hw_scan_info *scan = &sc->sc_scan;

	scan->chan_num = scan->chan_next = 0;
	rtwb_scan_release_pkt_list(sc);

	scan->scanning_vif = 0;
	scan->abort = 0;
}

/*
 * rtw89_hw_scan_add_chan_ax for the off-channel types. Unlike rtw89,
 * nothing is sent on DFS (passive or no-IR) channels or in a passive
 * scan (no SSID): with tx_pkt set, the firmware probes a DFS channel
 * once it has heard a beacon there, and transmits on every channel even
 * without a probe request to send.
 */
static void
rtwb_scan_add_chan(struct rtwb_softc *sc, int chan_type, int ssid_num,
    struct rtwb_mac_chinfo *ch_info)
{
	struct rtwb_hw_scan_info *scan = &sc->sc_scan;

	ch_info->notify_action = RTW89_SCANOFLD_DEBUG_MASK;
	ch_info->dfs_ch = chan_type == RTW89_CHAN_DFS;
	ch_info->bw = RTW89_SCAN_WIDTH;
	ch_info->tx_pkt = chan_type == RTW89_CHAN_ACTIVE && ssid_num > 0;
	ch_info->tx_null = 0;
	ch_info->pause_data = 0;
	ch_info->probe_id = RTW89_SCANOFLD_PKT_NONE;

	/* One SSID: pkt_list[band] holds a single probe request. */
	if (ssid_num) {
		ch_info->pkt_id[0] = scan->pkt_list[ch_info->ch_band];
		ch_info->num_pkt = 1;
	}

	switch (chan_type) {
	case RTW89_CHAN_DFS:
		ch_info->period = MAX(ch_info->period, RTW89_DFS_CHAN_TIME);
		ch_info->dwell_time = RTW89_DWELL_TIME;
		ch_info->pause_data = 1;
		break;
	case RTW89_CHAN_ACTIVE:
		ch_info->pause_data = 1;
		break;
	}
}

/*
 * rtw89_hw_scan_prep_chan_list_ax: every channel net80211 has, in order,
 * for RTW89_CHANNEL_TIME (no requested duration, not a P2P client, no
 * random sequence numbers). Passive channels (no-IR or DFS in the
 * regulatory domain) are RTW89_CHAN_DFS.
 */
static void
rtwb_scan_prep_chan_list(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct rtwb_hw_scan_info *scan = &sc->sc_scan;
	struct ieee80211_channel *c;
	struct rtwb_mac_chinfo *ch_info;
	u_int i;
	int type;

	scan->chan_num = scan->chan_next = 0;
	for (i = 1; i <= IEEE80211_CHAN_MAX; i++) {
		c = &ic->ic_channels[i];
		if (c->ic_flags == 0)
			continue;
		if (scan->chan_num == RTWB_SCAN_CHAN_MAX)
			break;

		ch_info = &scan->chan_list[scan->chan_num++];
		memset(ch_info, 0, sizeof(*ch_info));
		ch_info->period = RTW89_CHANNEL_TIME;
		ch_info->ch_band = IEEE80211_IS_CHAN_2GHZ(c) ?
		    RTW89_BAND_2G : RTW89_BAND_5G;
		ch_info->central_ch = i;
		ch_info->pri_ch = i;

		if (c->ic_flags & IEEE80211_CHAN_PASSIVE)
			type = RTW89_CHAN_DFS;
		else
			type = RTW89_CHAN_ACTIVE;
		rtwb_scan_add_chan(sc, type, scan->n_ssids, ch_info);
	}
}

/*
 * rtw89_hw_scan_add_chan_list_ax: offload the next part of the channel
 * list, as much as one H2C holds.
 */
static int
rtwb_scan_add_chan_list(struct rtwb_softc *sc)
{
	struct rtwb_hw_scan_info *scan = &sc->sc_scan;
	int first = scan->chan_next, len = 0;

	while (scan->chan_next < scan->chan_num) {
		/*
		 * The operating channel (tx_null == true) should
		 * not be last in the list, to avoid breaking
		 * RTL8851BU and RTL8832BU.
		 */
		if (len + 1 == RTW89_SCAN_LIST_LIMIT_AX &&
		    scan->chan_list[scan->chan_next].tx_null)
			break;

		scan->chan_next++;
		if (++len == RTW89_SCAN_LIST_LIMIT_AX)
			break;
	}

	return rtwb_fw_h2c_scan_list_offload(sc, &scan->chan_list[first], len);
}

/* rtw89_hw_scan_offload, with rtw89_mac_scan_offload */
static int
rtwb_scan_offload(struct rtwb_softc *sc, int enable)
{
	int error;

	if (!sc->sc_scan.scanning_vif)
		return EINVAL;

	if (enable && (error = rtwb_scan_add_chan_list(sc)) != 0)
		return error;

	error = rtwb_fw_h2c_scan_offload(sc, enable);
	if (enable) {
		/*
		 * At this point, new scan request is acknowledged by firmware,
		 * so scan events of previous scan request become obsoleted.
		 * Purge the queued scan events to prevent interference to
		 * current new request.
		 */
		rtwb_fw_c2h_purge_obsoleted_scan_events(sc);
	}
	return error;
}

/*
 * rtw89_core_scan_start for a hardware scan from the interface's own
 * address. rtw89_tas_scan does nothing (no TAS on the 8852B).
 */
static void
rtwb_scan_core_scan_start(struct rtwb_softc *sc)
{
	sc->sc_scan.scanning = 1;

	rtwb_coex_ntfy_scan_start(sc, sc->sc_chan.band_type);
	rtwb_rfk_scan(sc, 1);
	rtwb_pci_recalc_int_mit(sc);
	rtwb_dm_config_edcca(sc, 1);
	rtwb_fw_h2c_cam(sc);
}

/*
 * rtw89_core_scan_complete for a hardware scan. rtw89_core_send_nullfunc
 * does nothing without association. rtw89 then lets the idle power save
 * work power the chip off; rtwb has no idle power save.
 */
static void
rtwb_scan_core_scan_complete(struct rtwb_softc *sc)
{
	rtwb_fw_h2c_cam(sc);

	rtwb_rfk_scan(sc, 0);
	rtwb_coex_ntfy_scan_finish(sc);
	rtwb_dm_config_edcca(sc, 0);

	sc->sc_scan.scanning = 0;
	sc->sc_dig.bypass_dig = 1;
}

/*
 * rtw89_hw_scan_start. A failure leaves the chip as it was: only the
 * probe requests have been uploaded, and they are deleted again.
 */
static int
rtwb_scan_start(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct rtwb_hw_scan_info *scan = &sc->sc_scan;
	uint32_t rx_fltr = sc->sc_rx_fltr;
	int error;

	/* clone op and keep it during scan */
	scan->op_chan = sc->sc_chan;

	scan->scanning_vif = 1;
	scan->abort = 0;
	scan->n_ssids = (ic->ic_flags & IEEE80211_F_ASCAN) ? 1 : 0;
	scan->ssid_len = ic->ic_des_esslen;
	memcpy(scan->ssid, ic->ic_des_essid, ic->ic_des_esslen);

	memset(scan->wildcard_pkt_id, RTW89_SCANOFLD_PKT_NONE,
	    sizeof(scan->wildcard_pkt_id));
	memset(scan->pkt_list, RTW89_SCANOFLD_PKT_NONE,
	    sizeof(scan->pkt_list));

	/* rtw89_hw_scan_prehandle */
	if ((error = rtwb_scan_update_probe_req(sc)) != 0) {
		printf("%s: Update probe request failed\n", DEVNAME(sc));
		rtwb_scan_cleanup(sc);
		return error;
	}
	rtwb_scan_prep_chan_list(sc);

	rtwb_mac_port_cfg_rx_sync(sc, 0);

	rtwb_scan_core_scan_start(sc);

	rx_fltr &= ~B_AX_A_BCN_CHK_EN;
	rx_fltr &= ~B_AX_A_BC;
	rx_fltr &= ~B_AX_A_A1_MATCH;
	rtwb_mac_set_rx_fltr(sc, rx_fltr);

	rtwb_dm_dig_suspend(sc);
	return 0;
}

/*
 * rtw89_hw_scan_complete: back to the channel without a channel context
 * (rtw89_chanctx_proceed's rtw89_set_channel), then
 * rtw89_hw_scan_complete_cb. mac80211 reports the scan to cfg80211 from
 * a work (ieee80211_scan_completed), so net80211 learns of it last.
 */
static void
rtwb_scan_complete(struct rtwb_softc *sc, int aborted)
{
	struct ieee80211com *ic = &sc->sc_ic;

	rtwb_set_default_channel(sc);

	rtwb_mac_set_rx_fltr(sc, sc->sc_rx_fltr);

	rtwb_scan_core_scan_complete(sc);
	rtwb_mac_port_cfg_rx_sync(sc, 1);
	rtwb_dm_dig_resume(sc, 1);

	rtwb_scan_cleanup(sc);

	if (!aborted)
		ieee80211_end_scan(&ic->ic_if);
}

/*
 * rtw89_hw_scan_abort. Stopping the scan waits for the firmware's
 * RTW89_SCAN_END_SCAN_NOTIFY, so the scan is over when this returns.
 */
static void
rtwb_scan_abort(struct rtwb_softc *sc)
{
	int error;

	sc->sc_scan.abort = 1;

	error = rtwb_scan_offload(sc, 0);
	if (error)
		printf("%s: rtw89_hw_scan_offload failed ret %d\n",
		    DEVNAME(sc), error);

	rtwb_scan_complete(sc, 1);
}

/*
 * rtw89_ops_hw_scan. The firmware supports scan offload
 * (RTW89_FW_FEATURE_SCAN_OFFLOAD, 0.29.29.0 and later), no dynamic
 * mechanism is disabled, and there is no power save to leave.
 */
int
rtwb_scan_hw_scan(struct rtwb_softc *sc)
{
	int error;

	rw_assert_wrlock(&sc->sc_ioctl_rwl);

	if (sc->sc_scan.scanning)
		return EBUSY;

	if ((error = rtwb_scan_start(sc)) != 0)
		return error;

	if ((error = rtwb_scan_offload(sc, 1)) != 0) {
		rtwb_scan_abort(sc);
		printf("%s: HW scan failed with status: %d\n", DEVNAME(sc),
		    error);
	}
	return error;
}

/* rtw89_ops_cancel_hw_scan */
void
rtwb_scan_cancel_hw_scan(struct rtwb_softc *sc)
{
	rw_assert_wrlock(&sc->sc_ioctl_rwl);

	if (!sc->sc_scan.scanning)
		return;

	rtwb_scan_abort(sc);
}

/* struct rtw89_c2h_scanofld, through w5 (an AX chip's event) */
#define RTWB_C2H_SCANOFLD_LEN	(RTW89_C2H_HEADER_LEN + 4 * 4)
#define RTWB_C2H_SCANOFLD_W(buf, n)	\
	lemtoh32((const uint32_t *)((buf) + 4 * (n)))

/*
 * rtw89_mac_c2h_scanofld_rsp_atomic, from the interrupt handler: stamp
 * the event with the current scan request (attr->scan_seq), and complete
 * a stop request at the end of the scan.
 */
void
rtwb_scan_c2h_scanofld_rsp_atomic(struct rtwb_softc *sc, struct mbuf *m,
    uint32_t len)
{
	const uint8_t *buf = mtod(m, const uint8_t *);
	uint32_t w2;
	uint8_t status, reason;

	m->m_pkthdr.ph_cookie = (void *)(u_long)sc->sc_scan.seq;

	if (len < RTWB_C2H_SCANOFLD_LEN)
		return;
	w2 = RTWB_C2H_SCANOFLD_W(buf, 2);
	status = FIELD_GET(RTW89_C2H_SCANOFLD_W2_STATUS, w2);
	reason = FIELD_GET(RTW89_C2H_SCANOFLD_W2_RSN, w2);

	if (reason == RTW89_SCAN_END_SCAN_NOTIFY)
		rtwb_fw_complete_cond(sc, RTW89_SCANOFLD_WAIT_COND_STOP,
		    status != RTW89_SCAN_STATUS_SUCCESS);
}

/*
 * rtw89_mac_c2h_scanofld_rsp. The noise monitor (rtw89_phy_nhm_*) is not
 * supported by the 8852B (support_noise is false), and there are no AP
 * beacons or TX queues to stop on leaving the operating channel.
 */
void
rtwb_scan_c2h_scanofld_rsp(struct rtwb_softc *sc, const uint8_t *buf,
    uint32_t len)
{
	struct rtwb_hw_scan_info *scan = &sc->sc_scan;
	const struct rtwb_chan *op = &scan->op_chan;
	struct rtwb_chan new;
	uint32_t w2, w5;
	uint8_t reason, status, tx_fail, band, chan;
	int error;

	if (!scan->scanning_vif || len < RTWB_C2H_SCANOFLD_LEN)
		return;

	w2 = RTWB_C2H_SCANOFLD_W(buf, 2);
	w5 = RTWB_C2H_SCANOFLD_W(buf, 5);
	tx_fail = FIELD_GET(RTW89_C2H_SCANOFLD_W5_TX_FAIL, w5);
	status = FIELD_GET(RTW89_C2H_SCANOFLD_W2_STATUS, w2);
	chan = FIELD_GET(RTW89_C2H_SCANOFLD_W2_PRI_CH, w2);
	reason = FIELD_GET(RTW89_C2H_SCANOFLD_W2_RSN, w2);
	/* No 6 GHz: the band follows from the channel. */
	band = chan > 14 ? RTW89_BAND_5G : RTW89_BAND_2G;

	DPRINTF(("%s: hw scan: band %u, chan %u, reason %u, status %u, "
	    "tx_fail %u, actual %u\n", DEVNAME(sc), band, chan, reason, status,
	    tx_fail, (u_int)FIELD_GET(RTW89_C2H_SCANOFLD_W2_PERIOD, w2)));

	switch (reason) {
	case RTW89_SCAN_END_SCAN_NOTIFY:
		if (scan->abort)
			return;

		if (scan->chan_next < scan->chan_num) {
			error = rtwb_scan_offload(sc, 1);
			if (error) {
				rtwb_scan_abort(sc);
				printf("%s: HW scan failed: %d\n", DEVNAME(sc),
				    error);
			}
		} else
			rtwb_scan_complete(sc, 0);
		break;
	case RTW89_SCAN_ENTER_OP_NOTIFY:
	case RTW89_SCAN_ENTER_CH_NOTIFY:
		/* rtw89_hw_scan_search_op_chan */
		if (band == op->band_type && chan == op->primary_channel)
			rtwb_chan_assign_entity_chan(sc, op);
		else {
			rtwb_chan_create(&new, chan, chan, band,
			    RTW89_CHANNEL_WIDTH_20);
			rtwb_chan_assign_entity_chan(sc, &new);
		}
		break;
	}
}
