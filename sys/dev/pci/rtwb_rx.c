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
 * Receive indication (rtw89 core.c rtw89_core_rx and what it calls, with
 * the 8852B's query_ppdu and convert_rpl_to_rssi from rtw8852b_common.c).
 *
 * The hardware reports the PHY status of a PPDU (RSSI, channel) in a
 * separate PPDU_STAT packet that follows the PPDU's frames. Management and
 * data frames are held back until it arrives, matched to it by ppdu_cnt,
 * and then handed to net80211. A change of ppdu_cnt releases whatever is
 * still held, without PHY status.
 *
 * Everything here runs from the interrupt handler at IPL_NET, except
 * rtwb_rx_attach and rtwb_rx_reset. DBCC is never enabled, so every frame
 * comes from PHY_0 and the per-band state of rtw89 exists once. Nothing
 * here touches the chip.
 *
 * Not ported, because nothing here could use it:
 * - the per-station work (rtw89_core_rx_process_phy_ppdu_iter, the
 *   rtw89_core_rx_stats traffic and beacon statistics,
 *   rtw89_core_stats_sta_rx_status, rtw89_core_rx_pkt_hdl for AP power
 *   save);
 * - PN replay checks (rtw89_core_skb_pn_valid) and RX_FLAG_DECRYPTED: no
 *   keys are installed;
 * - scan-offload and MCC channel corrections and rx_freq_from_ie (not
 *   used on the 8852B);
 * - mac80211's VHT/HE radiotap and the encoding flags (LDPC, STBC, BF,
 *   short GI, A-MPDU) and per-chain signals: OpenBSD's radiotap has no
 *   fields for them, so the IEs they come from (IE09, IE10 and parts of
 *   IE01) are not parsed;
 * - rtw89_phy_antdiv_parse: the 2-path 8852B has no antenna diversity.
 */

#include "bpfilter.h"

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/rwlock.h>
#include <sys/task.h>

#include <machine/bus.h>

#if NBPFILTER > 0
#include <net/bpf.h>
#endif
#include <net/if.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>

#include <net80211/ieee80211_var.h>
#include <net80211/ieee80211_radiotap.h>

#include <dev/pci/pcivar.h>

#include <dev/pci/if_rtwbreg.h>
#include <dev/pci/if_rtwbvar.h>

/*
 * What rtw89 records in mac80211's struct ieee80211_rx_status for one
 * frame, limited to what this driver delivers: the channel, the rate and
 * the signal. The channel is kept as a number and band (rtw89 converts it
 * to a frequency right away).
 */
struct rtwb_rx_status {
	uint32_t	mactime;	/* desc free_run_cnt */
	uint8_t		chan;		/* primary channel */
	uint8_t		band;		/* enum rtw89_band */
	uint8_t		rate_mode;	/* DATA_RATE_MODE_* */
	uint8_t		rate_idx;	/* legacy: hardware rate; else MCS */
	uint8_t		bw;		/* MHz */
	uint8_t		he_gi;		/* RTWB_RX_HE_GI_* */
	int8_t		signal;		/* dBm, 0 if unknown */
	uint8_t		decrypted;	/* RX_FLAG_DECRYPTED */
};

/*
 * Frames waiting for the PHY status of their PPDU. rtw89 queues any
 * number; a PPDU holds at most 256 MPDUs (HE A-MPDU), so that many fit.
 */
#define RTWB_RX_PPDU_QLEN	256

struct rtwb_rx_pending {
	struct mbuf		*m;
	struct rtwb_rx_status	st;
};

/* The signal comes last so that it can be left out when unknown. */
struct rtwb_rx_radiotap_header {
	struct ieee80211_radiotap_header wr_ihdr;
	uint64_t	wr_tsft;
	uint8_t		wr_flags;
	uint8_t		wr_rate;
	uint16_t	wr_chan_freq;
	uint16_t	wr_chan_flags;
	int8_t		wr_dbm_antsignal;
} __packed;

#define RTWB_RX_RADIOTAP_PRESENT					\
	((1 << IEEE80211_RADIOTAP_TSFT) |				\
	 (1 << IEEE80211_RADIOTAP_FLAGS) |				\
	 (1 << IEEE80211_RADIOTAP_RATE) |				\
	 (1 << IEEE80211_RADIOTAP_CHANNEL))

struct rtwb_rx_info {
	/* struct rtw89_ppdu_sts_info, PHY_0 only */
	uint8_t			curr_rx_ppdu_cnt;
	int			rx_queue_len;
	struct rtwb_rx_pending	rx_queue[RTWB_RX_PPDU_QLEN];

	/* Frames for net80211, handed to the stack once per ring poll. */
	struct mbuf_list	ml;

	caddr_t			drvbpf;
	struct rtwb_rx_radiotap_header rxtap;
};

/* rtw89 phy.c, for rtw89_decode_chan_idx */
#define RTW89_CH_BASE_IDX_2G		0
#define RTW89_CH_BASE_IDX_5G_FIRST	2
#define RTW89_CH_BASE_IDX_5G_LAST	5
#define RTW89_CH_BASE_IDX_MASK		GENMASK(7, 4)
#define RTW89_CH_OFFSET_MASK		GENMASK(3, 0)

/* rtw8852b_chip_info.ppdu_max_usr */
#define RTWB_PPDU_MAX_USR		4

/* No PPDU seen yet (U8_MAX in rtw89_core_ppdu_sts_init). */
#define RTWB_PPDU_CNT_NONE		0xff

/*
 * NL80211_RATE_INFO_HE_GI_*: rtw89 converts the descriptor's GI/LTF to
 * these for every rate mode and matches frames to PPDUs on them.
 */
#define RTWB_RX_HE_GI_0_8		0
#define RTWB_RX_HE_GI_1_6		1
#define RTWB_RX_HE_GI_3_2		2
#define RTWB_RX_HE_GI_INVALID		0xff

/* The members of struct rtw89_rx_phy_ppdu used on this path. */
struct rtwb_rx_phy_ppdu {
	const uint8_t	*buf;
	uint32_t	len;
	uint16_t	rate;		/* desc data_rate */
	int		to_self;	/* desc addr1_match */
	uint8_t		mac_id;		/* desc mac_id */
	int		valid;
	int		hdr_2_en;
	uint8_t		ie;
	uint8_t		rssi_avg;
	uint8_t		rssi[RF_PATH_NUM_8852BX];
	uint8_t		rpl_avg;
	uint8_t		chan_idx;
	int		has_data;	/* first valid user's RXINFO flags */
	int		has_bcn;
	int		ofdm_has;	/* IE01 parsed: avg_snr is set */
	uint8_t		avg_snr;
};

/* phy_def.physt_ie_len of rtw89_phy_gen_ax */
static const uint8_t rtwb_rx_physt_ie_len[32] = {
	16, 32, 24, 24, 8, 8, 8, 8, VAR_LEN, 8, VAR_LEN, 176, VAR_LEN,
	VAR_LEN, VAR_LEN, VAR_LEN, VAR_LEN, VAR_LEN, 16, 24, VAR_LEN,
	VAR_LEN, VAR_LEN, 0, 24, 24, 24, 24, 32, 32, 32, 32
};

static void
rtwb_rx_to_mac80211(struct rtwb_softc *, const struct rtwb_rx_phy_ppdu *,
    struct rtwb_rx_status *,
    struct mbuf *);

/* rtw89_hw_to_rate_info_bw, in MHz */
static uint8_t
rtwb_rx_hw_to_rate_info_bw(uint8_t hw_bw)
{
	if (hw_bw == RTW89_CHANNEL_WIDTH_160)
		return 160;
	if (hw_bw == RTW89_CHANNEL_WIDTH_80)
		return 80;
	if (hw_bw == RTW89_CHANNEL_WIDTH_40)
		return 40;
	return 20;
}

/* rtw89_rxdesc_to_nl_he_gi */
static uint8_t
rtwb_rx_to_he_gi(struct rtwb_softc *sc, uint8_t gi_ltf, int rx_status)
{
	switch (gi_ltf) {
	case RTW89_GILTF_SGI_4XHE08:
	case RTW89_GILTF_2XHE08:
	case RTW89_GILTF_1XHE08:
		return RTWB_RX_HE_GI_0_8;
	case RTW89_GILTF_2XHE16:
	case RTW89_GILTF_1XHE16:
		return RTWB_RX_HE_GI_1_6;
	case RTW89_GILTF_LGI_4XHE32:
		return RTWB_RX_HE_GI_3_2;
	default:
		DPRINTF(("%s: invalid gi_ltf=%d\n", DEVNAME(sc), gi_ltf));
		return rx_status ? RTWB_RX_HE_GI_3_2 : RTWB_RX_HE_GI_INVALID;
	}
}

/*
 * rtw89_get_data_rate_mode with rtw89_get_data_not_ht_idx,
 * rtw89_get_data_ht_mcs or rtw89_get_data_mcs (AX). The 2-bit mode field
 * holds only the four modes below.
 */
static void
rtwb_rx_data_rate(uint16_t data_rate, uint8_t *mode, uint8_t *idx)
{
	*mode = FIELD_GET(DATA_RATE_MODE_CTRL_MASK, data_rate);
	switch (*mode) {
	case DATA_RATE_MODE_NON_HT:
		*idx = FIELD_GET(DATA_RATE_NOT_HT_IDX_MASK, data_rate);
		break;
	case DATA_RATE_MODE_HT:
		*idx = FIELD_GET(DATA_RATE_HT_IDX_MASK, data_rate);
		break;
	default:	/* VHT, HE */
		*idx = FIELD_GET(DATA_RATE_VHT_HE_IDX_MASK, data_rate);
		break;
	}
}

/*
 * rtw89_core_update_rx_status. A single PHY: the channel is the current
 * one (rtw89_scan_chan_get while the firmware scans, which keeps it up to
 * date). A legacy rate stays the hardware rate index until delivery, as
 * in rtw89.
 */
static void
rtwb_rx_update_rx_status(struct rtwb_softc *sc,
    const struct rtwb_rx_desc_info *desc, struct rtwb_rx_status *st)
{
	memset(st, 0, sizeof(*st));
	st->chan = sc->sc_chan.primary_channel;
	st->band = sc->sc_chan.band_type;
	st->bw = rtwb_rx_hw_to_rate_info_bw(desc->bw);
	rtwb_rx_data_rate(desc->data_rate, &st->rate_mode, &st->rate_idx);
	/* he_gi is used to match ppdu, so we always fill it. */
	st->he_gi = rtwb_rx_to_he_gi(sc, desc->gi_ltf, 1);
	st->mactime = desc->free_run_cnt;
	/* ICV errors have been dropped already. */
	st->decrypted = desc->hw_dec && !desc->sw_dec;
}

/*
 * rtw89_core_stats_sta_rx_status: the last RX rate from the AP, for coex.
 * mac80211's copy of the RX status has no use here. Unlike in rtw89,
 * frames with ICV or CRC errors (whose MAC ID is not to be trusted) have
 * already been dropped.
 */
static void
rtwb_rx_stats_sta_rx_status(struct rtwb_softc *sc,
    const struct rtwb_rx_desc_info *desc)
{
	struct rtwb_sta *sta = &sc->sc_sta;

	if (sta->added && desc->mac_id == sta->mac_id)
		sta->rx_hw_rate = desc->data_rate;
}

/* rtw89_core_rx_ppdu_match */
static int
rtwb_rx_ppdu_match(struct rtwb_softc *sc,
    const struct rtwb_rx_desc_info *desc, const struct rtwb_rx_status *st)
{
	uint8_t mode, rate_idx;

	rtwb_rx_data_rate(desc->data_rate, &mode, &rate_idx);
	return sc->sc_rxinfo->curr_rx_ppdu_cnt == desc->ppdu_cnt &&
	    st->rate_idx == rate_idx &&
	    st->he_gi == rtwb_rx_to_he_gi(sc, desc->gi_ltf, 0) &&
	    st->bw == rtwb_rx_hw_to_rate_info_bw(desc->bw);
}

/*
 * rtw89_core_rx_process_mac_ppdu (AX): skip the MAC info in front of the
 * PHY status, taking the first valid user's has_data/has_bcn flags
 * (they gate the SNR statistics). Unlike rtw89, the length is checked
 * before the header is read.
 */
static int
rtwb_rx_process_mac_ppdu(struct rtwb_softc *sc, struct rtwb_rx_phy_ppdu *phy)
{
	const uint8_t *end = phy->buf + phy->len;
	const uint8_t *phy_sts;
	uint32_t w0, w1, u;
	uint8_t usr_num;
	int i;

	if (phy->len < RTW89_PPDU_MAC_INFO_SIZE)
		return EINVAL;
	w0 = lemtoh32(phy->buf);
	w1 = lemtoh32(phy->buf + 4);

	usr_num = FIELD_GET(RTW89_RXINFO_W0_USR_NUM, w0);
	if (usr_num > RTWB_PPDU_MAX_USR) {
		DPRINTF(("%s: invalid user number (%d) in mac info\n",
		    DEVNAME(sc), usr_num));
		return EINVAL;
	}

	phy_sts = phy->buf + RTW89_PPDU_MAC_INFO_SIZE;
	phy_sts += usr_num * RTW89_PPDU_MAC_INFO_USR_SIZE;
	/* 8-byte alignment */
	if (usr_num & 1)
		phy_sts += RTW89_PPDU_MAC_INFO_USR_SIZE;
	if (w0 & RTW89_RXINFO_W0_RX_CNT_VLD)
		phy_sts += RTW89_PPDU_MAC_RX_CNT_SIZE;
	phy_sts += FIELD_GET(RTW89_RXINFO_W1_PLCP_LEN, w1) << 3;

	if (phy_sts > end)
		return EINVAL;

	for (i = 0; i < usr_num; i++) {
		u = lemtoh32(phy->buf + RTW89_PPDU_MAC_INFO_SIZE +
		    i * RTW89_PPDU_MAC_INFO_USR_SIZE);
		if (!(u & RTW89_RXINFO_USER_MAC_ID_VALID))
			continue;
		phy->has_data = (u & RTW89_RXINFO_USER_DATA) != 0;
		phy->has_bcn = (u & RTW89_RXINFO_USER_BCN) != 0;
		break;
	}

	phy->buf = phy_sts;
	phy->len = end - phy_sts;
	return 0;
}

/*
 * rtw89_core_update_phy_ppdu. Paths C/D do not exist on the 8852B and
 * the v2 header (hdr_2_en) only carries rx_path_en, which is unused.
 */
static void
rtwb_rx_update_phy_ppdu(struct rtwb_rx_phy_ppdu *phy)
{
	uint32_t w0, w1;

	w0 = lemtoh32(phy->buf);
	w1 = lemtoh32(phy->buf + 4);
	phy->ie = FIELD_GET(RTW89_PHY_STS_HDR_W0_IE_MAP, w0);
	phy->rssi_avg = FIELD_GET(RTW89_PHY_STS_HDR_W0_RSSI_AVG, w0);
	phy->rssi[RF_PATH_A] = FIELD_GET(RTW89_PHY_STS_HDR_W1_RSSI_A, w1);
	phy->rssi[RF_PATH_B] = FIELD_GET(RTW89_PHY_STS_HDR_W1_RSSI_B, w1);
	phy->hdr_2_en = (w0 & RTW89_PHY_STS_HDR_W0_HDR_2_EN) != 0;
}

/*
 * rtw89_core_rx_process_phy_ppdu (AX). Unlike rtw89, a buffer shorter
 * than the header is rejected before the header is read.
 */
static int
rtwb_rx_process_phy_ppdu(struct rtwb_softc *sc, struct rtwb_rx_phy_ppdu *phy)
{
	uint32_t w0;

	if (phy->len < PHY_STS_HDR_LEN)
		return EINVAL;
	w0 = lemtoh32(phy->buf);
	if (!(w0 & RTW89_PHY_STS_HDR_W0_VALID))
		return EINVAL;
	if (FIELD_GET(RTW89_PHY_STS_HDR_W0_LEN, w0) << 3 != phy->len) {
		DPRINTF(("%s: phy ppdu len mismatch\n", DEVNAME(sc)));
		return EINVAL;
	}
	rtwb_rx_update_phy_ppdu(phy);
	return 0;
}

/* rtw89_core_get_phy_status_ie_len */
static int
rtwb_rx_phy_status_ie_len(uint32_t iehdr)
{
	uint8_t ie = FIELD_GET(RTW89_PHY_STS_IEHDR_TYPE, iehdr);

	if (rtwb_rx_physt_ie_len[ie] != VAR_LEN)
		return rtwb_rx_physt_ie_len[ie];
	return FIELD_GET(RTW89_PHY_STS_IEHDR_LEN, iehdr) * VAR_LEN_UNIT;
}

/* rtw89_core_parse_phy_status_ie00 (CCK) */
static void
rtwb_rx_parse_phy_status_ie00(const uint8_t *ie, struct rtwb_rx_phy_ppdu *phy)
{
	uint32_t w0 = lemtoh32(ie);

	phy->rpl_avg = FIELD_GET(RTW89_PHY_STS_IE00_W0_RPL, w0) >> 1;
}

/*
 * rtw89_core_parse_phy_status_ie01 (OFDM): channel, RPL, SNR and the
 * CFO sample (the 8852B's cfo_src_fd: frequency domain, S(12,2)).
 */
static void
rtwb_rx_parse_phy_status_ie01(struct rtwb_softc *sc, const uint8_t *ie,
    struct rtwb_rx_phy_ppdu *phy)
{
	uint32_t w0 = lemtoh32(ie), t;
	int16_t cfo;

	phy->chan_idx = FIELD_GET(RTW89_PHY_STS_IE01_W0_CH_IDX, w0);
	if (phy->rate < RTW89_HW_RATE_OFDM6)
		return;
	if (!phy->to_self)
		return;
	phy->rpl_avg = FIELD_GET(RTW89_PHY_STS_IE01_W0_RSSI_AVG_FD, w0);
	phy->avg_snr = FIELD_GET(RTW89_PHY_STS_IE01_W2_AVG_SNR,
	    lemtoh32(ie + 8));
	phy->ofdm_has = 1;

	/* sign conversion for S(12,2) */
	t = FIELD_GET(RTW89_PHY_STS_IE01_W1_FD_CFO, lemtoh32(ie + 4));
	cfo = (int32_t)(t << 20) >> 20;
	rtwb_dm_cfo_parse(sc, cfo, phy->mac_id);
}

/* rtw89_core_process_phy_status_ie */
static void
rtwb_rx_process_phy_status_ie(struct rtwb_softc *sc, const uint8_t *iehdr,
    struct rtwb_rx_phy_ppdu *phy)
{
	uint8_t ie;

	ie = FIELD_GET(RTW89_PHY_STS_IEHDR_TYPE, lemtoh32(iehdr));

	/*
	 * For normal mode, only parse ppdu_sts that are A1-matched, except
	 * for scanning that needs to get chan_idx in IE01.
	 */
	if (!phy->to_self && ie != RTW89_PHYSTS_IE01_CMN_OFDM &&
	    !sc->sc_conf_monitor)
		return;

	switch (ie) {
	case RTW89_PHYSTS_IE00_CMN_CCK:
		rtwb_rx_parse_phy_status_ie00(iehdr, phy);
		break;
	case RTW89_PHYSTS_IE01_CMN_OFDM:
		rtwb_rx_parse_phy_status_ie01(sc, iehdr, phy);
		break;
	default:
		break;
	}
}

/* __rtw8852bx_convert_rpl_to_rssi */
static void
rtwb_rx_convert_rpl_to_rssi(struct rtwb_rx_phy_ppdu *phy)
{
	uint8_t delta = phy->rpl_avg - phy->rssi_avg;
	int i;

	for (i = 0; i < RF_PATH_NUM_8852BX; i++)
		phy->rssi[i] += delta;
	phy->rssi_avg = phy->rpl_avg;
}

/* rtw89_core_rx_parse_phy_sts */
static int
rtwb_rx_parse_phy_sts(struct rtwb_softc *sc, struct rtwb_rx_phy_ppdu *phy)
{
	const uint8_t *pos, *end, *iehdr;
	int ie_len;

	/* for normal mode, mark invalid reports and bypass them */
	if (phy->ie < RTW89_CCK_PKT && !sc->sc_conf_monitor)
		return EINVAL;

	pos = phy->buf + PHY_STS_HDR_LEN;
	if (phy->hdr_2_en)
		pos += PHY_STS_HDR_LEN;
	end = phy->buf + phy->len;
	while (pos < end) {
		iehdr = pos;
		/*
		 * Every IE length is 0 or at least 8, so a tail shorter
		 * than an IE header fails below anyway; fail it here
		 * instead of reading past the buffer.
		 */
		if (end - pos < sizeof(uint32_t))
			return EINVAL;
		ie_len = rtwb_rx_phy_status_ie_len(lemtoh32(iehdr));
		pos += ie_len;
		if (pos > end || ie_len == 0) {
			DPRINTF(("%s: phy status parse failed\n",
			    DEVNAME(sc)));
			return EINVAL;
		}
		rtwb_rx_process_phy_status_ie(sc, iehdr, phy);
	}

	rtwb_rx_convert_rpl_to_rssi(phy);
	return 0;
}

/*
 * ewma_rssi_add of DECLARE_EWMA(rssi, 10, 16), also ewma_snr_add: the
 * average keeps 10 fraction bits and each sample weighs 1/16.
 */
static void
rtwb_rx_ewma_rssi_add(uint32_t *avg, uint8_t val)
{
	if (*avg == 0)
		*avg = (uint32_t)val << 10;
	else
		*avg = ((*avg << 4) - *avg + ((uint32_t)val << 10)) >> 4;
}

/*
 * rtw89_core_rx_process_phy_ppdu_iter for the one station: its average
 * RSSI, which rate adaptation reads (rtwb_sta_rssi), and its average
 * SNR (statistics only; per-path RSSI and EVM are not kept).
 */
static void
rtwb_rx_process_phy_ppdu_sta(struct rtwb_softc *sc,
    const struct rtwb_rx_phy_ppdu *phy)
{
	struct rtwb_sta *sta = &sc->sc_sta;

	if (!sta->added || sta->mac_id != phy->mac_id || !phy->to_self)
		return;
	rtwb_rx_ewma_rssi_add(&sta->avg_rssi, phy->rssi_avg);
	if (phy->ofdm_has && (phy->has_data || phy->has_bcn))
		rtwb_rx_ewma_rssi_add(&sta->avg_snr, phy->avg_snr);
}

/* rtw89_core_rx_process_phy_sts */
static void
rtwb_rx_process_phy_sts(struct rtwb_softc *sc, struct rtwb_rx_phy_ppdu *phy)
{
	/*
	 * Failure is routine (reports marked invalid in normal mode);
	 * rtw89 logs it only under a debug mask, so stay quiet.
	 */
	if (rtwb_rx_parse_phy_sts(sc, phy) == 0)
		phy->valid = 1;
	rtwb_rx_process_phy_ppdu_sta(sc, phy);
}

/*
 * rtw8852bx_fill_freq_with_ppdu with rtw89_decode_chan_idx. The 8852B
 * receives only 2 GHz and 5 GHz, so other base indices (6 GHz, or unused
 * ones that rtw89 would decode to channel 255 and up) are ignored.
 */
static void
rtwb_rx_fill_freq_with_ppdu(const struct rtwb_rx_phy_ppdu *phy,
    struct rtwb_rx_status *st)
{
	/* rtw89_ch_base_table[RTW89_CH_BASE_IDX_5G_FIRST..LAST] */
	static const uint8_t base_5g[] = { 36, 100, 132, 149 };
	uint8_t idx, offset;

	if (phy->chan_idx == 0)
		return;

	idx = FIELD_GET(RTW89_CH_BASE_IDX_MASK, phy->chan_idx);
	offset = FIELD_GET(RTW89_CH_OFFSET_MASK, phy->chan_idx);
	if (idx == RTW89_CH_BASE_IDX_2G) {
		st->chan = offset;
		st->band = RTW89_BAND_2G;
	} else if (idx >= RTW89_CH_BASE_IDX_5G_FIRST &&
	    idx <= RTW89_CH_BASE_IDX_5G_LAST) {
		st->chan = base_5g[idx - RTW89_CH_BASE_IDX_5G_FIRST] +
		    (offset << 1);
		st->band = RTW89_BAND_5G;
	}
}

/*
 * __rtw8852bx_query_ppdu. The per-chain signals have no place in
 * OpenBSD's radiotap, so only the frame's signal is kept.
 */
static void
rtwb_rx_query_ppdu(const struct rtwb_rx_phy_ppdu *phy,
    struct rtwb_rx_status *st)
{
	if (st->signal == 0)
		st->signal = RTWB_RSSI_RAW_TO_DBM(MAX(phy->rssi[RF_PATH_A],
		    phy->rssi[RF_PATH_B]));
	if (phy->valid)
		rtwb_rx_fill_freq_with_ppdu(phy, st);
}

/* rtw89_correct_cck_chan */
static void
rtwb_rx_correct_cck_chan(struct rtwb_softc *sc, struct rtwb_rx_status *st)
{
	const struct rtwb_chan_rcd *rcd = &sc->sc_chan_rcd;

	if (st->band != RTW89_BAND_2G &&
	    st->rate_mode == DATA_RATE_MODE_NON_HT &&
	    st->rate_idx < RTW89_HW_RATE_OFDM6) {
		st->chan = rcd->prev_primary_channel;
		st->band = rcd->prev_band_type;
	}
}

/* rtw89_core_rx_pending_skb */
static void
rtwb_rx_pending_skb(struct rtwb_softc *sc, const struct rtwb_rx_phy_ppdu *phy,
    const struct rtwb_rx_desc_info *desc)
{
	struct rtwb_rx_info *ri = sc->sc_rxinfo;
	struct rtwb_rx_pending *p;
	int i, n;

	if (ri->curr_rx_ppdu_cnt > RTW89_MAX_PPDU_CNT)
		return;

	n = ri->rx_queue_len;
	ri->rx_queue_len = 0;
	for (i = 0; i < n; i++) {
		p = &ri->rx_queue[i];
		if (rtwb_rx_ppdu_match(sc, desc, &p->st))
			rtwb_rx_query_ppdu(phy, &p->st);
		rtwb_rx_correct_cck_chan(sc, &p->st);
		rtwb_rx_to_mac80211(sc, phy, &p->st, p->m);
	}
}

/* rtw89_core_rx_process_ppdu_sts */
static void
rtwb_rx_process_ppdu_sts(struct rtwb_softc *sc,
    const struct rtwb_rx_desc_info *desc, struct mbuf *m)
{
	struct rtwb_rx_phy_ppdu phy;

	memset(&phy, 0, sizeof(phy));
	phy.buf = mtod(m, const uint8_t *);
	phy.len = m->m_len;
	phy.to_self = desc->addr1_match;
	phy.mac_id = desc->mac_id;
	phy.rate = desc->data_rate;

	if (desc->mac_info_valid && rtwb_rx_process_mac_ppdu(sc, &phy) != 0)
		goto out;
	if (rtwb_rx_process_phy_ppdu(sc, &phy) != 0)
		goto out;
	rtwb_rx_process_phy_sts(sc, &phy);
out:
	rtwb_rx_pending_skb(sc, &phy, desc);
	m_freem(m);
}

/* rtw89_core_rx_process_report */
static void
rtwb_rx_process_report(struct rtwb_softc *sc,
    const struct rtwb_rx_desc_info *desc, struct mbuf *m)
{
	switch (desc->pkt_type) {
	case RTW89_CORE_RX_TYPE_C2H:
		sc->sc_stats.rx_c2h++;
		rtwb_fw_c2h_irqsafe(sc, m);
		break;
	case RTW89_CORE_RX_TYPE_PPDU_STAT:
		sc->sc_stats.rx_ppdu_sts++;
		rtwb_rx_process_ppdu_sts(sc, desc, m);
		break;
	default:
		sc->sc_stats.rx_other++;
		DPRINTF(("%s: unhandled pkt_type=%d\n", DEVNAME(sc),
		    desc->pkt_type));
		m_freem(m);
		break;
	}
}

/*
 * The rate checks of mac80211's ieee80211_rx_list() that drop a frame;
 * with the descriptor's field widths only these can fail. A legacy index
 * must name one of the band's rates once rtw89_core_hw_to_sband_rate has
 * converted it, which leaves the 12 hardware rates.
 */
static int
rtwb_rx_rate_valid(const struct rtwb_rx_status *st)
{
	switch (st->rate_mode) {
	case DATA_RATE_MODE_NON_HT:
		return st->rate_idx <= RTW89_HW_RATE_OFDM54;
	case DATA_RATE_MODE_HT:
		return 1;
	default:	/* VHT, HE */
		return st->rate_idx <= 11;
	}
}

#if NBPFILTER > 0
/*
 * The radiotap header mac80211 builds from the RX status, in OpenBSD's
 * fields: TSF, legacy rate (after rtw89_core_hw_to_sband_rate) or
 * 0x80 | MCS, channel, and the signal when there is one.
 */
static void
rtwb_rx_tap(struct rtwb_softc *sc, const struct rtwb_rx_status *st,
    struct mbuf *m)
{
	/* 500 kb/s, by hardware rate RTW89_HW_RATE_CCK1..OFDM54 */
	static const uint8_t legacy_rates[] = {
		2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108
	};
	struct rtwb_rx_info *ri = sc->sc_rxinfo;
	struct rtwb_rx_radiotap_header *tap = &ri->rxtap;
	struct ieee80211com *ic = &sc->sc_ic;
	uint32_t present = RTWB_RX_RADIOTAP_PRESENT;
	uint16_t chan_flags;
	int len = sizeof(*tap);

	tap->wr_tsft = htole64(st->mactime);
	tap->wr_flags = 0;
	if (st->rate_mode != DATA_RATE_MODE_NON_HT)
		tap->wr_rate = 0x80 | st->rate_idx;
	else if (st->band != RTW89_BAND_2G &&
	    st->rate_idx < RTW89_HW_RATE_OFDM6)
		/*
		 * Some control frames' freq (ACKs in this case) are
		 * reported wrong due to FW notify timing; rtw89 reports
		 * the band's lowest rate.
		 */
		tap->wr_rate = legacy_rates[RTW89_HW_RATE_OFDM6];
	else
		tap->wr_rate = legacy_rates[st->rate_idx];

	chan_flags = st->band == RTW89_BAND_2G ? IEEE80211_CHAN_2GHZ :
	    IEEE80211_CHAN_5GHZ;
	tap->wr_chan_freq = htole16(ieee80211_ieee2mhz(st->chan, chan_flags));
	if (ic->ic_channels[st->chan].ic_flags != 0)
		chan_flags = ic->ic_channels[st->chan].ic_flags;
	tap->wr_chan_flags = htole16(chan_flags);

	if (st->signal != 0) {
		present |= 1 << IEEE80211_RADIOTAP_DBM_ANTSIGNAL;
		tap->wr_dbm_antsignal = st->signal;
	} else
		len = offsetof(struct rtwb_rx_radiotap_header,
		    wr_dbm_antsignal);
	tap->wr_ihdr.it_present = htole32(present);
	tap->wr_ihdr.it_len = htole16(len);

	bpf_mtap_hdr(ri->drvbpf, tap, len, m, BPF_DIRECTION_IN);
}
#endif

/*
 * rtw89_core_update_rx_freq_from_ie (rx_freq_from_ie): while the firmware
 * scans, the channel of a beacon or probe response is the one its DS
 * Parameter Set or HT Operation element names, if it has one
 * (cfg80211_get_ies_channel_number looks at the first of each).
 */
static void
rtwb_rx_update_rx_freq_from_ie(struct rtwb_softc *sc, struct mbuf *m,
    struct rtwb_rx_status *st)
{
	const struct ieee80211_frame *wh;
	const uint8_t *frm, *efrm, *ds = NULL, *htop = NULL;
	uint8_t subtype;
	int chan;

	if (!sc->sc_scan.scanning)
		return;

	wh = mtod(m, const struct ieee80211_frame *);
	if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) != IEEE80211_FC0_TYPE_MGT)
		return;
	subtype = wh->i_fc[0] & IEEE80211_FC0_SUBTYPE_MASK;
	if (subtype != IEEE80211_FC0_SUBTYPE_BEACON &&
	    subtype != IEEE80211_FC0_SUBTYPE_PROBE_RESP)
		return;

	/* Elements follow timestamp, beacon interval and capabilities. */
	if (m->m_len <= sizeof(*wh) + 12)
		return;
	frm = (const uint8_t *)&wh[1] + 12;
	efrm = mtod(m, const uint8_t *) + m->m_len;
	while (frm + 2 <= efrm && frm + 2 + frm[1] <= efrm) {
		if (frm[0] == IEEE80211_ELEMID_DSPARMS && ds == NULL)
			ds = frm;
		else if (frm[0] == IEEE80211_ELEMID_HTOP && htop == NULL)
			htop = frm;
		frm += 2 + frm[1];
	}

	if (ds != NULL && ds[1] == 1)
		chan = ds[2];
	else if (htop != NULL && htop[1] >= 22)	/* ieee80211_ht_operation */
		chan = htop[2];			/* primary_chan */
	else
		return;

	st->band = chan > 14 ? RTW89_BAND_5G : RTW89_BAND_2G;
	st->chan = chan;
}

/*
 * The station's average signal as mac80211 keeps it for `iw' ("signal
 * avg"), to compare with Linux: DECLARE_EWMA(signal, 10, 8) of -dBm,
 * over the frames from our AP (ieee80211_rx_h_sta_process).
 */
static void
rtwb_rx_avg_signal(struct rtwb_softc *sc, const struct rtwb_rx_status *st,
    struct mbuf *m)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct rtwb_sta *sta = &sc->sc_sta;
	const struct ieee80211_frame *wh;
	uint32_t val;

	if (!sta->assoc || m->m_len < sizeof(*wh))
		return;
	wh = mtod(m, const struct ieee80211_frame *);
	if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) == IEEE80211_FC0_TYPE_CTL ||
	    !IEEE80211_ADDR_EQ(wh->i_addr2, ic->ic_bss->ni_macaddr))
		return;
	val = (uint32_t)-st->signal << 10;
	if (sta->avg_signal == 0)
		sta->avg_signal = val;
	else
		sta->avg_signal = ((sta->avg_signal << 3) - sta->avg_signal +
		    val) >> 3;
}

/* HE trigger frames (struct ieee80211_trigger) */
#define RTWB_FC0_SUBTYPE_TRIGGER	0x20
#define RTWB_TRIGGER_COMMON_INFO_LEN	8
#define RTWB_TRIGGER_TYPE_MASK		0xf
#define RTWB_TRIGGER_TYPE_BASIC		0x0
#define RTWB_TRIGGER_TYPE_MU_BAR	0x2
#define RTWB_TF_BASIC_USER_INFO_SZ	6
#define RTWB_TF_PAD			0xfff

/*
 * rtw89_stats_trigger_frame: count the Basic and MU-BAR trigger frames
 * of our AP that schedule our uplink (a User Info field with our AID),
 * for UL TB control (rtwb_dm_ul_tb_ctrl_track). The power difference
 * part is for chips other than this one. The frame still has its FCS,
 * which is shorter than a User Info field.
 */
static void
rtwb_rx_stats_trigger_frame(struct rtwb_softc *sc, struct mbuf *m)
{
	struct ieee80211com *ic = &sc->sc_ic;
	const struct rtwb_vif *vif = &sc->sc_vif;
	const struct ieee80211_frame_min *wh;
	const uint8_t *pos, *end;
	uint16_t aid;

	if (m->m_len < sizeof(*wh) + RTWB_TRIGGER_COMMON_INFO_LEN ||
	    vif->net_type == RTW89_NET_TYPE_NO_LINK)
		return;
	wh = mtod(m, const struct ieee80211_frame_min *);
	if (!IEEE80211_ADDR_EQ(wh->i_addr2, ic->ic_bss->ni_bssid))
		return;

	sc->sc_stats.rx_tf_bss++;
	pos = (const uint8_t *)&wh[1];
	switch (pos[0] & RTWB_TRIGGER_TYPE_MASK) {
	case RTWB_TRIGGER_TYPE_BASIC:
	case RTWB_TRIGGER_TYPE_MU_BAR:
		break;
	default:
		return;
	}

	end = mtod(m, const uint8_t *) + m->m_len;
	for (pos += RTWB_TRIGGER_COMMON_INFO_LEN;
	    end - pos >= RTWB_TF_BASIC_USER_INFO_SZ;
	    pos += RTWB_TF_BASIC_USER_INFO_SZ) {
		aid = (pos[0] | pos[1] << 8) & 0xfff;	/* AID12 */
		if (aid == RTWB_TF_PAD)
			break;
		if (aid == vif->aid) {
			sc->sc_tfc.rx_tf_acc++;
			sc->sc_stats.rx_tf_us++;
			break;
		}
	}
}

/*
 * rtw89_core_rx_stats, the parts that act: count unicast data
 * (rtw89_traffic_stats_accu) and, in station mode, trigger frames
 * (rtwb_rx_stats_trigger_frame), and report the signal of each beacon
 * from our BSS to the firmware (rtw89_vif_rx_stats_iter). The frame
 * still has its FCS, as in rtw89. rtw89 reports even when no PPDU status
 * came with the beacon; the command then fails without being sent
 * (rtw89_fw_h2c_rssi_offload).
 */
static void
rtwb_rx_stats_frame(struct rtwb_softc *sc, const struct rtwb_rx_phy_ppdu *phy,
    struct mbuf *m)
{
	struct ieee80211com *ic = &sc->sc_ic;
	const struct ieee80211_frame *wh;

	rtwb_traffic_stats_accu(sc, m, 0);

	if (ic->ic_opmode != IEEE80211_M_STA ||
	    ic->ic_state < IEEE80211_S_AUTH || m->m_len < sizeof(*wh))
		return;
	wh = mtod(m, const struct ieee80211_frame *);
	if ((wh->i_fc[0] & (IEEE80211_FC0_TYPE_MASK |
	    IEEE80211_FC0_SUBTYPE_MASK)) ==
	    (IEEE80211_FC0_TYPE_CTL | RTWB_FC0_SUBTYPE_TRIGGER)) {
		rtwb_rx_stats_trigger_frame(sc, m);
		return;
	}
	if (phy == NULL)
		return;
	if ((wh->i_fc[0] & (IEEE80211_FC0_TYPE_MASK |
	    IEEE80211_FC0_SUBTYPE_MASK)) !=
	    (IEEE80211_FC0_TYPE_MGT | IEEE80211_FC0_SUBTYPE_BEACON) ||
	    !IEEE80211_ADDR_EQ(wh->i_addr3, ic->ic_bss->ni_bssid))
		return;
	rtwb_fw_h2c_rssi_offload(sc, phy->mac_id, phy->rssi_avg);
}

/*
 * A QoS data frame of a TID with an RX Block Ack agreement whose ack
 * policy is 0b10 (802.11ax HTP Ack: an HE AP's DL MU frames, acknowledged
 * in a trigger-based PPDU) is part of the agreement, and mac80211 reorders
 * it (ieee80211_rx_reorder_ampdu skips only No Ack). net80211 reorders
 * only Normal Ack and Block Ack frames and passes these up at once, ahead
 * of frames still held for reordering, which its replay check then drops
 * (seen with a NETGEAR HE AP: bursts of tens of frames per second lost).
 * So such frames are given the Normal Ack policy before net80211 sees
 * them. The acknowledgment is the hardware's, sent already, and the ack
 * policy is not part of the CCMP AAD.
 */
static void
rtwb_rx_htp_ack(struct ieee80211com *ic, struct ieee80211_node *ni,
    struct mbuf *m)
{
	struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
	uint8_t *qos;

	if (ni != ic->ic_bss ||
	    (wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) != IEEE80211_FC0_TYPE_DATA ||
	    !ieee80211_has_qos(wh) || m->m_len < ieee80211_get_hdrlen(wh))
		return;
	qos = ieee80211_has_addr4(wh) ?
	    ((struct ieee80211_qosframe_addr4 *)wh)->i_qos :
	    ((struct ieee80211_qosframe *)wh)->i_qos;
	if ((qos[0] & IEEE80211_QOS_ACK_POLICY_MASK) ==
	    IEEE80211_QOS_ACK_POLICY_NOEXPLACK &&
	    ni->ni_rx_ba[qos[0] & IEEE80211_QOS_TID].ba_state ==
	    IEEE80211_BA_AGREED)
		qos[0] &= ~IEEE80211_QOS_ACK_POLICY_MASK;
}

/*
 * rtw89_core_rx_to_mac80211, with the part of mac80211 that applies:
 * drop frames with a rate it rejects, strip the FCS (rtw89 sets
 * RX_INCLUDES_FCS), tap, and pass the frame to net80211. rxi_rssi is the
 * raw RSSI scale of rtw89 (dBm + MAX_RSSI); 0 means no signal
 * (rtw89_core_validate_rx_signal).
 */
static void
rtwb_rx_to_mac80211(struct rtwb_softc *sc, const struct rtwb_rx_phy_ppdu *phy,
    struct rtwb_rx_status *st, struct mbuf *m)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	struct ieee80211_rxinfo rxi;
	struct ieee80211_frame *wh;
	struct ieee80211_node *ni;

	if (!rtwb_rx_rate_valid(st)) {
		DPRINTF(("%s: invalid rx rate mode %d idx %d\n", DEVNAME(sc),
		    st->rate_mode, st->rate_idx));
		ifp->if_ierrors++;
		m_freem(m);
		return;
	}
	rtwb_rx_stats_frame(sc, phy, m);
	m_adj(m, -IEEE80211_CRC_LEN);
	rtwb_rx_update_rx_freq_from_ie(sc, m, st);

	memset(&rxi, 0, sizeof(rxi));
	/*
	 * Decrypted by the hardware, which leaves the CCMP header and MIC
	 * in place: mac80211 strips the MIC (ccmp_decrypt) and checks the
	 * packet number, and so does net80211 (ieee80211_input_hwdecrypt),
	 * after reordering, given the MIC is gone. Frames without the
	 * Protected bit are taken as they are, as by mac80211. Control
	 * frames are never protected. Protected management frames (with
	 * management frame protection) come with sw_dec set: as for rtw89,
	 * software decrypts them.
	 */
	wh = mtod(m, struct ieee80211_frame *);
	if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) != IEEE80211_FC0_TYPE_CTL &&
	    (wh->i_fc[1] & IEEE80211_FC1_PROTECTED)) {
		if (!st->decrypted) {
			if (ic->ic_state == IEEE80211_S_RUN &&
			    IEEE80211_ADDR_EQ(wh->i_addr2, ic->ic_bss->ni_bssid))
				sc->sc_stats.rx_swdec++;
		} else if (m->m_pkthdr.len < ieee80211_get_hdrlen(wh) +
		    IEEE80211_CCMP_HDRLEN + IEEE80211_CCMP_MICLEN) {
			ifp->if_ierrors++;
			m_freem(m);
			return;
		} else {
			m_adj(m, -IEEE80211_CCMP_MICLEN);
			rxi.rxi_flags |= IEEE80211_RXI_HWDEC;
			sc->sc_stats.rx_hwdec++;
		}
	}
	if (st->signal != 0) {
		rxi.rxi_rssi = MIN(st->signal + MAX_RSSI, ic->ic_max_rssi);
		rtwb_rx_avg_signal(sc, st, m);
	}
	rxi.rxi_tstamp = st->mactime;
	rxi.rxi_chan = st->chan;

#if NBPFILTER > 0
	if (sc->sc_rxinfo->drvbpf != NULL)
		rtwb_rx_tap(sc, st, m);
#endif

	wh = mtod(m, struct ieee80211_frame *);
	ni = ieee80211_find_rxnode(ic, wh);
	rtwb_rx_htp_ack(ic, ni, m);
	ieee80211_inputm(ifp, m, ni, &rxi, &sc->sc_rxinfo->ml);
	ieee80211_release_node(ic, ni);
}

/*
 * After a poll of the RX ring: pass the frames net80211 has taken in to
 * the network stack, in one go (as mac80211 does at the end of a NAPI
 * poll).
 */
void
rtwb_rx_input(struct rtwb_softc *sc)
{
	struct rtwb_rx_info *ri = sc->sc_rxinfo;

	if (!ml_empty(&ri->ml))
		if_input(&sc->sc_ic.ic_if, &ri->ml);
}

/* rtw89_core_flush_ppdu_rx_queue */
static void
rtwb_rx_flush_ppdu_rx_queue(struct rtwb_softc *sc)
{
	struct rtwb_rx_info *ri = sc->sc_rxinfo;
	int i, n;

	n = ri->rx_queue_len;
	ri->rx_queue_len = 0;
	for (i = 0; i < n; i++)
		rtwb_rx_to_mac80211(sc, NULL, &ri->rx_queue[i].st,
		    ri->rx_queue[i].m);
}

/*
 * Whether a frame, FCS included, is long enough for what net80211 reads
 * before its own length checks: ieee80211_find_rxnode reads Address 2 of
 * RTS frames (monitor mode) and Address 3 of management frames. ACK and
 * CTS are the shortest frames.
 */
static int
rtwb_rx_len_ok(struct mbuf *m)
{
	const struct ieee80211_frame *wh;

	if (m->m_len < IEEE80211_ACK_LEN)
		return 0;
	wh = mtod(m, const struct ieee80211_frame *);
	if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) != IEEE80211_FC0_TYPE_CTL)
		return m->m_len >= sizeof(*wh) + IEEE80211_CRC_LEN;
	if ((wh->i_fc[0] & IEEE80211_FC0_SUBTYPE_MASK) ==
	    IEEE80211_FC0_SUBTYPE_RTS)
		return m->m_len >= IEEE80211_MIN_LEN;
	return 1;
}

/* Link statistics: the MPDU count of the PPDU that just ended. */
static void
rtwb_rx_stats_ppdu_end(struct rtwb_softc *sc)
{
	struct rtwb_stats *ss = &sc->sc_stats;
	int bin;

	if (ss->rx_ppdu_frames == 0)
		return;
	bin = MIN(flsl(ss->rx_ppdu_frames) - 1, nitems(ss->rx_ampdu_hist) - 1);
	ss->rx_ampdu_hist[bin]++;
	ss->rx_ppdu_frames = 0;
}

/* Link statistics: a data frame addressed to us. */
static void
rtwb_rx_stats(struct rtwb_softc *sc, const struct rtwb_rx_desc_info *desc)
{
	struct rtwb_stats *ss = &sc->sc_stats;
	uint8_t mode, nss, mcs;

	if (!desc->addr1_match ||
	    desc->frame_type != RTW89_RX_TYPE_DATA)
		return;
	ss->rx_ppdu_frames++;
	mode = FIELD_GET(DATA_RATE_MODE_CTRL_MASK, desc->data_rate);
	if (mode == DATA_RATE_MODE_NON_HT) {
		ss->rx_legacy++;
		return;
	}
	if (desc->gi_ltf != RTW89_GILTF_LGI_4XHE32)
		ss->rx_sgi++;
	if (mode == DATA_RATE_MODE_HT) {
		ss->rx_ht++;
		return;
	}
	nss = FIELD_GET(DATA_RATE_VHT_HE_NSS_MASK, desc->data_rate);
	mcs = FIELD_GET(DATA_RATE_VHT_HE_IDX_MASK, desc->data_rate);
	if (nss >= 2)
		return;
	if (mode == DATA_RATE_MODE_HE && mcs < nitems(ss->rx_he[0]))
		ss->rx_he[nss][mcs]++;
	else if (mode == DATA_RATE_MODE_VHT && mcs < nitems(ss->rx_vht[0]))
		ss->rx_vht[nss][mcs]++;
}

/*
 * rtw89_core_skb_pn_valid: a QoS data frame the hardware decrypted, of a
 * TID with an RX Block Ack session, whose packet number is newer than the
 * last one seen while its sequence number is older, is dropped before
 * reordering. (A workaround rtw89 applies on all AX chips.) Frames whose
 * packet number is not newer are left to net80211's replay check.
 */
static int
rtwb_rx_pn_valid(struct rtwb_softc *sc, const struct rtwb_rx_desc_info *desc,
    struct mbuf *m)
{
	struct rtwb_sta *sta = &sc->sc_sta;
	const struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
	const uint8_t *ivp;
	int64_t pn;
	uint16_t sn;
	u_int hdrlen;
	uint8_t tid;

	if (!ieee80211_has_qos(wh))
		return 1;
	if (!desc->hw_dec || !desc->addr1_match)
		return 1;
	if (!sta->assoc || desc->mac_id != sta->mac_id)
		return 1;
	tid = ieee80211_get_qos(wh) & IEEE80211_QOS_TID;
	if (!(sta->rx_pn_started & (1 << tid)))
		return 1;
	if (desc->sec_type != RTW89_SEC_KEY_TYPE_CCMP128)
		return 1;
	hdrlen = ieee80211_get_hdrlen(wh);
	if (m->m_len < hdrlen + IEEE80211_CCMP_HDRLEN)
		return 1;

	ivp = mtod(m, const uint8_t *) + hdrlen;
	pn = (int64_t)ivp[0] | (int64_t)ivp[1] << 8 |
	    (int64_t)ivp[4] << 16 | (int64_t)ivp[5] << 24 |
	    (int64_t)ivp[6] << 32 | (int64_t)ivp[7] << 40;
	sn = letoh16(*(const uint16_t *)wh->i_seq) >> IEEE80211_SEQ_SEQ_SHIFT;
	if (pn > sta->rx_last_pn[tid]) {
		/* ieee80211_sn_less(mpdu_sn, last_sn) */
		if (sta->rx_last_pn[tid] != -1 &&
		    ((sn - sta->rx_last_sn[tid]) & RTWB_SN_MASK) >
		    (RTWB_SN_MASK + 1) / 2)
			return 0;
		sta->rx_last_sn[tid] = sn;
		sta->rx_last_pn[tid] = pn;
	}
	return 1;
}

/*
 * rtw89_core_rx: a received packet, by type. Consumes the mbuf, which
 * holds the packet in one contiguous buffer.
 */
void
rtwb_rx(struct rtwb_softc *sc, struct rtwb_rx_desc_info *desc,
    struct mbuf *m)
{
	struct rtwb_rx_info *ri = sc->sc_rxinfo;
	struct rtwb_rx_status st;

	if (desc->pkt_type != RTW89_CORE_RX_TYPE_WIFI) {
		rtwb_rx_process_report(sc, desc, m);
		return;
	}
	sc->sc_stats.rx_wifi++;

	if (ri->curr_rx_ppdu_cnt != desc->ppdu_cnt) {
		rtwb_rx_flush_ppdu_rx_queue(sc);
		ri->curr_rx_ppdu_cnt = desc->ppdu_cnt;
		rtwb_rx_stats_ppdu_end(sc);
	}

	/*
	 * rtw89 flags ICV and CRC errors RX_FLAG_FAILED_FCS_CRC, which
	 * mac80211 drops (FCSFAIL is not enabled).
	 */
	if (desc->icv_err || desc->crc32_err || !rtwb_rx_len_ok(m)) {
		if (desc->icv_err || desc->crc32_err)
			sc->sc_stats.rx_crc++;
		sc->sc_ic.ic_if.if_ierrors++;
		m_freem(m);
		return;
	}

	rtwb_rx_update_rx_status(sc, desc, &st);
	rtwb_rx_stats_sta_rx_status(sc, desc);
	rtwb_rx_stats(sc, desc);

	if (!rtwb_rx_pn_valid(sc, desc, m)) {
		sc->sc_stats.rx_pn_drop++;
		m_freem(m);
		return;
	}

	if (desc->long_rxdesc &&
	    (BIT(desc->frame_type) & PPDU_FILTER_BITMAP)) {
		/* Full only if the hardware misreports; don't drop frames. */
		if (ri->rx_queue_len == RTWB_RX_PPDU_QLEN)
			rtwb_rx_flush_ppdu_rx_queue(sc);
		ri->rx_queue[ri->rx_queue_len].m = m;
		ri->rx_queue[ri->rx_queue_len].st = st;
		ri->rx_queue_len++;
	} else
		rtwb_rx_to_mac80211(sc, NULL, &st, m);
}

/*
 * rtw89_core_ppdu_sts_init, also freeing frames still held. Called with
 * the interrupt quiet or from process context; never from net80211's
 * input path.
 */
void
rtwb_rx_reset(struct rtwb_softc *sc)
{
	struct rtwb_rx_info *ri = sc->sc_rxinfo;
	int i, s;

	s = splnet();
	for (i = 0; i < ri->rx_queue_len; i++)
		m_freem(ri->rx_queue[i].m);
	ri->rx_queue_len = 0;
	ml_purge(&ri->ml);
	ri->curr_rx_ppdu_cnt = RTWB_PPDU_CNT_NONE;
	splx(s);
}

/* Called once from attach, after ieee80211_ifattach. */
void
rtwb_rx_attach(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;

	sc->sc_rxinfo = malloc(sizeof(*sc->sc_rxinfo), M_DEVBUF,
	    M_WAITOK | M_ZERO);
	ml_init(&sc->sc_rxinfo->ml);
	rtwb_rx_reset(sc);

	ic->ic_max_rssi = MAX_RSSI;
#if NBPFILTER > 0
	bpfattach(&sc->sc_rxinfo->drvbpf, &ic->ic_if, DLT_IEEE802_11_RADIO,
	    sizeof(struct ieee80211_frame) + IEEE80211_RADIOTAP_HDRLEN);
#endif
}
