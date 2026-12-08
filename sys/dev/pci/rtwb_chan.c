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
 * Channel switching (rtw89 chan.c, core.c __rtw89_set_channel, rtw8852b.c
 * set_channel/set_channel_help, rtw8852b_common.c set_channel_mac/bb and
 * rtw8852b_rfk.c set_channel_rf).
 *
 * Only 2 GHz and 5 GHz exist on the 8852B, and DBCC is never enabled, so
 * there is one channel context on MAC_0/PHY_0. Register reads that rtw89
 * makes only for debug messages are kept, as in rtwb_rfk.c.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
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

#include <dev/pci/rtwb_rfkpriv.h>

/* rtw89_get_subband_type (2 GHz and 5 GHz) */
static uint8_t
rtwb_chan_subband_type(uint8_t band, uint8_t center_chan)
{
	if (band != RTW89_BAND_5G)
		return RTW89_CH_2G;
	if (center_chan >= 100 && center_chan <= 144)
		return RTW89_CH_5G_BAND_3;
	if (center_chan >= 149 && center_chan <= 177)
		return RTW89_CH_5G_BAND_4;
	return RTW89_CH_5G_BAND_1;
}

/* rtw89_get_tx_comp_band (2 GHz and 5 GHz) */
static uint8_t
rtwb_chan_tx_comp_band(uint8_t band, uint8_t center_chan)
{
	if (band != RTW89_BAND_5G)
		return RTW89_TX_COMP_BAND_2GHZ;
	if (center_chan < 149)
		return RTW89_TX_COMP_BAND_5GHZ_L;
	return RTW89_TX_COMP_BAND_5GHZ_H;
}

/* rtw89_get_primary_chan_idx */
static uint8_t
rtwb_chan_primary_chan_idx(uint8_t bw, uint32_t center_freq,
    uint32_t primary_freq)
{
	uint32_t offset;

	switch (bw) {
	case RTW89_CHANNEL_WIDTH_40:
		if (primary_freq > center_freq)
			return RTW89_SC_20_UPPER;
		return RTW89_SC_20_LOWER;
	case RTW89_CHANNEL_WIDTH_80:
	case RTW89_CHANNEL_WIDTH_160:
		if (primary_freq > center_freq) {
			offset = (primary_freq - center_freq - 10) / 20;
			return RTW89_SC_20_UPPER + offset * 2;
		}
		offset = (center_freq - primary_freq - 10) / 20;
		return RTW89_SC_20_LOWER + offset * 2;
	default:
		return RTW89_SC_DONT_CARE;
	}
}

/* rtw89_get_primary_sb_idx */
static uint8_t
rtwb_chan_primary_sb_idx(uint8_t central_ch, uint8_t pri_ch, uint8_t bw)
{
	static const uint8_t prisb_cal_ofst[RTW89_CHANNEL_WIDTH_ORDINARY_NUM] = {
		0, 2, 6, 14, 30
	};

	if (bw >= RTW89_CHANNEL_WIDTH_ORDINARY_NUM)
		return 0;

	return (prisb_cal_ofst[bw] + pri_ch - central_ch) / 4;
}

/* rtw89_chan_create */
void
rtwb_chan_create(struct rtwb_chan *chan, uint8_t center_chan,
    uint8_t primary_chan, uint8_t band, uint8_t bandwidth)
{
	u_int flags = band == RTW89_BAND_2G ? IEEE80211_CHAN_2GHZ :
	    IEEE80211_CHAN_5GHZ;
	uint32_t center_freq, primary_freq;

	memset(chan, 0, sizeof(*chan));
	chan->channel = center_chan;
	chan->primary_channel = primary_chan;
	chan->band_type = band;
	chan->band_width = bandwidth;

	center_freq = ieee80211_ieee2mhz(center_chan, flags);
	primary_freq = ieee80211_ieee2mhz(primary_chan, flags);

	chan->freq = center_freq;
	chan->subband_type = rtwb_chan_subband_type(band, center_chan);
	chan->tx_comp_band = rtwb_chan_tx_comp_band(band, center_chan);
	chan->pri_ch_idx = rtwb_chan_primary_chan_idx(bandwidth, center_freq,
	    primary_freq);
	chan->pri_sb_idx = rtwb_chan_primary_sb_idx(center_chan, primary_chan,
	    bandwidth);
	chan->rfsi_band = band == RTW89_BAND_2G ? RFSI_CTRL_BAND_2GHZ :
	    RFSI_CTRL_BAND_5_6GHZ;
}

/* rtw89_phy_get_txsc (bandwidths up to 80 MHz) */
static uint8_t
rtwb_chan_get_txsc(const struct rtwb_chan *chan, uint8_t dbw)
{
	uint8_t cbw = chan->band_width;
	uint8_t pri_ch = chan->primary_channel;
	uint8_t central_ch = chan->channel;
	uint8_t txsc_idx = 0;

	if (cbw == dbw || cbw == RTW89_CHANNEL_WIDTH_20)
		return txsc_idx;

	switch (cbw) {
	case RTW89_CHANNEL_WIDTH_40:
		txsc_idx = pri_ch > central_ch ? 1 : 2;
		break;
	case RTW89_CHANNEL_WIDTH_80:
		if (dbw == RTW89_CHANNEL_WIDTH_20) {
			if (pri_ch > central_ch)
				txsc_idx = (pri_ch - central_ch) >> 1;
			else
				txsc_idx = ((central_ch - pri_ch) >> 1) + 1;
		} else {
			txsc_idx = pri_ch > central_ch ? 9 : 10;
		}
		break;
	}

	return txsc_idx;
}

/* __rtw8852bx_set_channel_mac (MAC_0) */
static void
rtwb_chan_set_channel_mac(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	uint8_t txsc20 = 0, txsc40 = 0;

	switch (chan->band_width) {
	case RTW89_CHANNEL_WIDTH_80:
		txsc40 = rtwb_chan_get_txsc(chan, RTW89_CHANNEL_WIDTH_40);
		/* FALLTHROUGH */
	case RTW89_CHANNEL_WIDTH_40:
		txsc20 = rtwb_chan_get_txsc(chan, RTW89_CHANNEL_WIDTH_20);
		break;
	}

	switch (chan->band_width) {
	case RTW89_CHANNEL_WIDTH_80:
		rtwb_write8_mask(sc, R_AX_WMAC_RFMOD, B_AX_WMAC_RFMOD_MASK,
		    BIT(1));
		rtwb_write32(sc, R_AX_TX_SUB_CARRIER_VALUE,
		    txsc20 | (txsc40 << 4));
		break;
	case RTW89_CHANNEL_WIDTH_40:
		rtwb_write8_mask(sc, R_AX_WMAC_RFMOD, B_AX_WMAC_RFMOD_MASK,
		    BIT(0));
		rtwb_write32(sc, R_AX_TX_SUB_CARRIER_VALUE, txsc20);
		break;
	case RTW89_CHANNEL_WIDTH_20:
		rtwb_write8_clr(sc, R_AX_WMAC_RFMOD, B_AX_WMAC_RFMOD_MASK);
		rtwb_write32(sc, R_AX_TX_SUB_CARRIER_VALUE, 0);
		break;
	}

	if (chan->channel > 14) {
		rtwb_write8_clr(sc, R_AX_TXRATE_CHK, B_AX_BAND_MODE);
		rtwb_write8_set(sc, R_AX_TXRATE_CHK,
		    B_AX_CHECK_CCK_EN | B_AX_RTS_LIMIT_IN_OFDM6);
	} else {
		rtwb_write8_set(sc, R_AX_TXRATE_CHK, B_AX_BAND_MODE);
		rtwb_write8_clr(sc, R_AX_TXRATE_CHK,
		    B_AX_CHECK_CCK_EN | B_AX_RTS_LIMIT_IN_OFDM6);
	}
}

static const uint32_t rtw8852bx_sco_barker_threshold[14] = {
	0x1cfea, 0x1d0e1, 0x1d1d7, 0x1d2cd, 0x1d3c3, 0x1d4b9, 0x1d5b0, 0x1d6a6,
	0x1d79c, 0x1d892, 0x1d988, 0x1da7f, 0x1db75, 0x1ddc4
};

static const uint32_t rtw8852bx_sco_cck_threshold[14] = {
	0x27de3, 0x27f35, 0x28088, 0x281da, 0x2832d, 0x2847f, 0x285d2, 0x28724,
	0x28877, 0x289c9, 0x28b1c, 0x28c6e, 0x28dc1, 0x290ed
};

/* rtw8852bx_ctrl_sco_cck */
static void
rtwb_chan_ctrl_sco_cck(struct rtwb_softc *sc, uint8_t primary_ch)
{
	uint8_t ch_element = primary_ch - 1;

	rtwb_phy_write32_mask(sc, R_RXSCOBC, B_RXSCOBC_TH,
	    rtw8852bx_sco_barker_threshold[ch_element]);
	rtwb_phy_write32_mask(sc, R_RXSCOCCK, B_RXSCOCCK_TH,
	    rtw8852bx_sco_cck_threshold[ch_element]);
}

/* rtw8852bx_sco_mapping */
static uint8_t
rtwb_chan_sco_mapping(uint8_t central_ch)
{
	if (central_ch == 1)
		return 109;
	else if (central_ch >= 2 && central_ch <= 6)
		return 108;
	else if (central_ch >= 7 && central_ch <= 10)
		return 107;
	else if (central_ch >= 11 && central_ch <= 14)
		return 106;
	else if (central_ch == 36 || central_ch == 38)
		return 51;
	else if (central_ch >= 40 && central_ch <= 58)
		return 50;
	else if (central_ch >= 60 && central_ch <= 64)
		return 49;
	else if (central_ch == 100 || central_ch == 102)
		return 48;
	else if (central_ch >= 104 && central_ch <= 126)
		return 47;
	else if (central_ch >= 128 && central_ch <= 151)
		return 46;
	else if (central_ch >= 153 && central_ch <= 177)
		return 45;
	else
		return 0;
}

struct rtwb_bb_gain_reg {		/* struct rtw8852bx_bb_gain */
	uint32_t	gain_g[RTWB_RF_PATH_NUM];
	uint32_t	gain_a[RTWB_RF_PATH_NUM];
	uint32_t	gain_mask;
};

static const struct rtwb_bb_gain_reg bb_gain_lna[LNA_GAIN_NUM] = {
	{ { 0x4678, 0x475C }, { 0x45DC, 0x4740 }, 0x00ff0000 },
	{ { 0x4678, 0x475C }, { 0x45DC, 0x4740 }, 0xff000000 },
	{ { 0x467C, 0x4760 }, { 0x4660, 0x4744 }, 0x000000ff },
	{ { 0x467C, 0x4760 }, { 0x4660, 0x4744 }, 0x0000ff00 },
	{ { 0x467C, 0x4760 }, { 0x4660, 0x4744 }, 0x00ff0000 },
	{ { 0x467C, 0x4760 }, { 0x4660, 0x4744 }, 0xff000000 },
	{ { 0x4680, 0x4764 }, { 0x4664, 0x4748 }, 0x000000ff },
};

static const struct rtwb_bb_gain_reg bb_gain_tia[TIA_GAIN_NUM] = {
	{ { 0x4680, 0x4764 }, { 0x4664, 0x4748 }, 0x00ff0000 },
	{ { 0x4680, 0x4764 }, { 0x4664, 0x4748 }, 0xff000000 },
};

/* rtw89_subband_to_bb_gain_band (2 GHz and 5 GHz) */
static uint8_t
rtwb_chan_subband_to_bb_gain_band(uint8_t subband)
{
	switch (subband) {
	case RTW89_CH_5G_BAND_1:
		return RTW89_BB_GAIN_BAND_5G_L;
	case RTW89_CH_5G_BAND_3:
		return RTW89_BB_GAIN_BAND_5G_M;
	case RTW89_CH_5G_BAND_4:
		return RTW89_BB_GAIN_BAND_5G_H;
	default:
		return RTW89_BB_GAIN_BAND_2G;
	}
}

/* rtw8852bx_set_gain_error */
static void
rtwb_chan_set_gain_error(struct rtwb_softc *sc, uint8_t subband, int path)
{
	const struct rtwb_bb_gain_info *gain = &sc->sc_bb_gain;
	uint8_t gain_band = rtwb_chan_subband_to_bb_gain_band(subband);
	uint32_t reg;
	int i;

	for (i = 0; i < LNA_GAIN_NUM; i++) {
		if (subband == RTW89_CH_2G)
			reg = bb_gain_lna[i].gain_g[path];
		else
			reg = bb_gain_lna[i].gain_a[path];

		rtwb_phy_write32_mask(sc, reg, bb_gain_lna[i].gain_mask,
		    (uint32_t)gain->lna_gain[gain_band][path][i]);
	}

	for (i = 0; i < TIA_GAIN_NUM; i++) {
		if (subband == RTW89_CH_2G)
			reg = bb_gain_tia[i].gain_g[path];
		else
			reg = bb_gain_tia[i].gain_a[path];

		rtwb_phy_write32_mask(sc, reg, bb_gain_tia[i].gain_mask,
		    (uint32_t)gain->tia_gain[gain_band][path][i]);
	}
}

/* (path A + path B) >> 1 of one RPL offset, u32-encoded as rtw89 does. */
#define RPL_AVG(v)	((uint32_t)(((v)[RF_PATH_A] + (v)[RF_PATH_B]) >> 1))
#define RPL_AVG_SC(v, i)	\
	((uint32_t)(((v)[RF_PATH_A][i] + (v)[RF_PATH_B][i]) >> 1))

/* rtw8852bx_set_rxsc_rpl_comp */
static void
rtwb_chan_set_rxsc_rpl_comp(struct rtwb_softc *sc, uint8_t subband)
{
	const struct rtwb_bb_gain_info *gain = &sc->sc_bb_gain;
	uint8_t band = rtwb_chan_subband_to_bb_gain_band(subband);
	uint32_t val;

	val = FIELD_PREP(B_P0_RPL1_20_MASK, RPL_AVG(gain->rpl_ofst_20[band])) |
	    FIELD_PREP(B_P0_RPL1_40_MASK,
	    RPL_AVG_SC(gain->rpl_ofst_40[band], 0)) |
	    FIELD_PREP(B_P0_RPL1_41_MASK,
	    RPL_AVG_SC(gain->rpl_ofst_40[band], 1));
	val >>= B_P0_RPL1_SHIFT;
	rtwb_phy_write32_mask(sc, R_P0_RPL1, B_P0_RPL1_MASK, val);
	rtwb_phy_write32_mask(sc, R_P1_RPL1, B_P0_RPL1_MASK, val);

	val = FIELD_PREP(B_P0_RTL2_42_MASK,
	    RPL_AVG_SC(gain->rpl_ofst_40[band], 2)) |
	    FIELD_PREP(B_P0_RTL2_80_MASK,
	    RPL_AVG_SC(gain->rpl_ofst_80[band], 0)) |
	    FIELD_PREP(B_P0_RTL2_81_MASK,
	    RPL_AVG_SC(gain->rpl_ofst_80[band], 1)) |
	    FIELD_PREP(B_P0_RTL2_8A_MASK,
	    RPL_AVG_SC(gain->rpl_ofst_80[band], 10));
	rtwb_phy_write32(sc, R_P0_RPL2, val);
	rtwb_phy_write32(sc, R_P1_RPL2, val);

	val = FIELD_PREP(B_P0_RTL3_82_MASK,
	    RPL_AVG_SC(gain->rpl_ofst_80[band], 2)) |
	    FIELD_PREP(B_P0_RTL3_83_MASK,
	    RPL_AVG_SC(gain->rpl_ofst_80[band], 3)) |
	    FIELD_PREP(B_P0_RTL3_84_MASK,
	    RPL_AVG_SC(gain->rpl_ofst_80[band], 4)) |
	    FIELD_PREP(B_P0_RTL3_89_MASK,
	    RPL_AVG_SC(gain->rpl_ofst_80[band], 9));
	rtwb_phy_write32(sc, R_P0_RPL3, val);
	rtwb_phy_write32(sc, R_P1_RPL3, val);
}

/* rtw8852bx_ctrl_ch */
static void
rtwb_chan_ctrl_ch(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	uint8_t central_ch = chan->channel;
	uint8_t subband = chan->subband_type;
	int is_2g = central_ch <= 14;

	/* Path A */
	rtwb_phy_write32_mask(sc, R_PATH0_BAND_SEL_V1, B_PATH0_BAND_SEL_MSK_V1,
	    is_2g ? 1 : 0);
	/* Path B */
	rtwb_phy_write32_mask(sc, R_PATH1_BAND_SEL_V1, B_PATH1_BAND_SEL_MSK_V1,
	    is_2g ? 1 : 0);

	/* SCO compensate FC setting */
	rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_FC0_BW_INV,
	    rtwb_chan_sco_mapping(central_ch));

	/* CCK parameters */
	if (central_ch == 14) {
		rtwb_phy_write32_mask(sc, R_TXFIR0, B_TXFIR_C01, 0x3b13ff);
		rtwb_phy_write32_mask(sc, R_TXFIR2, B_TXFIR_C23, 0x1c42de);
		rtwb_phy_write32_mask(sc, R_TXFIR4, B_TXFIR_C45, 0xfdb0ad);
		rtwb_phy_write32_mask(sc, R_TXFIR6, B_TXFIR_C67, 0xf60f6e);
		rtwb_phy_write32_mask(sc, R_TXFIR8, B_TXFIR_C89, 0xfd8f92);
		rtwb_phy_write32_mask(sc, R_TXFIRA, B_TXFIR_CAB, 0x2d011);
		rtwb_phy_write32_mask(sc, R_TXFIRC, B_TXFIR_CCD, 0x1c02c);
		rtwb_phy_write32_mask(sc, R_TXFIRE, B_TXFIR_CEF, 0xfff00a);
	} else {
		rtwb_phy_write32_mask(sc, R_TXFIR0, B_TXFIR_C01, 0x3d23ff);
		rtwb_phy_write32_mask(sc, R_TXFIR2, B_TXFIR_C23, 0x29b354);
		rtwb_phy_write32_mask(sc, R_TXFIR4, B_TXFIR_C45, 0xfc1c8);
		rtwb_phy_write32_mask(sc, R_TXFIR6, B_TXFIR_C67, 0xfdb053);
		rtwb_phy_write32_mask(sc, R_TXFIR8, B_TXFIR_C89, 0xf86f9a);
		rtwb_phy_write32_mask(sc, R_TXFIRA, B_TXFIR_CAB, 0xfaef92);
		rtwb_phy_write32_mask(sc, R_TXFIRC, B_TXFIR_CCD, 0xfe5fcc);
		rtwb_phy_write32_mask(sc, R_TXFIRE, B_TXFIR_CEF, 0xffdff5);
	}

	rtwb_chan_set_gain_error(sc, subband, RF_PATH_A);
	rtwb_chan_set_gain_error(sc, subband, RF_PATH_B);
	rtwb_phy_set_gain_offset(sc, subband);
	rtwb_chan_set_rxsc_rpl_comp(sc, subband);
}

/* rtw8852b_bw_setting */
static void
rtwb_chan_bw_setting(struct rtwb_softc *sc, uint8_t bw, int path)
{
	static const uint32_t adc_sel[2] = { 0xC0EC, 0xC1EC };
	static const uint32_t wbadc_sel[2] = { 0xC0E4, 0xC1E4 };

	switch (bw) {
	case RTW89_CHANNEL_WIDTH_5:
		rtwb_phy_write32_mask(sc, adc_sel[path], 0x6000, 0x1);
		rtwb_phy_write32_mask(sc, wbadc_sel[path], 0x30, 0x0);
		break;
	case RTW89_CHANNEL_WIDTH_10:
		rtwb_phy_write32_mask(sc, adc_sel[path], 0x6000, 0x2);
		rtwb_phy_write32_mask(sc, wbadc_sel[path], 0x30, 0x1);
		break;
	case RTW89_CHANNEL_WIDTH_20:
	case RTW89_CHANNEL_WIDTH_40:
	case RTW89_CHANNEL_WIDTH_80:
		rtwb_phy_write32_mask(sc, adc_sel[path], 0x6000, 0x0);
		rtwb_phy_write32_mask(sc, wbadc_sel[path], 0x30, 0x2);
		break;
	default:
		printf("%s: Fail to set ADC\n", DEVNAME(sc));
	}
}

/* rtw8852bx_ctrl_bw (RTL8852B) */
static void
rtwb_chan_ctrl_bw(struct rtwb_softc *sc, uint8_t pri_ch, uint8_t bw)
{
	uint32_t rx_path_0;

	rx_path_0 = rtwb_phy_read32_mask(sc, R_CHBW_MOD_V1, B_ANT_RX_SEG0);

	switch (bw) {
	case RTW89_CHANNEL_WIDTH_5:
	case RTW89_CHANNEL_WIDTH_10:
	case RTW89_CHANNEL_WIDTH_20:
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_FC0_BW_SET, 0x0);
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_CHBW_MOD_SBW,
		    bw == RTW89_CHANNEL_WIDTH_5 ? 0x1 :
		    bw == RTW89_CHANNEL_WIDTH_10 ? 0x2 : 0x0);
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_CHBW_MOD_PRICH, 0x0);

		/* Set RF mode at 3 */
		rtwb_phy_write32_mask(sc, R_P0_RFMODE_ORI_RX,
		    B_P0_RFMODE_ORI_RX_ALL, 0x333);
		rtwb_phy_write32_mask(sc, R_P1_RFMODE_ORI_RX,
		    B_P1_RFMODE_ORI_RX_ALL, 0x333);
		break;
	case RTW89_CHANNEL_WIDTH_40:
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_FC0_BW_SET, 0x1);
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_CHBW_MOD_SBW, 0x0);
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_CHBW_MOD_PRICH,
		    pri_ch);

		/* Set RF mode at 3 */
		rtwb_phy_write32_mask(sc, R_P0_RFMODE_ORI_RX,
		    B_P0_RFMODE_ORI_RX_ALL, 0x333);
		rtwb_phy_write32_mask(sc, R_P1_RFMODE_ORI_RX,
		    B_P1_RFMODE_ORI_RX_ALL, 0x333);
		/* CCK primary channel */
		if (pri_ch == RTW89_SC_20_UPPER)
			rtwb_phy_write32_mask(sc, R_RXSC, B_RXSC_EN, 1);
		else
			rtwb_phy_write32_mask(sc, R_RXSC, B_RXSC_EN, 0);
		break;
	case RTW89_CHANNEL_WIDTH_80:
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_FC0_BW_SET, 0x2);
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_CHBW_MOD_SBW, 0x0);
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_CHBW_MOD_PRICH,
		    pri_ch);

		/* Set RF mode at 3 */
		rtwb_phy_write32_mask(sc, R_P0_RFMODE_ORI_RX,
		    B_P0_RFMODE_ORI_RX_ALL, 0x333);
		rtwb_phy_write32_mask(sc, R_P1_RFMODE_ORI_RX,
		    B_P1_RFMODE_ORI_RX_ALL, 0x333);
		break;
	default:
		printf("%s: Fail to switch bw (bw:%d, pri ch:%d)\n",
		    DEVNAME(sc), bw, pri_ch);
	}

	rtwb_chan_bw_setting(sc, bw, RF_PATH_A);
	rtwb_chan_bw_setting(sc, bw, RF_PATH_B);

	if (rx_path_0 == 0x1)
		rtwb_phy_write32_mask(sc, R_P1_RFMODE_ORI_RX,
		    B_P1_RFMODE_ORI_RX_ALL, 0x111);
	else if (rx_path_0 == 0x2)
		rtwb_phy_write32_mask(sc, R_P0_RFMODE_ORI_RX,
		    B_P0_RFMODE_ORI_RX_ALL, 0x111);
}

/* rtw8852bx_ctrl_cck_en */
static void
rtwb_chan_ctrl_cck_en(struct rtwb_softc *sc, int cck_en)
{
	if (cck_en) {
		rtwb_phy_write32_mask(sc, R_UPD_CLK_ADC, B_ENABLE_CCK, 1);
		rtwb_phy_write32_mask(sc, R_RXCCA, B_RXCCA_DIS, 0);
	} else {
		rtwb_phy_write32_mask(sc, R_UPD_CLK_ADC, B_ENABLE_CCK, 0);
		rtwb_phy_write32_mask(sc, R_RXCCA, B_RXCCA_DIS, 1);
	}
}

/* rtw8852bx_5m_mask */
static void
rtwb_chan_5m_mask(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	uint8_t pri_ch = chan->pri_ch_idx;
	int mask_5m_low = 0, mask_5m_en;
	uint32_t sb2, sb0;

	switch (chan->band_width) {
	case RTW89_CHANNEL_WIDTH_40:
		/* Prich=1: Mask 5M High, Prich=2: Mask 5M Low */
		mask_5m_en = 1;
		mask_5m_low = pri_ch == RTW89_SC_20_LOWER;
		break;
	case RTW89_CHANNEL_WIDTH_80:
		/* Prich=3: Mask 5M High, Prich=4: Mask 5M Low, Else: Disable */
		mask_5m_en = pri_ch == RTW89_SC_20_UPMOST ||
		    pri_ch == RTW89_SC_20_LOWEST;
		mask_5m_low = pri_ch == RTW89_SC_20_LOWEST;
		break;
	default:
		mask_5m_en = 0;
		break;
	}

	if (!mask_5m_en) {
		rtwb_phy_write32_mask(sc, R_PATH0_5MDET_V1, B_PATH0_5MDET_EN,
		    0x0);
		rtwb_phy_write32_mask(sc, R_PATH1_5MDET_V1, B_PATH1_5MDET_EN,
		    0x0);
		rtwb_phy_write32_mask(sc, R_ASSIGN_SBD_OPT_V1,
		    B_ASSIGN_SBD_OPT_EN_V1, 0x0);
		return;
	}

	sb2 = mask_5m_low ? 0x0 : 0x1;
	sb0 = mask_5m_low ? 0x1 : 0x0;
	rtwb_phy_write32_mask(sc, R_PATH0_5MDET_V1, B_PATH0_5MDET_TH, 0x4);
	rtwb_phy_write32_mask(sc, R_PATH0_5MDET_V1, B_PATH0_5MDET_EN, 0x1);
	rtwb_phy_write32_mask(sc, R_PATH0_5MDET_V1, B_PATH0_5MDET_SB2, sb2);
	rtwb_phy_write32_mask(sc, R_PATH0_5MDET_V1, B_PATH0_5MDET_SB0, sb0);
	rtwb_phy_write32_mask(sc, R_PATH1_5MDET_V1, B_PATH1_5MDET_TH, 0x4);
	rtwb_phy_write32_mask(sc, R_PATH1_5MDET_V1, B_PATH1_5MDET_EN, 0x1);
	rtwb_phy_write32_mask(sc, R_PATH1_5MDET_V1, B_PATH1_5MDET_SB2, sb2);
	rtwb_phy_write32_mask(sc, R_PATH1_5MDET_V1, B_PATH1_5MDET_SB0, sb0);
	rtwb_phy_write32_mask(sc, R_ASSIGN_SBD_OPT_V1, B_ASSIGN_SBD_OPT_EN_V1,
	    0x1);
}

/* __rtw8852bx_bb_reset_all */
static void
rtwb_chan_bb_reset_all(struct rtwb_softc *sc)
{
	rtwb_phy_write32_mask(sc, R_S0_HW_SI_DIS, B_S0_HW_SI_DIS_W_R_TRIG, 0x7);
	rtwb_phy_write32_mask(sc, R_S1_HW_SI_DIS, B_S1_HW_SI_DIS_W_R_TRIG, 0x7);
	delay(1);
	rtwb_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 1);
	rtwb_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 0);
	rtwb_phy_write32_mask(sc, R_S0_HW_SI_DIS, B_S0_HW_SI_DIS_W_R_TRIG, 0x0);
	rtwb_phy_write32_mask(sc, R_S1_HW_SI_DIS, B_S1_HW_SI_DIS_W_R_TRIG, 0x0);
	rtwb_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 1);
}

/* rtw8852bx_bb_set_pop */
static void
rtwb_chan_bb_set_pop(struct rtwb_softc *sc)
{
	if (sc->sc_conf_monitor)
		rtwb_phy_write32_clr(sc, R_PKT_CTRL, B_PKT_POP_EN);
}

/* rtw89_ch_base_table and friends (phy.c) */
static const uint8_t rtw89_ch_base_table[16] = {
	1, 0xff,
	36, 100, 132, 149, 0xff,
	1, 33, 65, 97, 129, 161, 193, 225, 0xff
};
#define RTW89_CH_BASE_IDX_2G		0
#define RTW89_CH_BASE_IDX_5G_FIRST	2
#define RTW89_CH_BASE_IDX_5G_LAST	5
#define RTW89_CH_BASE_IDX_MASK		GENMASK(7, 4)
#define RTW89_CH_OFFSET_MASK		GENMASK(3, 0)

/* rtw89_encode_chan_idx (2 GHz and 5 GHz) */
static uint8_t
rtwb_chan_encode_chan_idx(struct rtwb_softc *sc, uint8_t central_ch,
    uint8_t band)
{
	int idx;

	if (band == RTW89_BAND_2G)
		return FIELD_PREP(RTW89_CH_BASE_IDX_MASK,
		    RTW89_CH_BASE_IDX_2G) |
		    FIELD_PREP(RTW89_CH_OFFSET_MASK, central_ch);

	for (idx = RTW89_CH_BASE_IDX_5G_LAST;
	    idx >= RTW89_CH_BASE_IDX_5G_FIRST; idx--)
		if (central_ch >= rtw89_ch_base_table[idx])
			break;

	if (idx < RTW89_CH_BASE_IDX_5G_FIRST) {
		printf("%s: Unknown band %d channel %d\n", DEVNAME(sc), band,
		    central_ch);
		return 0;
	}

	return FIELD_PREP(RTW89_CH_BASE_IDX_MASK, idx) |
	    FIELD_PREP(RTW89_CH_OFFSET_MASK,
	    (central_ch - rtw89_ch_base_table[idx]) >> 1);
}

/* __rtw8852bx_set_channel_bb (RTL8852B, PHY_0) */
static void
rtwb_chan_set_channel_bb(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	int cck_en = chan->channel <= 14;
	uint8_t chan_idx;

	if (cck_en)
		rtwb_chan_ctrl_sco_cck(sc, chan->primary_channel);

	rtwb_chan_ctrl_ch(sc, chan);
	rtwb_chan_ctrl_bw(sc, chan->pri_ch_idx, chan->band_width);
	rtwb_chan_ctrl_cck_en(sc, cck_en);
	if (chan->band_type == RTW89_BAND_5G) {
		rtwb_phy_write32_mask(sc, R_PATH0_BT_SHARE_V1,
		    B_PATH0_BT_SHARE_V1, 0x0);
		rtwb_phy_write32_mask(sc, R_PATH0_BTG_PATH_V1,
		    B_PATH0_BTG_PATH_V1, 0x0);
		rtwb_phy_write32_mask(sc, R_PATH1_BT_SHARE_V1,
		    B_PATH1_BT_SHARE_V1, 0x0);
		rtwb_phy_write32_mask(sc, R_PATH1_BTG_PATH_V1,
		    B_PATH1_BTG_PATH_V1, 0x0);
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_BT_SHARE, 0x0);
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_BT_SEG0, 0x0);
		rtwb_phy_write32_mask(sc, R_BT_DYN_DC_EST_EN_V1,
		    B_BT_DYN_DC_EST_EN_MSK, 0x0);
		rtwb_phy_write32_mask(sc, R_GNT_BT_WGT_EN, B_GNT_BT_WGT_EN, 0x0);
	}
	chan_idx = rtwb_chan_encode_chan_idx(sc, chan->primary_channel,
	    chan->band_type);
	rtwb_phy_write32_mask(sc, R_MAC_PIN_SEL, B_CH_IDX_SEG0, chan_idx);
	rtwb_chan_5m_mask(sc, chan);
	rtwb_chan_bb_set_pop(sc);
	rtwb_chan_bb_reset_all(sc);
}

/* _bw_setting */
static void
rtwb_chan_rf_bw_setting(struct rtwb_softc *sc, int path, uint8_t bw, int dav)
{
	uint32_t reg18_addr = dav ? RR_CFGCH : RR_CFGCH_V1;
	uint32_t rf_reg18, val;

	rf_reg18 = rtwb_phy_read_rf_v1(sc, path, reg18_addr, RFREG_MASK);
	if (rf_reg18 == INV_RF_DATA) {
		DPRINTF(("%s: [RFK]Invalid RF_0x18 for Path-%d\n",
		    DEVNAME(sc), path));
		return;
	}
	rf_reg18 &= ~RR_CFGCH_BW;

	switch (bw) {
	case RTW89_CHANNEL_WIDTH_5:
	case RTW89_CHANNEL_WIDTH_10:
	case RTW89_CHANNEL_WIDTH_20:
		rf_reg18 |= FIELD_PREP(RR_CFGCH_BW, CFGCH_BW_20M);
		break;
	case RTW89_CHANNEL_WIDTH_40:
		rf_reg18 |= FIELD_PREP(RR_CFGCH_BW, CFGCH_BW_40M);
		break;
	case RTW89_CHANNEL_WIDTH_80:
		rf_reg18 |= FIELD_PREP(RR_CFGCH_BW, CFGCH_BW_80M);
		break;
	default:
		DPRINTF(("%s: [RFK]Fail to set CH\n", DEVNAME(sc)));
	}

	rf_reg18 &= ~(RR_CFGCH_POW_LCK | RR_CFGCH_TRX_AH | RR_CFGCH_BCN |
	    RR_CFGCH_BW2) & RFREG_MASK;
	rf_reg18 |= RR_CFGCH_BW2;
	rtwb_phy_write_rf_v1(sc, path, reg18_addr, RFREG_MASK, rf_reg18);

	val = rtwb_phy_read_rf_v1(sc, path, reg18_addr, RFREG_MASK);
	DPRINTF(("%s: [RFK] set %x at path%d, %x =0x%x\n", DEVNAME(sc), bw,
	    path, reg18_addr, val));
}

/* _ctrl_bw */
static void
rtwb_chan_rf_ctrl_bw(struct rtwb_softc *sc, uint8_t bw)
{
	rtwb_chan_rf_bw_setting(sc, RF_PATH_A, bw, 1);
	rtwb_chan_rf_bw_setting(sc, RF_PATH_B, bw, 1);
	rtwb_chan_rf_bw_setting(sc, RF_PATH_A, bw, 0);
	rtwb_chan_rf_bw_setting(sc, RF_PATH_B, bw, 0);
}

/* _set_s0_arfc18: returns non-zero on LCK timeout. */
static int
rtwb_chan_set_s0_arfc18(struct rtwb_softc *sc, uint32_t val)
{
	uint32_t bak;
	int elapsed, timeout = 1;

	bak = rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_LDO, RFREG_MASK);
	rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_LDO, RR_LDO_SEL, 0x1);
	rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_CFGCH, RFREG_MASK, val);

	/* read_poll_timeout_atomic(rtw89_read_rf, ..., tmp == 0, 1, 1000) */
	for (elapsed = 0; ; elapsed++) {
		if (rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_LPF,
		    RR_LPF_BUSY) == 0) {
			timeout = 0;
			break;
		}
		if (elapsed >= 1000)
			break;
		delay(1);
	}
	if (timeout)
		DPRINTF(("%s: [LCK]LCK timeout\n", DEVNAME(sc)));

	rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_LDO, RFREG_MASK, bak);

	return timeout;
}

/* _lck_check */
static void
rtwb_chan_lck_check(struct rtwb_softc *sc)
{
	uint32_t tmp, vco, synfb;

	if (rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_SYNFB, RR_SYNFB_LK) == 0) {
		DPRINTF(("%s: [LCK]SYN MMD reset\n", DEVNAME(sc)));

		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_MMD, RR_MMD_RST_EN, 0x1);
		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_MMD, RR_MMD_RST_SYN, 0x0);
		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_MMD, RR_MMD_RST_SYN, 0x1);
		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_MMD, RR_MMD_RST_EN, 0x0);
	}

	delay(10);

	if (rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_SYNFB, RR_SYNFB_LK) == 0) {
		DPRINTF(("%s: [LCK]re-set RF 0x18\n", DEVNAME(sc)));

		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_LCK_TRG, RR_LCK_TRGSEL,
		    0x1);
		tmp = rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_CFGCH, RFREG_MASK);
		rtwb_chan_set_s0_arfc18(sc, tmp);
		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_LCK_TRG, RR_LCK_TRGSEL,
		    0x0);
	}

	if (rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_SYNFB, RR_SYNFB_LK) == 0) {
		DPRINTF(("%s: [LCK]SYN off/on\n", DEVNAME(sc)));

		tmp = rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_POW, RFREG_MASK);
		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_POW, RFREG_MASK, tmp);
		tmp = rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_SX, RFREG_MASK);
		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_SX, RFREG_MASK, tmp);

		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_SYNLUT, RR_SYNLUT_MOD,
		    0x1);
		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_POW, RR_POW_SYN, 0x0);
		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_POW, RR_POW_SYN, 0x3);
		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_SYNLUT, RR_SYNLUT_MOD,
		    0x0);

		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_LCK_TRG, RR_LCK_TRGSEL,
		    0x1);
		tmp = rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_CFGCH, RFREG_MASK);
		rtwb_chan_set_s0_arfc18(sc, tmp);
		rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_LCK_TRG, RR_LCK_TRGSEL,
		    0x0);

		vco = rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_VCO, RFREG_MASK);
		synfb = rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_SYNFB,
		    RFREG_MASK);
		DPRINTF(("%s: [LCK]0xb2=%x, 0xc5=%x\n", DEVNAME(sc), vco,
		    synfb));
	}
}

/* _set_ch */
static void
rtwb_chan_rf_set_ch(struct rtwb_softc *sc, uint32_t val)
{
	if (!rtwb_chan_set_s0_arfc18(sc, val))
		rtwb_chan_lck_check(sc);
}

/* _ch_setting */
static void
rtwb_chan_rf_ch_setting(struct rtwb_softc *sc, int path, uint8_t central_ch,
    int dav)
{
	uint32_t reg18_addr = dav ? RR_CFGCH : RR_CFGCH_V1;
	int is_2g_ch = central_ch <= 14;
	uint32_t rf_reg18, val;

	rf_reg18 = rtwb_phy_read_rf_v1(sc, path, reg18_addr, RFREG_MASK);
	rf_reg18 &= ~(RR_CFGCH_BAND1 | RR_CFGCH_POW_LCK | RR_CFGCH_TRX_AH |
	    RR_CFGCH_BCN | RR_CFGCH_BAND0 | RR_CFGCH_CH);
	rf_reg18 |= FIELD_PREP(RR_CFGCH_CH, central_ch);

	if (!is_2g_ch)
		rf_reg18 |= FIELD_PREP(RR_CFGCH_BAND1, CFGCH_BAND1_5G) |
		    FIELD_PREP(RR_CFGCH_BAND0, CFGCH_BAND0_5G);

	rf_reg18 &= ~(RR_CFGCH_POW_LCK | RR_CFGCH_TRX_AH | RR_CFGCH_BCN |
	    RR_CFGCH_BW2) & RFREG_MASK;
	rf_reg18 |= RR_CFGCH_BW2;

	if (path == RF_PATH_A && dav)
		rtwb_chan_rf_set_ch(sc, rf_reg18);
	else
		rtwb_phy_write_rf_v1(sc, path, reg18_addr, RFREG_MASK,
		    rf_reg18);

	rtwb_phy_write_rf_v1(sc, path, RR_LCKST, RR_LCKST_BIN, 0);
	rtwb_phy_write_rf_v1(sc, path, RR_LCKST, RR_LCKST_BIN, 1);

	val = rtwb_phy_read_rf_v1(sc, path, reg18_addr, RFREG_MASK);
	DPRINTF(("%s: [RFK]CH: %d for Path-%d, reg0x%x = 0x%x\n",
	    DEVNAME(sc), central_ch, path, reg18_addr, val));
}

/* _ctrl_ch */
static void
rtwb_chan_rf_ctrl_ch(struct rtwb_softc *sc, uint8_t central_ch)
{
	rtwb_chan_rf_ch_setting(sc, RF_PATH_A, central_ch, 1);
	rtwb_chan_rf_ch_setting(sc, RF_PATH_B, central_ch, 1);
	rtwb_chan_rf_ch_setting(sc, RF_PATH_A, central_ch, 0);
	rtwb_chan_rf_ch_setting(sc, RF_PATH_B, central_ch, 0);
}

/* _set_rxbb_bw */
static void
rtwb_chan_rf_set_rxbb_bw(struct rtwb_softc *sc, uint8_t bw, int path)
{
	uint32_t val;

	rtwb_phy_write_rf_v1(sc, path, RR_LUTWE2, RR_LUTWE2_RTXBW, 0x1);
	rtwb_phy_write_rf_v1(sc, path, RR_LUTWA, RR_LUTWA_M2, 0x12);

	if (bw == RTW89_CHANNEL_WIDTH_20)
		rtwb_phy_write_rf_v1(sc, path, RR_LUTWD0, RR_LUTWD0_LB, 0x1b);
	else if (bw == RTW89_CHANNEL_WIDTH_40)
		rtwb_phy_write_rf_v1(sc, path, RR_LUTWD0, RR_LUTWD0_LB, 0x13);
	else if (bw == RTW89_CHANNEL_WIDTH_80)
		rtwb_phy_write_rf_v1(sc, path, RR_LUTWD0, RR_LUTWD0_LB, 0xb);
	else
		rtwb_phy_write_rf_v1(sc, path, RR_LUTWD0, RR_LUTWD0_LB, 0x3);

	val = rtwb_phy_read_rf_v1(sc, path, RR_LUTWD0, RR_LUTWD0_LB);
	DPRINTF(("%s: [RFK] set S%d RXBB BW 0x3F = 0x%x\n", DEVNAME(sc),
	    path, val));

	rtwb_phy_write_rf_v1(sc, path, RR_LUTWE2, RR_LUTWE2_RTXBW, 0x0);
}

/* _rxbb_bw */
static void
rtwb_chan_rf_rxbb_bw(struct rtwb_softc *sc, uint8_t bw)
{
	uint8_t kpath;
	int path;

	kpath = rtwb_rfk_kpath(sc);

	for (path = 0; path < RF_PATH_NUM_8852B; path++) {
		if (!(kpath & BIT(path)))
			continue;

		rtwb_chan_rf_set_rxbb_bw(sc, bw, path);
	}
}

/* rtw8852b_set_channel_rf (rtw8852b_ctrl_bw_ch) */
static void
rtwb_chan_set_channel_rf(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	rtwb_chan_rf_ctrl_ch(sc, chan->channel);
	rtwb_chan_rf_ctrl_bw(sc, chan->band_width);
	rtwb_chan_rf_rxbb_bw(sc, chan->band_width);
}

/* rtw8852b_bb_reset_en (PHY_0) */
static void
rtwb_chan_bb_reset_en(struct rtwb_softc *sc, uint8_t band, int en)
{
	if (en) {
		rtwb_phy_write32_mask(sc, R_S0_HW_SI_DIS,
		    B_S0_HW_SI_DIS_W_R_TRIG, 0x0);
		rtwb_phy_write32_mask(sc, R_S1_HW_SI_DIS,
		    B_S1_HW_SI_DIS_W_R_TRIG, 0x0);
		rtwb_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 1);
		if (band == RTW89_BAND_2G)
			rtwb_phy_write32_mask(sc, R_RXCCA, B_RXCCA_DIS, 0x0);
		rtwb_phy_write32_mask(sc, R_PD_CTRL, B_PD_HIT_DIS, 0x0);
	} else {
		rtwb_phy_write32_mask(sc, R_RXCCA, B_RXCCA_DIS, 0x1);
		rtwb_phy_write32_mask(sc, R_PD_CTRL, B_PD_HIT_DIS, 0x1);
		rtwb_phy_write32_mask(sc, R_S0_HW_SI_DIS,
		    B_S0_HW_SI_DIS_W_R_TRIG, 0x7);
		rtwb_phy_write32_mask(sc, R_S1_HW_SI_DIS,
		    B_S1_HW_SI_DIS_W_R_TRIG, 0x7);
		delay(1);
		rtwb_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 0);
	}
}

/* rtw8852b_tssi_cont_en */
static void
rtwb_chan_tssi_cont_en(struct rtwb_softc *sc, int en, int path)
{
	static const uint32_t tssi_trk[2] = { R_P0_TSSI_TRK, R_P1_TSSI_TRK };
	static const uint32_t ctrl_bbrst[2] = {
		R_P0_TXPW_RSTB, R_P1_TXPW_RSTB
	};

	if (en) {
		rtwb_phy_write32_mask(sc, ctrl_bbrst[path],
		    B_P0_TXPW_RSTB_MANON, 0x0);
		rtwb_phy_write32_mask(sc, tssi_trk[path], B_P0_TSSI_TRK_EN,
		    0x0);
	} else {
		rtwb_phy_write32_mask(sc, ctrl_bbrst[path],
		    B_P0_TXPW_RSTB_MANON, 0x1);
		rtwb_phy_write32_mask(sc, tssi_trk[path], B_P0_TSSI_TRK_EN,
		    0x1);
	}
}

/* rtw8852b_tssi_cont_en_phyidx (no DBCC: both paths) */
static void
rtwb_chan_tssi_cont_en_phyidx(struct rtwb_softc *sc, int en)
{
	rtwb_chan_tssi_cont_en(sc, en, RF_PATH_A);
	rtwb_chan_tssi_cont_en(sc, en, RF_PATH_B);
}

/* rtw8852b_adc_en */
static void
rtwb_chan_adc_en(struct rtwb_softc *sc, int en)
{
	if (en)
		rtwb_phy_write32_mask(sc, R_ADC_FIFO, B_ADC_FIFO_RST, 0x0);
	else
		rtwb_phy_write32_mask(sc, R_ADC_FIFO, B_ADC_FIFO_RST, 0xf);
}

/*
 * rtw8852b_set_channel_help (rtw89_chip_set_channel_prepare/done).
 * *tx_en carries struct rtw89_channel_help_params from enter to exit.
 */
static void
rtwb_chan_set_channel_help(struct rtwb_softc *sc, int enter, uint32_t *tx_en,
    const struct rtwb_chan *chan)
{
	if (enter) {
		rtwb_mac_stop_sch_tx(sc, tx_en);
		rtwb_mac_cfg_ppdu_status(sc, 0);
		rtwb_chan_tssi_cont_en_phyidx(sc, 0);
		rtwb_chan_adc_en(sc, 0);
		delay(40);
		rtwb_chan_bb_reset_en(sc, chan->band_type, 0);
	} else {
		rtwb_mac_cfg_ppdu_status(sc, 1);
		rtwb_chan_adc_en(sc, 1);
		rtwb_chan_tssi_cont_en_phyidx(sc, 1);
		rtwb_chan_bb_reset_en(sc, chan->band_type, 1);
		rtwb_mac_resume_sch_tx(sc, *tx_en);
	}
}

/* rtw89_assign_entity_chan (RTW89_CHANCTX_0) */
void
rtwb_chan_assign_entity_chan(struct rtwb_softc *sc,
    const struct rtwb_chan *new)
{
	struct rtwb_chan *chan = &sc->sc_chan;
	struct rtwb_chan_rcd *rcd = &sc->sc_chan_rcd;

	rcd->prev_primary_channel = chan->primary_channel;
	rcd->prev_band_type = chan->band_type;
	rcd->band_changed = new->band_type != chan->band_type;

	*chan = *new;
}

/*
 * rtw89_set_channel for the single channel context: rtw89_entity_recalc
 * assigns the channel, then __rtw89_set_channel programs MAC_0/PHY_0.
 * With a monitor interface (rtwdev->pure_monitor_mode_vif), RF
 * calibration follows every switch
 * (rtw89_chip_rfk_channel_for_pure_mon_vif).
 */
void
rtwb_set_channel(struct rtwb_softc *sc, const struct rtwb_chan *new)
{
	const struct rtwb_chan *chan = &sc->sc_chan;
	uint32_t tx_en;
	int entity_active;

	rtwb_chan_assign_entity_chan(sc, new);

	entity_active = sc->sc_entity_active;

	rtwb_chan_set_channel_help(sc, 1, &tx_en, chan);

	/* rtw8852b_set_channel */
	rtwb_chan_set_channel_mac(sc, chan);
	rtwb_chan_set_channel_bb(sc, chan);
	rtwb_chan_set_channel_rf(sc, chan);

	rtwb_txpwr_set(sc, chan);

	rtwb_chan_set_channel_help(sc, 0, &tx_en, chan);

	if (!entity_active || sc->sc_chan_rcd.band_changed) {
		rtwb_coex_ntfy_switch_band(sc, chan->band_type);
		rtwb_rfk_band_changed(sc);
	}

	sc->sc_entity_active = 1;

	if (sc->sc_pure_mon_vif)
		rtwb_rfk_channel(sc);
}

/*
 * rtw89_set_channel without a channel context: rtw89_entity_recalc
 * assigns the default channel (rtw89_config_default_chandef: channel 1,
 * 20 MHz).
 */
void
rtwb_set_default_channel(struct rtwb_softc *sc)
{
	struct rtwb_chan chan;

	rtwb_chan_create(&chan, 1, 1, RTW89_BAND_2G, RTW89_CHANNEL_WIDTH_20);
	rtwb_set_channel(sc, &chan);
}
