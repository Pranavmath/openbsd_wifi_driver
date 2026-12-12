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
 * Transmit path: net80211 frames to TX descriptors (rtw89 core.c,
 * rtw89_core_tx_write and rtw89_core_fill_txdesc), and the interface's
 * output queue. Rates of data frames are chosen by the firmware's rate
 * adaptation; management frames go out at the lowest basic rate, as in
 * rtw89. The hardware aggregates QoS data frames of TIDs with a TX Block
 * Ack agreement (A-MPDU) and encrypts data frames whose key is in its
 * security CAM. rtwb_tx_amsdu packs queued frames into A-MSDUs, as
 * mac80211 does for rtw89.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/mbuf.h>
#include <sys/rwlock.h>
#include <sys/task.h>

#include <machine/bus.h>

#include <net/if.h>
#include <net/if_llc.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>
#include <netinet/ip.h>
#include <netinet/udp.h>

#include <net80211/ieee80211_var.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include <dev/pci/if_rtwbreg.h>
#include <dev/pci/if_rtwbvar.h>

#include "bpfilter.h"

#if NBPFILTER > 0
#include <net/bpf.h>
#endif

/*
 * A data ring is marked full while it has room for fewer frames than
 * this, so that the frame being queued always fits.
 */
#define RTWB_TX_RESERVE		2

/* rtw89_core_get_ch_dma: TX channel of a queue selector. */
int
rtwb_core_get_ch_dma(struct rtwb_softc *sc, uint8_t qsel)
{
	switch (qsel) {
	default:
		printf("%s: Cannot map qsel to dma: %d\n", DEVNAME(sc), qsel);
		/* FALLTHROUGH */
	case RTW89_TX_QSEL_BE_0:
	case RTW89_TX_QSEL_BE_1:
	case RTW89_TX_QSEL_BE_2:
	case RTW89_TX_QSEL_BE_3:
		return RTWB_TXCH_ACH0;
	case RTW89_TX_QSEL_BK_0:
	case RTW89_TX_QSEL_BK_1:
	case RTW89_TX_QSEL_BK_2:
	case RTW89_TX_QSEL_BK_3:
		return RTWB_TXCH_ACH1;
	case RTW89_TX_QSEL_VI_0:
	case RTW89_TX_QSEL_VI_1:
	case RTW89_TX_QSEL_VI_2:
	case RTW89_TX_QSEL_VI_3:
		return RTWB_TXCH_ACH2;
	case RTW89_TX_QSEL_VO_0:
	case RTW89_TX_QSEL_VO_1:
	case RTW89_TX_QSEL_VO_2:
	case RTW89_TX_QSEL_VO_3:
		return RTWB_TXCH_ACH3;
	case RTW89_TX_QSEL_B0_MGMT:
		return RTWB_TXCH_CH8;
	case RTW89_TX_QSEL_B0_HI:
		return RTWB_TXCH_CH9;
	case RTW89_TX_QSEL_B1_MGMT:
		return RTW89_TXCH_CH10;
	case RTW89_TX_QSEL_B1_HI:
		return RTW89_TXCH_CH11;
	}
}

/* rtw89_core_get_qsel */
static uint8_t
rtwb_core_get_qsel(struct rtwb_softc *sc, uint8_t tid)
{
	switch (tid) {
	default:
		printf("%s: Should use tag 1d: %d\n", DEVNAME(sc), tid);
		/* FALLTHROUGH */
	case 0:
	case 3:
		return RTW89_TX_QSEL_BE_0;
	case 1:
	case 2:
		return RTW89_TX_QSEL_BK_0;
	case 4:
	case 5:
		return RTW89_TX_QSEL_VI_0;
	case 6:
	case 7:
		return RTW89_TX_QSEL_VO_0;
	}
}

/* rtw89_core_get_tid_indicate */
static uint8_t
rtwb_core_get_tid_indicate(uint8_t tid)
{
	switch (tid) {
	case 3:
	case 2:
	case 5:
	case 7:
		return 1;
	default:
		return 0;
	}
}

/*
 * The rates of a node as mac80211 keeps them: a bitmap over the band's
 * bitrate table (CCK 1, 2, 5.5, 11 and then OFDM 6..54 Mb/s on 2 GHz,
 * OFDM only on 5 GHz), which is also the order of the hardware rate
 * codes from RTW89_HW_RATE_CCK1 / RTW89_HW_RATE_OFDM6 on. With
 * `basic', only the basic rates (bss_conf->basic_rates), else all
 * rates in common with the AP (link_sta->supp_rates).
 */
uint16_t
rtwb_rate_bitmap(struct ieee80211com *ic, struct ieee80211_node *ni,
    int basic)
{
	static const uint8_t rates_2ghz[] =
	    { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };
	static const uint8_t rates_5ghz[] =
	    { 12, 18, 24, 36, 48, 72, 96, 108 };
	const struct ieee80211_rateset *rs = &ni->ni_rates;
	const uint8_t *tbl;
	uint16_t map = 0;
	int i, j, n;

	if (IEEE80211_IS_CHAN_2GHZ(ni->ni_chan)) {
		tbl = rates_2ghz;
		n = nitems(rates_2ghz);
	} else {
		tbl = rates_5ghz;
		n = nitems(rates_5ghz);
	}
	for (i = 0; i < rs->rs_nrates; i++) {
		if (basic && !(rs->rs_rates[i] & IEEE80211_RATE_BASIC))
			continue;
		for (j = 0; j < n; j++) {
			if ((rs->rs_rates[i] & IEEE80211_RATE_VAL) == tbl[j])
				map |= 1 << j;
		}
	}
	return map;
}

/*
 * rtw89_core_get_mgmt_rate / rtw89_core_get_data_rate: the band's lowest
 * rate, or the lowest of `rates' once there is a station. (mac80211's
 * IEEE80211_TX_CTL_NO_CCK_RATE is never set for the frames net80211
 * sends here, and there is no P2P.)
 */
static uint16_t
rtwb_core_get_lowest_rate(struct rtwb_softc *sc, uint16_t rates)
{
	uint16_t lowest_rate;

	if (sc->sc_chan.band_type == RTW89_BAND_2G)
		lowest_rate = RTW89_HW_RATE_CCK1;
	else
		lowest_rate = RTW89_HW_RATE_OFDM6;
	if (!sc->sc_sta.added || rates == 0)
		return lowest_rate;
	return ffs(rates) - 1 + lowest_rate;
}

/*
 * rtw89_core_tx_update_mgmt_info. The station's MAC ID is the vif's
 * (rtw89_core_tx_get_mac_id), and frames are never sent after DTIM
 * (hiq), so port is 0 and the queue is B0_MGMT.
 */
static void
rtwb_core_tx_update_mgmt_info(struct rtwb_softc *sc,
    struct rtwb_tx_desc_info *desc, struct ieee80211_node *ni)
{
	struct ieee80211com *ic = &sc->sc_ic;

	desc->qsel = RTW89_TX_QSEL_B0_MGMT;
	desc->ch_dma = rtwb_core_get_ch_dma(sc, desc->qsel);
	desc->port = 0;
	desc->mac_id = sc->sc_vif.mac_id;
	desc->hw_ssn_sel = RTW89_MGMT_HW_SSN_SEL;
	desc->hw_seq_mode = RTW89_MGMT_HW_SEQ_MODE;

	/* fixed data rate for mgmt frames */
	desc->en_wd_info = 1;
	desc->use_rate = 1;
	desc->dis_data_fb = 1;
	desc->data_rate = rtwb_core_get_lowest_rate(sc,
	    rtwb_rate_bitmap(ic, ni, 1));
}

/*
 * rtw89_core_tx_update_data_info, rtw89_core_tx_update_he_qos_htc,
 * rtw89_core_tx_update_ampdu_info and rtw89_core_tx_update_llc_hdr.
 * Without HE, rtw89 adds no HT control field and a_ctrl_bsr stays 0
 * (so does vif->last_a_ctrl, and bk is not set for it). QoS data frames
 * of a TID with a TX Block Ack agreement are aggregated (mac80211's
 * IEEE80211_TX_CTL_AMPDU; net80211 adds the QoS field only to those, and
 * never to EAPOL frames). EAPOL frames (rtw89's PACKET_EAPOL, from
 * IEEE80211_TX_CTRL_PORT_CTRL_PROTO) set bk.
 */
static void
rtwb_core_tx_update_data_info(struct rtwb_softc *sc,
    struct rtwb_tx_desc_info *desc, struct mbuf *m, struct ieee80211_node *ni,
    int eapol)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
	u_int hdrlen = ieee80211_get_hdrlen(wh);
	uint8_t tid = 0;

	if (ieee80211_has_qos(wh))
		tid = ieee80211_get_qos(wh) & IEEE80211_QOS_TID;

	desc->ch_dma = rtwb_core_get_ch_dma(sc, rtwb_core_get_qsel(sc, tid));
	desc->tid_indicate = rtwb_core_get_tid_indicate(tid);
	desc->qsel = rtwb_core_get_qsel(sc, tid);
	desc->mac_id = sc->sc_sta.mac_id;
	desc->port = 0;
	desc->stbc = sc->sc_sta.ra.stbc_cap;
	desc->ldpc = sc->sc_sta.ra.ldpc_cap;

	/* enable wd_info for AMPDU */
	desc->en_wd_info = 1;
	if (ieee80211_has_qos(wh) && (sc->sc_sta.ampdu_map & (1 << tid))) {
		desc->agg_en = 1;
		desc->ampdu_density =
		    (ni->ni_ampdu_param & IEEE80211_AMPDU_PARAM_SS) >> 2;
		desc->ampdu_num = sc->sc_sta.ampdu_agg_num[tid] - 1;
	}
	desc->data_retry_lowest_rate = rtwb_core_get_lowest_rate(sc,
	    rtwb_rate_bitmap(ic, ni, 0));

	/* rtw89_core_tx_btc_spec_pkt_notify: PACKET_EAPOL */
	if (eapol)
		desc->bk = 1;

	/*
	 * rtw89_core_tx_update_he_qos_htc: the hardware fills the BSR of
	 * the HT Control field rtwb_tx_he_qos_htc added; a break between
	 * frames with and without one.
	 */
	desc->a_ctrl_bsr = ieee80211_has_htc(wh);
	if (sc->sc_vif.last_a_ctrl != desc->a_ctrl_bsr) {
		sc->sc_vif.last_a_ctrl = desc->a_ctrl_bsr;
		desc->bk = 1;
	}

	/* in units of 2 bytes */
	desc->hdr_llc_len = hdrlen >> 1;
}

/*
 * rtw89_core_tx_update_sec_key: the frame's key is in the security CAM
 * and the hardware encrypts with it. Without hw_sec_hdr the IV is the
 * driver's (rtwb_tx_ccmp_encap), so the descriptor carries no PN.
 */
static void
rtwb_core_tx_update_sec_key(struct rtwb_tx_desc_info *desc,
    const struct rtwb_key *key)
{
	desc->sec_en = 1;
	desc->sec_type = key->type;
	desc->sec_cam_idx = key->sec_cam_idx;
}

/*
 * rtw89_core_tx_update_desc_info for a frame from net80211, with
 * rtw89_core_get_tx_type. `key' is the hardware key that encrypts it, if
 * any. Returns whether the frame is of the MGMT type.
 */
static int
rtwb_core_tx_update_desc_info(struct rtwb_softc *sc,
    struct rtwb_tx_desc_info *desc, struct mbuf *m, struct ieee80211_node *ni,
    const struct rtwb_key *key, int eapol)
{
	struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
	uint8_t type = wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK;
	uint8_t subtype = wh->i_fc[0] & IEEE80211_FC0_SUBTYPE_MASK;

	memset(desc, 0, sizeof(*desc));
	desc->pkt_size = m->m_pkthdr.len;
	desc->seq = letoh16(*(uint16_t *)wh->i_seq) >> IEEE80211_SEQ_SEQ_SHIFT;
	desc->is_bmc = IEEE80211_IS_MULTICAST(wh->i_addr1);
	desc->wd_page = 1;

	/* ieee80211_is_mgmt || ieee80211_is_any_nullfunc */
	if (type == IEEE80211_FC0_TYPE_MGT ||
	    (type == IEEE80211_FC0_TYPE_DATA &&
	    (subtype == IEEE80211_FC0_SUBTYPE_NODATA ||
	    subtype == (IEEE80211_FC0_SUBTYPE_QOS |
	    IEEE80211_FC0_SUBTYPE_NODATA)))) {
		rtwb_core_tx_update_mgmt_info(sc, desc, ni);
		return 1;
	}
	rtwb_core_tx_update_data_info(sc, desc, m, ni, eapol);
	if (key != NULL)
		rtwb_core_tx_update_sec_key(desc, key);
	return 0;
}

/* rtw89_core_fill_txdesc: WD body and, with en_wd_info, WD info. */
void
rtwb_core_fill_txdesc(const struct rtwb_tx_desc_info *desc, void *txdesc)
{
	uint32_t *body = txdesc, *info = body + RTWB_TXWD_BODY_SIZE / 4;

	body[0] = htole32(
	    FIELD_PREP(RTW89_TXWD_BODY0_WD_INFO_EN, desc->en_wd_info) |
	    FIELD_PREP(RTW89_TXWD_BODY0_CHANNEL_DMA, desc->ch_dma) |
	    FIELD_PREP(RTW89_TXWD_BODY0_HDR_LLC_LEN, desc->hdr_llc_len) |
	    FIELD_PREP(RTW89_TXWD_BODY0_WD_PAGE, desc->wd_page) |
	    FIELD_PREP(RTW89_TXWD_BODY0_HW_SSN_SEL, desc->hw_ssn_sel) |
	    FIELD_PREP(RTW89_TXWD_BODY0_HW_SSN_MODE, desc->hw_seq_mode));
	body[2] = htole32(
	    FIELD_PREP(RTW89_TXWD_BODY2_TID_INDICATE, desc->tid_indicate) |
	    FIELD_PREP(RTW89_TXWD_BODY2_QSEL, desc->qsel) |
	    FIELD_PREP(RTW89_TXWD_BODY2_TXPKT_SIZE, desc->pkt_size) |
	    FIELD_PREP(RTW89_TXWD_BODY2_MACID, desc->mac_id));
	body[3] = htole32(
	    FIELD_PREP(RTW89_TXWD_BODY3_SW_SEQ, desc->seq) |
	    FIELD_PREP(RTW89_TXWD_BODY3_AGG_EN, desc->agg_en) |
	    FIELD_PREP(RTW89_TXWD_BODY3_BK, desc->bk));

	if (!desc->en_wd_info)
		return;

	info[0] = htole32(
	    FIELD_PREP(RTW89_TXWD_INFO0_USE_RATE, desc->use_rate) |
	    FIELD_PREP(RTW89_TXWD_INFO0_DATA_RATE, desc->data_rate) |
	    FIELD_PREP(RTW89_TXWD_INFO0_DATA_STBC, desc->stbc) |
	    FIELD_PREP(RTW89_TXWD_INFO0_DATA_LDPC, desc->ldpc) |
	    FIELD_PREP(RTW89_TXWD_INFO0_DISDATAFB, desc->dis_data_fb) |
	    FIELD_PREP(RTW89_TXWD_INFO0_MULTIPORT_ID, desc->port));
	info[1] = htole32(
	    FIELD_PREP(RTW89_TXWD_INFO1_MAX_AGGNUM, desc->ampdu_num) |
	    FIELD_PREP(RTW89_TXWD_INFO1_A_CTRL_BSR, desc->a_ctrl_bsr) |
	    FIELD_PREP(RTW89_TXWD_INFO1_DATA_RTY_LOWEST_RATE,
	    desc->data_retry_lowest_rate));
	info[2] = htole32(
	    FIELD_PREP(RTW89_TXWD_INFO2_AMPDU_DENSITY, desc->ampdu_density) |
	    FIELD_PREP(RTW89_TXWD_INFO2_SEC_TYPE, desc->sec_type) |
	    FIELD_PREP(RTW89_TXWD_INFO2_SEC_HW_ENC, desc->sec_en) |
	    FIELD_PREP(RTW89_TXWD_INFO2_SEC_CAM_IDX, desc->sec_cam_idx));
	/* info3: no TX report requested (RTW89_TXWD_INFO3_SPE_RPT) */
	info[4] = htole32(
	    FIELD_PREP(RTW89_TXWD_INFO4_RTS_EN, !desc->is_bmc) |
	    FIELD_PREP(RTW89_TXWD_INFO4_HW_RTS_EN, 1));
}

/*
 * The part of rtw89_core_tx_btc_spec_pkt_notify after the LLC header:
 * `off' is where the frame's network layer header starts, `len' its
 * length as an 802.11 frame.
 */
static int
rtwb_tx_spec_pkt_type(struct mbuf *m, uint16_t type, u_int off, u_int len)
{
	struct ip ip;
	struct udphdr uh;

	switch (type) {
	case ETHERTYPE_EAPOL:
		return BTC_PKT_EAPOL;
	case ETHERTYPE_ARP:
		return BTC_PKT_ARP;
	case ETHERTYPE_IP:
		break;
	default:
		return BTC_PKT_NONE;
	}

	if (m->m_pkthdr.len < off + sizeof(ip))
		return BTC_PKT_NONE;
	m_copydata(m, off, sizeof(ip), &ip);
	if (ip.ip_p == IPPROTO_ICMP)
		return BTC_PKT_ICMP;
	if (ip.ip_p != IPPROTO_UDP)
		return BTC_PKT_NONE;
	off += ip.ip_hl << 2;
	if (m->m_pkthdr.len < off + sizeof(uh))
		return BTC_PKT_NONE;
	m_copydata(m, off, sizeof(uh), &uh);
	if (((uh.uh_sport == htons(67) && uh.uh_dport == htons(68)) ||
	    (uh.uh_sport == htons(68) && uh.uh_dport == htons(67))) &&
	    len > 282)
		return BTC_PKT_DHCP;
	return BTC_PKT_NONE;
}

/*
 * rtw89_core_tx_btc_spec_pkt_notify: which of the frames coex is told
 * about (BTC_PKT_*) a data frame, not yet encrypted, is. rtw89's DHCP
 * frames are longer than 282 bytes, 802.11 header (and CCMP header)
 * included; DHCP messages are at least 300 bytes of BOOTP alone.
 */
static int
rtwb_tx_spec_pkt(struct mbuf *m)
{
	const struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
	struct llc llc;
	u_int off;

	if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) !=
	    IEEE80211_FC0_TYPE_DATA ||
	    (wh->i_fc[0] & IEEE80211_FC0_SUBTYPE_NODATA))
		return BTC_PKT_NONE;
	/* rtwb_tx_amsdu packs only BTC_PKT_NONE frames */
	if (ieee80211_has_qos(wh) &&
	    (ieee80211_get_qos(wh) & IEEE80211_QOS_AMSDU))
		return BTC_PKT_NONE;
	off = ieee80211_get_hdrlen(wh);
	if (m->m_pkthdr.len < off + LLC_SNAPFRAMELEN)
		return BTC_PKT_NONE;
	m_copydata(m, off, LLC_SNAPFRAMELEN, &llc);
	if (llc.llc_dsap != LLC_SNAP_LSAP || llc.llc_ssap != LLC_SNAP_LSAP ||
	    llc.llc_control != LLC_UI)
		return BTC_PKT_NONE;
	return rtwb_tx_spec_pkt_type(m, ntohs(llc.llc_snap.ether_type),
	    off + LLC_SNAPFRAMELEN, m->m_pkthdr.len);
}

/*
 * The same for an Ethernet frame still in the send queue, as it would
 * be once net80211 encapsulated it in a QoS data frame.
 */
static int
rtwb_tx_spec_pkt_ether(struct mbuf *m)
{
	struct ether_header eh;

	if (m->m_pkthdr.len < sizeof(eh))
		return BTC_PKT_NONE;
	m_copydata(m, 0, sizeof(eh), &eh);
	return rtwb_tx_spec_pkt_type(m, ntohs(eh.ether_type), sizeof(eh),
	    m->m_pkthdr.len - sizeof(eh) + sizeof(struct ieee80211_qosframe) +
	    LLC_SNAPFRAMELEN);
}


/*
 * The CCMP header of a frame the hardware encrypts, which mac80211
 * builds for rtw89 (IEEE80211_KEY_FLAG_GENERATE_IV). The hardware
 * appends the MIC.
 */
static struct mbuf *
rtwb_tx_ccmp_encap(struct mbuf *m, struct ieee80211_key *k)
{
	struct mbuf *n;
	uint8_t *ivp;
	int off;

	n = m_makespace(m, ieee80211_get_hdrlen(mtod(m,
	    struct ieee80211_frame *)), IEEE80211_CCMP_HDRLEN, &off);
	if (n == NULL) {
		m_freem(m);
		return NULL;
	}
	ivp = mtod(n, uint8_t *) + off;
	k->k_tsc++;
	ivp[0] = k->k_tsc;
	ivp[1] = k->k_tsc >> 8;
	ivp[2] = 0;
	ivp[3] = k->k_id << 6 | IEEE80211_WEP_EXTIV;
	ivp[4] = k->k_tsc >> 16;
	ivp[5] = k->k_tsc >> 24;
	ivp[6] = k->k_tsc >> 32;
	ivp[7] = k->k_tsc >> 40;
	return m;
}

/*
 * rtw89_core_tx_update_he_qos_htc: a QoS data frame to an HE AP carries
 * an HE HT Control field, the CAS A-Control (or htc_template), whose
 * buffer status report the hardware fills in (a_ctrl_bsr), so the AP
 * schedules our uplink in its trigger frames. Not for frames coex
 * watches (DHCP, ARP, EAPOL, ICMP: AP interoperability issues), nor at
 * rates the firmware might drop to legacy for. The field goes after
 * the QoS Control field, before the CCMP header if any; the CCMP AAD
 * leaves out both it and the Order bit, so the hardware-built MIC and
 * the PN are unaffected. Frames net80211 encrypts are left alone.
 */
static struct mbuf *
rtwb_tx_he_qos_htc(struct rtwb_softc *sc, struct mbuf *m, int pkt, int swenc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct rtwb_sta *sta = &sc->sc_sta;
	struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
	struct mbuf *n;
	uint8_t *qos;
	uint32_t htc;
	int off;

	if (pkt != BTC_PKT_NONE || swenc || !sta->he ||
	    ic->ic_opmode != IEEE80211_M_STA ||
	    sta->ra_report.might_fallback_legacy ||
	    (wh->i_fc[0] & (IEEE80211_FC0_TYPE_MASK |
	    IEEE80211_FC0_SUBTYPE_MASK)) !=
	    (IEEE80211_FC0_TYPE_DATA | IEEE80211_FC0_SUBTYPE_QOS) ||
	    ieee80211_has_htc(wh))
		return m;

	n = m_makespace(m, ieee80211_get_hdrlen(wh), RTWB_HT_CTL_LEN,
	    &off);
	if (n == NULL) {
		m_freem(m);
		return NULL;
	}
	htc = sta->htc_template ? sta->htc_template :
	    htole32(FIELD_PREP(RTW89_HTC_MASK_VARIANT, RTW89_HTC_VARIANT_HE) |
	    FIELD_PREP(RTW89_HTC_MASK_CTL_ID, RTW89_HTC_VARIANT_HE_CID_CAS));
	memcpy(mtod(n, uint8_t *) + off, &htc, sizeof(htc));

	/* m_makespace leaves the header where it was */
	wh = mtod(m, struct ieee80211_frame *);
	qos = ieee80211_has_addr4(wh) ?
	    ((struct ieee80211_qosframe_addr4 *)wh)->i_qos :
	    ((struct ieee80211_qosframe *)wh)->i_qos;
	qos[0] |= IEEE80211_QOS_EOSP;
	wh->i_fc[1] |= IEEE80211_FC1_ORDER;
	return m;
}

/*
 * Whether ieee80211_classify would give an Ethernet frame the best effort
 * user priority (0) without counting it against its video and voice
 * rate limits: not VLAN tagged, and no DSCP that maps elsewhere.
 */
static int
rtwb_tx_ether_is_be(struct mbuf *m)
{
	struct ether_header eh;
	struct ip ip;
	uint32_t flow;
	uint8_t ds;

	if (m->m_flags & M_VLANTAG)
		return 0;
	m_copydata(m, 0, sizeof(eh), &eh);
	switch (ntohs(eh.ether_type)) {
	case ETHERTYPE_IP:
		if (m->m_pkthdr.len < sizeof(eh) + sizeof(ip))
			return 0;
		m_copydata(m, sizeof(eh), sizeof(ip), &ip);
		if (ip.ip_v != 4)
			return 1;
		ds = ip.ip_tos;
		break;
	case ETHERTYPE_IPV6:
		if (m->m_pkthdr.len < sizeof(eh) + sizeof(flow))
			return 0;
		m_copydata(m, sizeof(eh), sizeof(flow), &flow);
		flow = ntohl(flow);
		if ((flow >> 28) != 6)
			return 1;
		ds = (flow >> 20) & 0xff;
		break;
	default:
		return 1;
	}
	switch (ds & 0xfc) {
	case IPTOS_DSCP_CS7:
	case IPTOS_DSCP_CS6:
	case IPTOS_DSCP_EF:
	case IPTOS_DSCP_VA:
	case IPTOS_DSCP_CS5:
	case IPTOS_DSCP_AF41:
	case IPTOS_DSCP_AF42:
	case IPTOS_DSCP_AF43:
	case IPTOS_DSCP_CS4:
	case IPTOS_DSCP_AF31:
	case IPTOS_DSCP_AF32:
	case IPTOS_DSCP_AF33:
	case IPTOS_DSCP_CS3:
	case IPTOS_DSCP_CS1:
		return 0;
	default:
		return 1;
	}
}

/*
 * Whether rtwb_tx_amsdu may pack Ethernet frame `m' behind a head frame
 * to `da'.
 */
static int
rtwb_tx_amsdu_follower(struct mbuf *m, const uint8_t *da)
{
	struct ether_header eh;

	if (m->m_pkthdr.len < sizeof(eh))
		return 0;
	m_copydata(m, 0, sizeof(eh), &eh);
	return memcmp(eh.ether_dhost, da, ETHER_ADDR_LEN) == 0 &&
	    rtwb_tx_ether_is_be(m) &&
	    rtwb_tx_spec_pkt_ether(m) == BTC_PKT_NONE;
}

/*
 * mac80211's TX A-MSDU (ieee80211_amsdu_aggregate, for rtw89's
 * IEEE80211_HW_TX_AMSDU), which net80211 has no counterpart of: frames
 * waiting in the send queue behind `m', a best effort QoS data frame of
 * an agreement that allows A-MSDUs, go out in one MPDU with it. As in
 * mac80211, the A-MSDU stays within the AP's MPDU size, the rate's
 * limit (rtwb_phy_max_amsdu_len, up to the chip's 5000 bytes) and the
 * AP's subframe limit. Frames coex is told about stay single, so its
 * view of DHCP, ARP, EAPOL and ICMP is rtw89's, and only frames the
 * hardware encrypts are packed. Where mac80211 packs frames of one flow,
 * here any best effort frames to the head's (unicast) destination go
 * together. Each subframe is the MSDU's Ethernet addresses and length,
 * then its LLC header and payload, padded to 4 bytes. Without A-MSDUs, a TCP ACK costs a whole MPDU of the 64 in an
 * A-MPDU (net80211's TX Block Ack window); with them, a download's ACKs
 * no longer overflow the send queue, and an upload's A-MPDUs carry three
 * times the data.
 */
static struct mbuf *
rtwb_tx_amsdu(struct rtwb_softc *sc, struct mbuf *m, struct ieee80211_node *ni)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	struct rtwb_sta *sta = &sc->sc_sta;
	struct ieee80211_qosframe *qwh = mtod(m, struct ieee80211_qosframe *);
	const u_int hdrlen = sizeof(*qwh);
	struct mbuf_list ml = MBUF_LIST_INITIALIZER();
	struct mbuf *a, *n;
	struct ether_header eh;
	struct llc *llc;
	uint8_t *p;
	u_int maxlen, len, sublen, pad, nsub;

	/* Before the first RA report, the chip's limit. */
	maxlen = MIN(sta->max_amsdu_len, sta->max_rc_amsdu_len ?
	    sta->max_rc_amsdu_len : RTWB_MAX_AMSDU_LIMIT);
	if (ic->ic_opmode != IEEE80211_M_STA || ni != ic->ic_bss ||
	    maxlen <= m->m_pkthdr.len + ETHER_HDR_LEN ||
	    ifq_empty(&ifp->if_snd) || m->m_len < hdrlen ||
	    (qwh->i_fc[0] & (IEEE80211_FC0_TYPE_MASK |
	    IEEE80211_FC0_SUBTYPE_MASK)) !=
	    (IEEE80211_FC0_TYPE_DATA | IEEE80211_FC0_SUBTYPE_QOS) ||
	    (qwh->i_fc[1] & IEEE80211_FC1_DIR_MASK) != IEEE80211_FC1_DIR_TODS ||
	    IEEE80211_IS_MULTICAST(qwh->i_addr3) ||
	    (qwh->i_qos[0] & IEEE80211_QOS_TID) != 0 ||
	    ni->ni_tx_ba[0].ba_state != IEEE80211_BA_AGREED ||
	    !(sta->amsdu_tidmask & 1) ||
	    rtwb_tx_spec_pkt(m) != BTC_PKT_NONE)
		return m;
	if ((qwh->i_fc[1] & IEEE80211_FC1_PROTECTED) &&
	    rtwb_cam_hw_key(sc, ieee80211_get_txkey(ic,
	    (struct ieee80211_frame *)qwh, ni)) == NULL)
		return m;

	/*
	 * Room for the CCMP header and HT Control field, which
	 * m_makespace then makes by moving the 802.11 header forward.
	 */
	a = MCLGETL(NULL, M_DONTWAIT, RTWB_AMSDU_HEADROOM + maxlen);
	if (a == NULL)
		return m;

	/* The head frame's subframe: header, LLC and payload. */
	len = m->m_pkthdr.len + ETHER_HDR_LEN;
	for (nsub = 1; sta->max_amsdu_subframes == 0 ||
	    nsub < sta->max_amsdu_subframes; nsub++) {
		if ((n = ifq_deq_begin(&ifp->if_snd)) == NULL)
			break;
		sublen = n->m_pkthdr.len + LLC_SNAPFRAMELEN;
		pad = -(len - hdrlen) & 3;
		if (len + pad + sublen > maxlen ||
		    !rtwb_tx_amsdu_follower(n, qwh->i_addr3)) {
			ifq_deq_rollback(&ifp->if_snd, n);
			break;
		}
		ifq_deq_commit(&ifp->if_snd, n);
#if NBPFILTER > 0
		if (ifp->if_bpf != NULL)
			bpf_mtap(ifp->if_bpf, n, BPF_DIRECTION_OUT);
#endif
		ml_enqueue(&ml, n);
		len += pad + sublen;
	}
	if (ml_empty(&ml)) {
		m_freem(a);
		return m;
	}

	a->m_data += RTWB_AMSDU_HEADROOM;
	p = mtod(a, uint8_t *);
	m_copydata(m, 0, hdrlen, p);
	((struct ieee80211_qosframe *)p)->i_qos[0] |= IEEE80211_QOS_AMSDU;
	p += hdrlen;
	/* to the DS: i_addr2 is the source, i_addr3 the destination */
	memcpy(eh.ether_dhost, qwh->i_addr3, ETHER_ADDR_LEN);
	memcpy(eh.ether_shost, qwh->i_addr2, ETHER_ADDR_LEN);
	eh.ether_type = htons(m->m_pkthdr.len - hdrlen);
	memcpy(p, &eh, sizeof(eh));
	m_copydata(m, hdrlen, m->m_pkthdr.len - hdrlen, p + sizeof(eh));
	p += sizeof(eh) + m->m_pkthdr.len - hdrlen;
	while ((n = ml_dequeue(&ml)) != NULL) {
		pad = -(p - mtod(a, uint8_t *) - hdrlen) & 3;
		memset(p, 0, pad);
		p += pad;
		m_copydata(n, 0, sizeof(eh), &eh);
		llc = (struct llc *)(p + sizeof(eh));
		llc->llc_dsap = llc->llc_ssap = LLC_SNAP_LSAP;
		llc->llc_control = LLC_UI;
		llc->llc_snap.org_code[0] = 0;
		llc->llc_snap.org_code[1] = 0;
		llc->llc_snap.org_code[2] = 0;
		llc->llc_snap.ether_type = eh.ether_type;
		eh.ether_type = htons(n->m_pkthdr.len - ETHER_HDR_LEN +
		    LLC_SNAPFRAMELEN);
		memcpy(p, &eh, sizeof(eh));
		p += sizeof(eh) + LLC_SNAPFRAMELEN;
		m_copydata(n, ETHER_HDR_LEN, n->m_pkthdr.len - ETHER_HDR_LEN,
		    p);
		p += n->m_pkthdr.len - ETHER_HDR_LEN;
		m_freem(n);
	}
	a->m_len = a->m_pkthdr.len = p - mtod(a, uint8_t *);
	KASSERT(a->m_len == len);
	m_freem(m);
	sc->sc_stats.tx_amsdu++;
	sc->sc_stats.tx_amsdu_msdu += nsub;
	return a;
}

/*
 * rtw89_core_tx_write and rtw89_core_tx_kick_off: queue one frame,
 * protected frames encrypted first, by the hardware if their key is in
 * the security CAM (data frames only), else by net80211. Consumes `m'
 * always and the reference on `ni' unless it fails.
 */
static int
rtwb_tx(struct rtwb_softc *sc, struct mbuf *m, struct ieee80211_node *ni)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
	struct rtwb_tx_desc_info desc;
	struct ieee80211_key *k;
	const struct rtwb_key *key = NULL;
	int pkt, swenc = 0, error;

	pkt = rtwb_tx_spec_pkt(m);
	rtwb_coex_ntfy_tx_packet(sc, pkt);
	if (wh->i_fc[1] & IEEE80211_FC1_PROTECTED) {
		k = ieee80211_get_txkey(ic, wh, ni);
		if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) ==
		    IEEE80211_FC0_TYPE_DATA)
			key = rtwb_cam_hw_key(sc, k);
		if (key != NULL) {
			m = rtwb_tx_ccmp_encap(m, k);
			sc->sc_stats.tx_hwenc++;
		} else {
			m = ieee80211_encrypt(ic, m, k);
			sc->sc_stats.tx_swenc++;
			swenc = 1;
		}
		if (m == NULL)
			return ENOBUFS;
	}
	if ((m = rtwb_tx_he_qos_htc(sc, m, pkt, swenc)) == NULL)
		return ENOBUFS;

	rtwb_traffic_stats_accu(sc, m, 1);
	/* rtw89_core_tx_wake: the 8852B wakes for MGMT frames only. */
	if (rtwb_core_tx_update_desc_info(sc, &desc, m, ni, key,
	    pkt == BTC_PKT_EAPOL))
		rtwb_mac_notify_wake(sc);
	if ((error = rtwb_pci_tx_write(sc, m, ni, &desc)) != 0) {
		printf("%s: failed to transmit skb to HCI\n", DEVNAME(sc));
		m_freem(m);
		return error;
	}
	rtwb_pci_tx_kick_off(sc, desc.ch_dma);

	if (rtwb_pci_check_and_reclaim_tx_resource(sc, desc.ch_dma) <
	    RTWB_TX_RESERVE) {
		sc->sc_qfullmsk |= 1 << desc.ch_dma;
		ifq_set_oactive(&ifp->if_snd);
	}
	return 0;
}

/*
 * Deviation from net80211, approved for this driver: net80211 never
 * starts TX Block Ack sessions on networks without RSN
 * (ieee80211_can_use_ampdu, a defence against "aggr-inject" frame
 * injection through buggy receivers). rtw89/mac80211 aggregate on open
 * networks too, and without it every frame we send costs a channel
 * access of its own, which caps throughput both ways. So on an open
 * network, rtwb asks net80211 for the session it would otherwise
 * request itself, for the best-effort TID (what ieee80211_classify
 * gives unmarked traffic). Everything else is net80211's: the ADDBA
 * exchange, retries, and QoS encapsulation once agreed.
 */
static void
rtwb_tx_open_addba(struct ieee80211com *ic)
{
	struct ieee80211_node *ni = ic->ic_bss;

	if (ic->ic_opmode != IEEE80211_M_STA ||
	    (ic->ic_flags & IEEE80211_F_RSNON) ||
	    !(ic->ic_flags & IEEE80211_F_QOS) ||
	    !(ni->ni_flags & IEEE80211_NODE_QOS) ||
	    !(ni->ni_flags & IEEE80211_NODE_HT))
		return;
	ieee80211_node_trigger_addba_req(ni, 0);
}

/*
 * Send what net80211 has queued, as mac80211 hands frames to
 * rtw89_ops_tx: management frames in any state, data frames once
 * associated.
 */
void
rtwb_start(struct ifnet *ifp)
{
	struct rtwb_softc *sc = ifp->if_softc;
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_node *ni;
	struct ether_header *eh;
	struct mbuf *m;
	int s;

	if (!(ifp->if_flags & IFF_RUNNING) || ifq_is_oactive(&ifp->if_snd))
		return;

	s = splnet();
	for (;;) {
		if (sc->sc_qfullmsk != 0) {
			ifq_set_oactive(&ifp->if_snd);
			break;
		}

		m = mq_dequeue(&ic->ic_mgtq);
		if (m != NULL) {
			ni = m->m_pkthdr.ph_cookie;
			goto sendit;
		}

		if (ic->ic_state != IEEE80211_S_RUN ||
		    (ic->ic_xflags & IEEE80211_F_TX_MGMT_ONLY))
			break;

		m = ifq_dequeue(&ifp->if_snd);
		if (m == NULL)
			break;
		if (m->m_len < sizeof(*eh) &&
		    (m = m_pullup(m, sizeof(*eh))) == NULL) {
			ifp->if_oerrors++;
			continue;
		}
#if NBPFILTER > 0
		if (ifp->if_bpf != NULL)
			bpf_mtap(ifp->if_bpf, m, BPF_DIRECTION_OUT);
#endif
		rtwb_tx_open_addba(ic);
		if ((m = ieee80211_encap(ifp, m, &ni)) == NULL) {
			ifp->if_oerrors++;
			continue;
		}
		m = rtwb_tx_amsdu(sc, m, ni);
sendit:
#if NBPFILTER > 0
		if (ic->ic_rawbpf != NULL)
			bpf_mtap(ic->ic_rawbpf, m, BPF_DIRECTION_OUT);
#endif
		if (rtwb_tx(sc, m, ni) != 0) {
			ieee80211_release_node(ic, ni);
			ifp->if_oerrors++;
		}
	}
	splx(s);
}

/*
 * After release reports came in: rings with room again take frames,
 * and the output queue restarts once none is full. Called at IPL_NET.
 */
void
rtwb_tx_resume(struct rtwb_softc *sc)
{
	struct ifnet *ifp = &sc->sc_ic.ic_if;
	int txch;

	for (txch = 0; txch < RTWB_TXCH_NUM; txch++) {
		if ((sc->sc_qfullmsk & (1 << txch)) &&
		    rtwb_pci_check_and_reclaim_tx_resource(sc, txch) >=
		    RTWB_TX_RESERVE)
			sc->sc_qfullmsk &= ~(1 << txch);
	}
	if (sc->sc_qfullmsk == 0 && ifq_is_oactive(&ifp->if_snd))
		ifq_restart(&ifp->if_snd);
}
