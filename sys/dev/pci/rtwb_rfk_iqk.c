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
 * IQ imbalance and LO leakage calibration (rtw89 rtw8852b_rfk.c, IQK
 * part).
 *
 * IQK runs on the current channel through the RF loopback inside the
 * chip, driven by the NCTL calibration engine; nothing goes on the air.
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

#define RTW8852B_IQK_VER	0x2a
#define RTW8852B_IQK_SS		2
#define RTW8852B_RXK_GROUP_NR	4

enum rtw8852b_iqk_type {
	ID_TXAGC = 0x0,
	ID_FLOK_COARSE = 0x1,
	ID_FLOK_FINE = 0x2,
	ID_TXK = 0x3,
	ID_RXAGC = 0x4,
	ID_RXK = 0x5,
	ID_NBTXK = 0x6,
	ID_NBRXK = 0x7,
	ID_FLOK_VBUFFER = 0x8,
	ID_A_FLOK_COARSE = 0x9,
	ID_G_FLOK_COARSE = 0xa,
	ID_A_FLOK_FINE = 0xb,
	ID_G_FLOK_FINE = 0xc,
	ID_IQK_RESTORE = 0x10,
};

static const uint32_t _a_idxrxgain[RTW8852B_RXK_GROUP_NR] = {
	0x190, 0x198, 0x350, 0x352
};
static const uint32_t _a_idxattc2[RTW8852B_RXK_GROUP_NR] = {
	0x0f, 0x0f, 0x3f, 0x7f
};
static const uint32_t _a_idxattc1[RTW8852B_RXK_GROUP_NR] = {
	0x3, 0x1, 0x0, 0x0
};
static const uint32_t _g_idxrxgain[RTW8852B_RXK_GROUP_NR] = {
	0x212, 0x21c, 0x350, 0x360
};
static const uint32_t _g_idxattc2[RTW8852B_RXK_GROUP_NR] = {
	0x00, 0x00, 0x28, 0x5f
};
static const uint32_t _g_idxattc1[RTW8852B_RXK_GROUP_NR] = {
	0x3, 0x3, 0x2, 0x1
};
static const uint32_t _a_power_range[RTW8852B_RXK_GROUP_NR] = {
	0x0, 0x0, 0x0, 0x0
};
static const uint32_t _a_track_range[RTW8852B_RXK_GROUP_NR] = {
	0x3, 0x3, 0x6, 0x6
};
static const uint32_t _a_gain_bb[RTW8852B_RXK_GROUP_NR] = {
	0x08, 0x0e, 0x06, 0x0e
};
static const uint32_t _a_itqt[RTW8852B_RXK_GROUP_NR] = {
	0x12, 0x12, 0x12, 0x1b
};
static const uint32_t _g_power_range[RTW8852B_RXK_GROUP_NR] = {
	0x0, 0x0, 0x0, 0x0
};
static const uint32_t _g_track_range[RTW8852B_RXK_GROUP_NR] = {
	0x4, 0x4, 0x6, 0x6
};
static const uint32_t _g_gain_bb[RTW8852B_RXK_GROUP_NR] = {
	0x08, 0x0e, 0x06, 0x0e
};
static const uint32_t _g_itqt[RTW8852B_RXK_GROUP_NR] = {
	0x09, 0x12, 0x1b, 0x24
};

/* rtw8852b_set_nondbcc_path01 (struct rtw89_reg3_def) */
static const struct rtwb_reg5_def rtw8852b_set_nondbcc_path01[] = {
	RFK_WM(0x20fc, 0xffff0000, 0x0303),
	RFK_WM(0x5864, 0x18000000, 0x3),
	RFK_WM(0x7864, 0x18000000, 0x3),
	RFK_WM(0x12b8, 0x40000000, 0x1),
	RFK_WM(0x32b8, 0x40000000, 0x1),
	RFK_WM(0x030c, 0xff000000, 0x13),
	RFK_WM(0x032c, 0xffff0000, 0x0041),
	RFK_WM(0x12b8, 0x10000000, 0x1),
	RFK_WM(0x58c8, 0x01000000, 0x1),
	RFK_WM(0x78c8, 0x01000000, 0x1),
	RFK_WM(0x5864, 0xc0000000, 0x3),
	RFK_WM(0x7864, 0xc0000000, 0x3),
	RFK_WM(0x2008, 0x01ffffff, 0x1ffffff),
	RFK_WM(0x0c1c, 0x00000004, 0x1),
	RFK_WM(0x0700, 0x08000000, 0x1),
	RFK_WM(0x0c70, 0x000003ff, 0x3ff),
	RFK_WM(0x0c60, 0x00000003, 0x3),
	RFK_WM(0x0c6c, 0x00000001, 0x1),
	RFK_WM(0x58ac, 0x08000000, 0x1),
	RFK_WM(0x78ac, 0x08000000, 0x1),
	RFK_WM(0x0c3c, 0x00000200, 0x1),
	RFK_WM(0x2344, 0x80000000, 0x1),
	RFK_WM(0x4490, 0x80000000, 0x1),
	RFK_WM(0x12a0, 0x00007000, 0x7),
	RFK_WM(0x12a0, 0x00008000, 0x1),
	RFK_WM(0x12a0, 0x00070000, 0x3),
	RFK_WM(0x12a0, 0x00080000, 0x1),
	RFK_WM(0x32a0, 0x00070000, 0x3),
	RFK_WM(0x32a0, 0x00080000, 0x1),
	RFK_WM(0x0700, 0x01000000, 0x1),
	RFK_WM(0x0700, 0x06000000, 0x2),
	RFK_WM(0x20fc, 0xffff0000, 0x3333),
};

/* rtw8852b_restore_nondbcc_path01 (struct rtw89_reg3_def) */
static const struct rtwb_reg5_def rtw8852b_restore_nondbcc_path01[] = {
	RFK_WM(0x20fc, 0xffff0000, 0x0303),
	RFK_WM(0x12b8, 0x40000000, 0x0),
	RFK_WM(0x32b8, 0x40000000, 0x0),
	RFK_WM(0x5864, 0xc0000000, 0x0),
	RFK_WM(0x7864, 0xc0000000, 0x0),
	RFK_WM(0x2008, 0x01ffffff, 0x0000000),
	RFK_WM(0x0c1c, 0x00000004, 0x0),
	RFK_WM(0x0700, 0x08000000, 0x0),
	RFK_WM(0x0c70, 0x0000001f, 0x03),
	RFK_WM(0x0c70, 0x000003e0, 0x03),
	RFK_WM(0x12a0, 0x000ff000, 0x00),
	RFK_WM(0x32a0, 0x000ff000, 0x00),
	RFK_WM(0x0700, 0x07000000, 0x0),
	RFK_WM(0x20fc, 0xffff0000, 0x0000),
	RFK_WM(0x58c8, 0x01000000, 0x0),
	RFK_WM(0x78c8, 0x01000000, 0x0),
	RFK_WM(0x0c3c, 0x00000200, 0x0),
	RFK_WM(0x2344, 0x80000000, 0x0),
};

/* _iqk_check_cal: returns 1 if the calibration failed. */
static int
rtwb_iqk_check_cal(struct rtwb_softc *sc, uint8_t path)
{
	uint32_t val;
	int fail = 1, ret;

	/* read_poll_timeout_atomic(..., val == 0x55, 1, 8200, ...) */
	ret = rtwb_poll32(sc, 0xbff8 + RTWB_PHY_CR_BASE, MASKBYTE0, 0x55,
	    1, 8200, NULL);
	if (ret)
		DPRINTF(("%s: [IQK] NCTL1 IQK timeout\n", DEVNAME(sc)));

	delay(200);

	if (!ret)
		fail = rtwb_phy_read32_mask(sc, R_NCTL_RPT, B_NCTL_RPT_FLG);
	rtwb_phy_write32_mask(sc, R_NCTL_N1, MASKBYTE0, 0x0);

	DPRINTF(("%s: [IQK] S%x, ret=%d\n", DEVNAME(sc), path, ret));
	val = rtwb_phy_read32_mask(sc, R_NCTL_RPT, MASKDWORD);
	DPRINTF(("%s: [IQK] S%x, 0x8008 = 0x%x\n", DEVNAME(sc), path, val));

	return fail;
}

/* _iqk_rxk_setting */
static void
rtwb_iqk_rxk_setting(struct rtwb_softc *sc, uint8_t path)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	uint32_t tmp;

	switch (iqk->iqk_band[path]) {
	case RTW89_BAND_2G:
		rtwb_phy_write_rf_v1(sc, path, RR_MOD, RR_MOD_MASK, 0xc);
		rtwb_phy_write_rf_v1(sc, path, RR_RXK, RR_RXK_SEL2G, 0x1);
		tmp = rtwb_phy_read_rf_v1(sc, path, RR_CFGCH, RFREG_MASK);
		rtwb_phy_write_rf_v1(sc, path, RR_RSV4, RFREG_MASK, tmp);
		break;
	case RTW89_BAND_5G:
		rtwb_phy_write_rf_v1(sc, path, RR_MOD, RR_MOD_MASK, 0xc);
		rtwb_phy_write_rf_v1(sc, path, RR_RXK, RR_RXK_SEL5G, 0x1);
		tmp = rtwb_phy_read_rf_v1(sc, path, RR_CFGCH, RFREG_MASK);
		rtwb_phy_write_rf_v1(sc, path, RR_RSV4, RFREG_MASK, tmp);
		break;
	default:
		break;
	}
}

/* _iqk_one_shot: returns 1 if the calibration failed. */
static int
rtwb_iqk_one_shot(struct rtwb_softc *sc, uint8_t path, uint8_t ktype)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	uint32_t iqk_cmd;
	int fail;

	switch (ktype) {
	case ID_FLOK_COARSE:
		rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
		iqk_cmd = 0x108 | (1 << (4 + path));
		break;
	case ID_FLOK_FINE:
		rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
		iqk_cmd = 0x208 | (1 << (4 + path));
		break;
	case ID_FLOK_VBUFFER:
		rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
		iqk_cmd = 0x308 | (1 << (4 + path));
		break;
	case ID_TXK:
		rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x0);
		iqk_cmd = 0x008 | (1 << (path + 4)) |
		    (((0x8 + iqk->iqk_bw[path]) & 0xf) << 8);
		break;
	case ID_RXAGC:
		iqk_cmd = 0x508 | (1 << (4 + path)) | (path << 1);
		break;
	case ID_RXK:
		rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
		iqk_cmd = 0x008 | (1 << (path + 4)) |
		    (((0xb + iqk->iqk_bw[path]) & 0xf) << 8);
		break;
	case ID_NBTXK:
		rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x0);
		rtwb_phy_write32_mask(sc, R_IQK_DIF4, B_IQK_DIF4_TXT, 0x011);
		iqk_cmd = 0x408 | (1 << (4 + path));
		break;
	case ID_NBRXK:
		rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
		rtwb_phy_write32_mask(sc, R_IQK_DIF4, B_IQK_DIF4_RXT, 0x011);
		iqk_cmd = 0x608 | (1 << (4 + path));
		break;
	default:
		return 0;
	}

	rtwb_phy_write32_mask(sc, R_NCTL_CFG, MASKDWORD, iqk_cmd + 1);
	delay(1);
	fail = rtwb_iqk_check_cal(sc, path);
	rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x0);

	return fail;
}

/* The RX gain of group gp (the band switches of _rxk_group_sel). */
static void
rtwb_iqk_set_rx_gain(struct rtwb_softc *sc, uint8_t path, uint8_t gp)
{
	switch (sc->sc_rfk.iqk.iqk_band[path]) {
	case RTW89_BAND_2G:
		rtwb_phy_write_rf_v1(sc, path, RR_MOD, RR_MOD_RGM,
		    _g_idxrxgain[gp]);
		rtwb_phy_write_rf_v1(sc, path, RR_RXBB, RR_RXBB_C2G,
		    _g_idxattc2[gp]);
		rtwb_phy_write_rf_v1(sc, path, RR_RXBB, RR_RXBB_C1G,
		    _g_idxattc1[gp]);
		break;
	case RTW89_BAND_5G:
		rtwb_phy_write_rf_v1(sc, path, RR_MOD, RR_MOD_RGM,
		    _a_idxrxgain[gp]);
		rtwb_phy_write_rf_v1(sc, path, RR_RXA2, RR_RXA2_HATT,
		    _a_idxattc2[gp]);
		rtwb_phy_write_rf_v1(sc, path, RR_RXA2, RR_RXA2_CC2,
		    _a_idxattc1[gp]);
		break;
	default:
		break;
	}
}

/* _rxk_group_sel */
static int
rtwb_iqk_rxk_group_sel(struct rtwb_softc *sc, uint8_t path)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	int fail, kfail = 0;
	uint8_t gp;

	for (gp = 0; gp < RTW8852B_RXK_GROUP_NR; gp++) {
		rtwb_iqk_set_rx_gain(sc, path, gp);

		rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8),
		    B_CFIR_LUT_SEL, 0x1);
		rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8),
		    B_CFIR_LUT_SET, 0x0);
		rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8),
		    B_CFIR_LUT_GP_V1, gp);
		fail = rtwb_iqk_one_shot(sc, path, ID_RXK);
		rtwb_phy_write32_mask(sc, R_IQKINF, BIT(16 + gp + path * 4),
		    fail);
		kfail |= fail;
	}
	rtwb_phy_write_rf_v1(sc, path, RR_RXK, RR_RXK_SEL5G, 0x0);

	if (kfail) {
		iqk->nb_rxcfir[path] = 0x40000002;
		rtwb_phy_write32_mask(sc, R_IQK_RES + (path << 8),
		    B_IQK_RES_RXCFIR, 0x0);
		iqk->is_wb_rxiqk[path] = 0;
	} else {
		iqk->nb_rxcfir[path] = 0x40000000;
		rtwb_phy_write32_mask(sc, R_IQK_RES + (path << 8),
		    B_IQK_RES_RXCFIR, 0x5);
		iqk->is_wb_rxiqk[path] = 1;
	}

	return kfail;
}

/* _iqk_nbrxk */
static int
rtwb_iqk_nbrxk(struct rtwb_softc *sc, uint8_t path)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	const uint8_t gp = 0x3;
	int fail, kfail = 0;

	rtwb_iqk_set_rx_gain(sc, path, gp);

	rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SEL,
	    0x1);
	rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SET,
	    0x0);
	rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_GP_V1,
	    gp);
	rtwb_phy_write_rf_v1(sc, path, RR_RXKPLL, RFREG_MASK, 0x80013);
	delay(1);

	fail = rtwb_iqk_one_shot(sc, path, ID_NBRXK);
	rtwb_phy_write32_mask(sc, R_IQKINF, BIT(16 + gp + path * 4), fail);
	kfail |= fail;
	rtwb_phy_write_rf_v1(sc, path, RR_RXK, RR_RXK_SEL5G, 0x0);

	if (!kfail)
		iqk->nb_rxcfir[path] = rtwb_phy_read32_mask(sc,
		    R_RXIQC + (path << 8), MASKDWORD) | 0x2;
	else
		iqk->nb_rxcfir[path] = 0x40000002;

	return kfail;
}

/* _iqk_rxclk_setting */
static void
rtwb_iqk_rxclk_setting(struct rtwb_softc *sc, uint8_t path)
{
	int bw80 = sc->sc_rfk.iqk.iqk_bw[path] == RTW89_CHANNEL_WIDTH_80;

	rtwb_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x1);
	rtwb_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x1);
	delay(1);
	rtwb_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15, 0x0f);
	delay(1);
	rtwb_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15, 0x03);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_15, 0xa001);
	delay(1);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_15, 0xa041);
	rtwb_phy_write32_mask(sc, R_P0_RXCK, B_P0_RXCK_VAL, bw80 ? 0x2 : 0x1);
	rtwb_phy_write32_mask(sc, R_P0_RXCK, B_P0_RXCK_ON, 0x1);
	rtwb_phy_write32_mask(sc, R_P1_RXCK, B_P1_RXCK_VAL, bw80 ? 0x2 : 0x1);
	rtwb_phy_write32_mask(sc, R_P1_RXCK, B_P1_RXCK_ON, 0x1);
	rtwb_phy_write32_mask(sc, R_UPD_CLK_ADC, B_UPD_CLK_ADC_ON, 0x1);
	rtwb_phy_write32_mask(sc, R_UPD_CLK_ADC, B_UPD_CLK_ADC_VAL,
	    bw80 ? 0x1 : 0x0);
}

/* The TX gain of group gp (the band switches of _txk_group_sel). */
static void
rtwb_iqk_set_tx_gain(struct rtwb_softc *sc, uint8_t path, uint8_t gp)
{
	switch (sc->sc_rfk.iqk.iqk_band[path]) {
	case RTW89_BAND_2G:
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_GR0,
		    _g_power_range[gp]);
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_GR1,
		    _g_track_range[gp]);
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_TG,
		    _g_gain_bb[gp]);
		rtwb_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD,
		    _g_itqt[gp]);
		break;
	case RTW89_BAND_5G:
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_GR0,
		    _a_power_range[gp]);
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_GR1,
		    _a_track_range[gp]);
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_TG,
		    _a_gain_bb[gp]);
		rtwb_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD,
		    _a_itqt[gp]);
		break;
	default:
		break;
	}
}

/* _txk_group_sel */
static int
rtwb_iqk_txk_group_sel(struct rtwb_softc *sc, uint8_t path)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	int fail, kfail = 0;
	uint8_t gp;

	for (gp = 0x0; gp < RTW8852B_RXK_GROUP_NR; gp++) {
		rtwb_iqk_set_tx_gain(sc, path, gp);

		rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8),
		    B_CFIR_LUT_SEL, 0x1);
		rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8),
		    B_CFIR_LUT_SET, 0x1);
		rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8),
		    B_CFIR_LUT_G2, 0x0);
		rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8),
		    B_CFIR_LUT_GP, gp);
		rtwb_phy_write32_mask(sc, R_NCTL_N1, B_NCTL_N1_CIP, 0x00);
		fail = rtwb_iqk_one_shot(sc, path, ID_TXK);
		rtwb_phy_write32_mask(sc, R_IQKINF, BIT(8 + gp + path * 4),
		    fail);
		kfail |= fail;
	}

	if (kfail) {
		iqk->nb_txcfir[path] = 0x40000002;
		rtwb_phy_write32_mask(sc, R_IQK_RES + (path << 8),
		    B_IQK_RES_TXCFIR, 0x0);
		iqk->is_wb_txiqk[path] = 0;
	} else {
		iqk->nb_txcfir[path] = 0x40000000;
		rtwb_phy_write32_mask(sc, R_IQK_RES + (path << 8),
		    B_IQK_RES_TXCFIR, 0x5);
		iqk->is_wb_txiqk[path] = 1;
	}

	return kfail;
}

/* _iqk_nbtxk */
static int
rtwb_iqk_nbtxk(struct rtwb_softc *sc, uint8_t path)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	const uint8_t gp = 0x2;
	int kfail;

	rtwb_iqk_set_tx_gain(sc, path, gp);

	rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SEL,
	    0x1);
	rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SET,
	    0x1);
	rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_G2,
	    0x0);
	rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_GP,
	    gp);
	rtwb_phy_write32_mask(sc, R_NCTL_N1, B_NCTL_N1_CIP, 0x00);
	kfail = rtwb_iqk_one_shot(sc, path, ID_NBTXK);

	if (!kfail)
		iqk->nb_txcfir[path] = rtwb_phy_read32_mask(sc,
		    R_TXIQC + (path << 8), MASKDWORD) | 0x2;
	else
		iqk->nb_txcfir[path] = 0x40000002;

	return kfail;
}

/* _lok_res_table */
static void
rtwb_iqk_lok_res_table(struct rtwb_softc *sc, uint8_t path, uint8_t ibias)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	uint32_t val;

	DPRINTF(("%s: [IQK] S%x, ibias = %x\n", DEVNAME(sc), path, ibias));

	rtwb_phy_write_rf_v1(sc, path, RR_LUTWE, RFREG_MASK, 0x2);
	if (iqk->iqk_band[path] == RTW89_BAND_2G)
		rtwb_phy_write_rf_v1(sc, path, RR_LUTWA, RFREG_MASK, 0x0);
	else
		rtwb_phy_write_rf_v1(sc, path, RR_LUTWA, RFREG_MASK, 0x1);
	rtwb_phy_write_rf_v1(sc, path, RR_LUTWD0, RFREG_MASK, ibias);
	rtwb_phy_write_rf_v1(sc, path, RR_LUTWE, RFREG_MASK, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_TXVBUF, RR_TXVBUF_DACEN, 0x1);

	val = rtwb_phy_read_rf_v1(sc, path, RR_TXVBUF, RFREG_MASK);
	DPRINTF(("%s: [IQK] S%x, 0x7c = %x\n", DEVNAME(sc), path, val));
}

/* _lok_finetune_check: returns 1 if the LO leakage result is off range. */
static int
rtwb_iqk_lok_finetune_check(struct rtwb_softc *sc, uint8_t path)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	uint8_t ch = sc->sc_rfk.mcc.table_idx;
	uint32_t core_i, core_q, vbuff_i, vbuff_q, tmp;
	int is_fail1, is_fail2;

	tmp = rtwb_phy_read_rf_v1(sc, path, RR_TXMO, RFREG_MASK);
	core_i = FIELD_GET(RR_TXMO_COI, tmp);
	core_q = FIELD_GET(RR_TXMO_COQ, tmp);

	if (core_i < 0x2 || core_i > 0x1d || core_q < 0x2 || core_q > 0x1d)
		is_fail1 = 1;
	else
		is_fail1 = 0;

	iqk->lok_idac[ch][path] = tmp;

	tmp = rtwb_phy_read_rf_v1(sc, path, RR_LOKVB, RFREG_MASK);
	vbuff_i = FIELD_GET(RR_LOKVB_COI, tmp);
	vbuff_q = FIELD_GET(RR_LOKVB_COQ, tmp);

	if (vbuff_i < 0x2 || vbuff_i > 0x3d || vbuff_q < 0x2 ||
	    vbuff_q > 0x3d)
		is_fail2 = 1;
	else
		is_fail2 = 0;

	iqk->lok_vbuf[ch][path] = tmp;

	DPRINTF(("%s: [IQK] S%x, lok_idac[%x][%x] = 0x%x\n", DEVNAME(sc),
	    path, ch, path, iqk->lok_idac[ch][path]));
	DPRINTF(("%s: [IQK] S%x, lok_vbuf[%x][%x] = 0x%x\n", DEVNAME(sc),
	    path, ch, path, iqk->lok_vbuf[ch][path]));

	return is_fail1 | is_fail2;
}

/*
 * _iqk_lok. The TX gain index RR_TXIG_TG is set identically for 2 GHz
 * and 5 GHz in each step; rtw89 writes it only for those two bands.
 */
static int
rtwb_iqk_lok(struct rtwb_softc *sc, uint8_t path)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	uint8_t band = iqk->iqk_band[path];
	int known_band = band == RTW89_BAND_2G || band == RTW89_BAND_5G;

	rtwb_phy_write32_mask(sc, R_IQK_DIF4, B_IQK_DIF4_TXT, 0x021);

	switch (band) {
	case RTW89_BAND_2G:
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_GR0, 0x0);
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_GR1, 0x6);
		break;
	case RTW89_BAND_5G:
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_GR0, 0x0);
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_GR1, 0x4);
		break;
	default:
		break;
	}

	if (known_band)
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_TG, 0x0);
	rtwb_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD, 0x9);
	iqk->lok_cor_fail[0][path] = rtwb_iqk_one_shot(sc, path,
	    ID_FLOK_COARSE);

	if (known_band)
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_TG, 0x12);
	rtwb_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD, 0x24);
	rtwb_iqk_one_shot(sc, path, ID_FLOK_VBUFFER);

	if (known_band)
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_TG, 0x0);
	rtwb_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD, 0x9);
	rtwb_phy_write32_mask(sc, R_IQK_DIF4, B_IQK_DIF4_TXT, 0x021);
	iqk->lok_fin_fail[0][path] = rtwb_iqk_one_shot(sc, path,
	    ID_FLOK_FINE);

	if (known_band)
		rtwb_phy_write_rf_v1(sc, path, RR_TXIG, RR_TXIG_TG, 0x12);
	rtwb_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD, 0x24);
	rtwb_iqk_one_shot(sc, path, ID_FLOK_VBUFFER);

	return rtwb_iqk_lok_finetune_check(sc, path);
}

/* _iqk_txk_setting */
static void
rtwb_iqk_txk_setting(struct rtwb_softc *sc, uint8_t path)
{
	switch (sc->sc_rfk.iqk.iqk_band[path]) {
	case RTW89_BAND_2G:
		rtwb_phy_write_rf_v1(sc, path, RR_XALNA2, RR_XALNA2_SW2, 0x00);
		rtwb_phy_write_rf_v1(sc, path, RR_TXG1, RR_TXG1_ATT2, 0x0);
		rtwb_phy_write_rf_v1(sc, path, RR_TXG1, RR_TXG1_ATT1, 0x0);
		rtwb_phy_write_rf_v1(sc, path, RR_TXG2, RR_TXG2_ATT0, 0x1);
		rtwb_phy_write_rf_v1(sc, path, RR_TXGA, RR_TXGA_LOK_EXT, 0x0);
		rtwb_phy_write_rf_v1(sc, path, RR_LUTWE, RR_LUTWE_LOK, 0x1);
		rtwb_phy_write_rf_v1(sc, path, RR_LUTWA, RR_LUTWA_M1, 0x00);
		rtwb_phy_write_rf_v1(sc, path, RR_MOD, RR_MOD_IQK, 0x403e);
		delay(1);
		break;
	case RTW89_BAND_5G:
		rtwb_phy_write_rf_v1(sc, path, RR_XGLNA2, RR_XGLNA2_SW, 0x00);
		rtwb_phy_write_rf_v1(sc, path, RR_BIASA, RR_BIASA_A, 0x1);
		rtwb_phy_write_rf_v1(sc, path, RR_TXGA, RR_TXGA_LOK_EXT, 0x0);
		rtwb_phy_write_rf_v1(sc, path, RR_LUTWE, RR_LUTWE_LOK, 0x1);
		rtwb_phy_write_rf_v1(sc, path, RR_LUTWA, RR_LUTWA_M1, 0x80);
		rtwb_phy_write_rf_v1(sc, path, RR_MOD, RR_MOD_IQK, 0x403e);
		delay(1);
		break;
	default:
		break;
	}
}

/* _iqk_txclk_setting */
static void
rtwb_iqk_txclk_setting(struct rtwb_softc *sc)
{
	rtwb_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x1);
	rtwb_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x1);
	delay(1);
	rtwb_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15, 0x1f);
	delay(1);
	rtwb_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15, 0x13);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_15, 0x0001);
	delay(1);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_15, 0x0041);
}

/* _iqk_info_iqk */
static void
rtwb_iqk_info_iqk(struct rtwb_softc *sc, uint8_t path)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;

	rtwb_phy_write32_mask(sc, R_IQKINF, B_IQKINF_FCOR << (path * 4),
	    iqk->lok_cor_fail[0][path]);
	rtwb_phy_write32_mask(sc, R_IQKINF, B_IQKINF_FFIN << (path * 4),
	    iqk->lok_fin_fail[0][path]);
	rtwb_phy_write32_mask(sc, R_IQKINF, B_IQKINF_FTX << (path * 4),
	    iqk->iqk_tx_fail[0][path]);
	rtwb_phy_write32_mask(sc, R_IQKINF, B_IQKINF_F_RX << (path * 4),
	    iqk->iqk_rx_fail[0][path]);

	iqk->bp_iqkenable[path] = rtwb_phy_read32_mask(sc,
	    R_IQK_RES + (path << 8), MASKDWORD);
	iqk->bp_txkresult[path] = rtwb_phy_read32_mask(sc,
	    R_TXIQC + (path << 8), MASKDWORD);
	iqk->bp_rxkresult[path] = rtwb_phy_read32_mask(sc,
	    R_RXIQC + (path << 8), MASKDWORD);

	rtwb_phy_write32_mask(sc, R_IQKINF2, B_IQKINF2_KCNT, iqk->iqk_times);

	if (rtwb_phy_read32_mask(sc, R_IQKINF, B_IQKINF_FAIL << (path * 4)))
		iqk->iqk_fail_cnt++;
	rtwb_phy_write32_mask(sc, R_IQKINF2, B_IQKINF2_FCNT << (path * 4),
	    iqk->iqk_fail_cnt);
}

/* _iqk_by_path (called through _iqk_start_iqk) */
static void
rtwb_iqk_by_path(struct rtwb_softc *sc, uint8_t path)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	const int try = 3;
	uint8_t ibias = 0x1;
	int i, lok_is_fail = 0;

	rtwb_iqk_txclk_setting(sc);

	/* LOK */
	for (i = 0; i < try; i++) {
		rtwb_iqk_lok_res_table(sc, path, ibias++);
		rtwb_iqk_txk_setting(sc, path);
		lok_is_fail = rtwb_iqk_lok(sc, path);
		if (!lok_is_fail)
			break;
	}

	if (lok_is_fail)
		DPRINTF(("%s: [IQK] LOK (%d) fail\n", DEVNAME(sc), path));

	/* TXK */
	if (iqk->is_nbiqk)
		iqk->iqk_tx_fail[0][path] = rtwb_iqk_nbtxk(sc, path);
	else
		iqk->iqk_tx_fail[0][path] = rtwb_iqk_txk_group_sel(sc, path);

	/* RX */
	rtwb_iqk_rxclk_setting(sc, path);
	rtwb_iqk_rxk_setting(sc, path);
	if (iqk->is_nbiqk)
		iqk->iqk_rx_fail[0][path] = rtwb_iqk_nbrxk(sc, path);
	else
		iqk->iqk_rx_fail[0][path] = rtwb_iqk_rxk_group_sel(sc, path);

	rtwb_iqk_info_iqk(sc, path);
}

/* _iqk_get_ch_info */
static void
rtwb_iqk_get_ch_info(struct rtwb_softc *sc, uint8_t path)
{
	const struct rtwb_chan *chan = &sc->sc_chan;
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	uint8_t idx = sc->sc_rfk.mcc.table_idx;
	uint32_t reg_rf18, reg_35c;

	reg_rf18 = rtwb_phy_read_rf_v1(sc, path, RR_CFGCH, RFREG_MASK);
	reg_35c = rtwb_phy_read32_mask(sc, R_CIRST, B_CIRST_SYN);

	iqk->iqk_band[path] = chan->band_type;
	iqk->iqk_bw[path] = chan->band_width;
	iqk->iqk_ch[path] = chan->channel;
	iqk->iqk_mcc_ch[idx][path] = chan->channel;
	iqk->iqk_table_idx[path] = idx;

	DPRINTF(("%s: [IQK] S%x, 0x18 = 0x%x, idx = %x, times = 0x%x\n",
	    DEVNAME(sc), path, reg_rf18, idx, iqk->iqk_times));

	if (reg_35c == 0x01)
		iqk->syn1to2 = 0x1;
	else
		iqk->syn1to2 = 0x0;

	rtwb_phy_write32_mask(sc, R_IQKINF, B_IQKINF_VER, RTW8852B_IQK_VER);
	/* 2GHz/5GHz/6GHz = 0/1/2 */
	rtwb_phy_write32_mask(sc, R_IQKCH, B_IQKCH_BAND << (path * 16),
	    iqk->iqk_band[path]);
	/* 20/40/80 = 0/1/2 */
	rtwb_phy_write32_mask(sc, R_IQKCH, B_IQKCH_BW << (path * 16),
	    iqk->iqk_bw[path]);
	rtwb_phy_write32_mask(sc, R_IQKCH, B_IQKCH_CH << (path * 16),
	    iqk->iqk_ch[path]);
}

/* _iqk_restore */
static void
rtwb_iqk_restore(struct rtwb_softc *sc, uint8_t path)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	int fail;

	rtwb_phy_write32_mask(sc, R_TXIQC + (path << 8), MASKDWORD,
	    iqk->nb_txcfir[path]);
	rtwb_phy_write32_mask(sc, R_RXIQC + (path << 8), MASKDWORD,
	    iqk->nb_rxcfir[path]);
	rtwb_phy_write32_mask(sc, R_NCTL_CFG, MASKDWORD,
	    0x00000e19 + (path << 4));
	fail = rtwb_iqk_check_cal(sc, path);

	DPRINTF(("%s: [IQK] restore result = %x\n", DEVNAME(sc), fail));

	rtwb_phy_write32_mask(sc, R_NCTL_N1, B_NCTL_N1_CIP, 0x00);
	rtwb_phy_write32_mask(sc, R_NCTL_RPT, MASKDWORD, 0x00000000);
	rtwb_phy_write32_mask(sc, R_KIP_SYSCFG, MASKDWORD, 0x80000000);
	rtwb_phy_write32_mask(sc, R_CFIR_SYS, B_IQK_RES_K, 0x0);
	rtwb_phy_write32_mask(sc, R_IQRSN, B_IQRSN_K1, 0x0);
	rtwb_phy_write32_mask(sc, R_IQRSN, B_IQRSN_K2, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_LUTWE, RR_LUTWE_LOK, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_LUTWE, RR_LUTWE_LOK, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_MOD, RR_MOD_MASK, 0x3);
	rtwb_phy_write_rf_v1(sc, path, RR_RSV1, RR_RSV1_RST, 0x1);
	rtwb_phy_write_rf_v1(sc, path, RR_BBDC, RR_BBDC_SEL, 0x1);
}

/* _iqk_afebb_restore */
static void
rtwb_iqk_afebb_restore(struct rtwb_softc *sc)
{
	switch (rtwb_rfk_kpath(sc)) {
	case RF_A:
	case RF_B:
		return;
	default:
		rtwb_rfk_parser(sc, rtw8852b_restore_nondbcc_path01);
		break;
	}
}

/* _iqk_preset */
static void
rtwb_iqk_preset(struct rtwb_softc *sc, uint8_t path)
{
	uint8_t idx = sc->sc_rfk.mcc.table_idx;
	uint32_t lut, coef;

	DPRINTF(("%s: [IQK] idx = %x\n", DEVNAME(sc), idx));

	rtwb_phy_write32_mask(sc, R_COEF_SEL + (path << 8), B_COEF_SEL_IQC,
	    idx);
	rtwb_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_G3,
	    idx);

	rtwb_phy_write_rf_v1(sc, path, RR_RSV1, RR_RSV1_RST, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_BBDC, RR_BBDC_SEL, 0x0);
	rtwb_phy_write32_mask(sc, R_NCTL_RPT, MASKDWORD, 0x00000080);
	rtwb_phy_write32_mask(sc, R_KIP_SYSCFG, MASKDWORD, 0x81ff010a);

	lut = rtwb_phy_read32_mask(sc, R_CFIR_LUT + (path << 8), MASKDWORD);
	coef = rtwb_phy_read32_mask(sc, R_COEF_SEL + (path << 8), MASKDWORD);
	DPRINTF(("%s: [IQK](1) S%x, 0x8%x54 = 0x%x, 0x8%x04 = 0x%x\n",
	    DEVNAME(sc), path, 1 << path, lut, 1 << path, coef));
}

/* _iqk_macbb_setting */
static void
rtwb_iqk_macbb_setting(struct rtwb_softc *sc)
{
	switch (rtwb_rfk_kpath(sc)) {
	case RF_A:
	case RF_B:
		return;
	default:
		rtwb_rfk_parser(sc, rtw8852b_set_nondbcc_path01);
		break;
	}
}

/* _iqk_init */
static void
rtwb_iqk_init(struct rtwb_softc *sc)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	uint8_t idx, path;

	rtwb_phy_write32_mask(sc, R_IQKINF, MASKDWORD, 0x0);
	if (iqk->is_iqk_init)
		return;

	iqk->is_iqk_init = 1;
	iqk->is_nbiqk = 0;
	iqk->iqk_times = 0x0;

	for (idx = 0; idx < RTW89_IQK_CHS_NR; idx++) {
		for (path = 0; path < RTW8852B_IQK_SS; path++) {
			iqk->lok_cor_fail[idx][path] = 0;
			iqk->lok_fin_fail[idx][path] = 0;
			iqk->iqk_tx_fail[idx][path] = 0;
			iqk->iqk_rx_fail[idx][path] = 0;
			iqk->iqk_mcc_ch[idx][path] = 0x0;
			iqk->iqk_table_idx[path] = 0x0;
		}
	}
}

/* _doiqk */
static void
rtwb_iqk_doiqk(struct rtwb_softc *sc, uint8_t path)
{
	struct rtwb_iqk_info *iqk = &sc->sc_rfk.iqk;
	uint32_t backup_bb_val[BACKUP_BB_REGS_NR];
	uint32_t backup_rf_val[RTW8852B_IQK_SS][BACKUP_RF_REGS_NR];
	uint8_t phy_map = rtwb_coex_phymap(sc, RTW89_PHY_0, RF_AB);

	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_IQK,
	    BTC_WRFK_ONESHOT_START);

	iqk->iqk_times++;
	iqk->version = RTW8852B_IQK_VER;

	DPRINTF(("%s: [IQK] start, version 0x%x\n", DEVNAME(sc),
	    iqk->version));
	rtwb_iqk_get_ch_info(sc, path);

	rtwb_rfk_backup_bb_reg(sc, backup_bb_val);
	rtwb_rfk_backup_rf_reg(sc, backup_rf_val[path], path);
	rtwb_iqk_macbb_setting(sc);
	rtwb_iqk_preset(sc, path);
	rtwb_iqk_by_path(sc, path);
	rtwb_iqk_restore(sc, path);
	rtwb_iqk_afebb_restore(sc);
	rtwb_rfk_restore_bb_reg(sc, backup_bb_val);
	rtwb_rfk_restore_rf_reg(sc, backup_rf_val[path], path);

	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_IQK,
	    BTC_WRFK_ONESHOT_STOP);
}

/* _iqk */
static void
rtwb_iqk_paths(struct rtwb_softc *sc)
{
	switch (rtwb_rfk_kpath(sc)) {
	case RF_A:
		rtwb_iqk_doiqk(sc, RF_PATH_A);
		break;
	case RF_B:
		rtwb_iqk_doiqk(sc, RF_PATH_B);
		break;
	case RF_AB:
		rtwb_iqk_doiqk(sc, RF_PATH_A);
		rtwb_iqk_doiqk(sc, RF_PATH_B);
		break;
	default:
		break;
	}
}

/* rtw8852b_iqk (RTW89_PHY_0, RTW89_CHANCTX_0) */
void
rtwb_rfk_iqk(struct rtwb_softc *sc)
{
	uint8_t phy_map = rtwb_coex_phymap(sc, RTW89_PHY_0, 0);
	uint32_t tx_en;

	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_IQK, BTC_WRFK_START);
	rtwb_mac_stop_sch_tx(sc, &tx_en);
	rtwb_rfk_wait_rx_mode(sc, rtwb_rfk_kpath(sc));

	rtwb_iqk_init(sc);
	rtwb_iqk_paths(sc);

	rtwb_mac_resume_sch_tx(sc, tx_en);
	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_IQK, BTC_WRFK_STOP);
}
