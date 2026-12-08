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
 * Digital predistortion calibration (rtw89 rtw8852b_rfk.c, DPK part).
 * The PA output is looped back inside the chip; the KIP engine measures
 * it and computes the predistortion coefficients for the channel.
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

#define RTW8852B_DPK_VER	0x0d
#define RTW8852B_RF_REL_VERSION	34
#define RTW8852B_DPK_RF_PATH	2
#define RTW8852B_DPK_KIP_REG_NUM 3
#define DPK_TXAGC_LOWER		0x2e
#define DPK_TXAGC_UPPER		0x3f
#define RFREG_MASKRXBB		0x003e0
#define RFREG_MASKMODE		0xf0000

/* enum rtw8852b_dpk_id: KIP one-shot commands */
#define LBK_RXIQK		0x06
#define SYNC			0x10
#define MDPK_IDL		0x11
#define GAIN_LOSS		0x13
#define DPK_RXAGC		0x15
#define KIP_PRESET		0x16
#define DPK_TXAGC		0x19

/* enum dpk_agc_step */
#define DPK_AGC_STEP_SYNC_DGAIN		0
#define DPK_AGC_STEP_GAIN_ADJ		1
#define DPK_AGC_STEP_GAIN_LOSS_IDX	2
#define DPK_AGC_STEP_GL_GT_CRITERION	3
#define DPK_AGC_STEP_GL_LT_CRITERION	4
#define DPK_AGC_STEP_SET_TX_GAIN	5

/* rtw8852b_rfk_table.c */
static const struct rtwb_reg5_def rtw8852b_dpk_afe_defs[] = {
	RFK_WM(0x20fc, 0xffff0000, 0x0303),
	RFK_WM(0x12b8, BIT(30), 0x1),
	RFK_WM(0x32b8, BIT(30), 0x1),
	RFK_WM(0x030c, 0xff000000, 0x13),
	RFK_WM(0x032c, 0xffff0000, 0x0041),
	RFK_WM(0x12b8, BIT(28), 0x1),
	RFK_WM(0x58c8, BIT(24), 0x1),
	RFK_WM(0x78c8, BIT(24), 0x1),
	RFK_WM(0x5864, 0xc0000000, 0x3),
	RFK_WM(0x7864, 0xc0000000, 0x3),
	RFK_WM(0x2008, 0x01FFFFFF, 0x1ffffff),
	RFK_WM(0x0c1c, BIT(2), 0x1),
	RFK_WM(0x0700, BIT(27), 0x1),
	RFK_WM(0x0c70, 0x000003FF, 0x3ff),
	RFK_WM(0x0c60, 0x00000003, 0x3),
	RFK_WM(0x0c6c, BIT(0), 0x1),
	RFK_WM(0x58ac, BIT(27), 0x1),
	RFK_WM(0x78ac, BIT(27), 0x1),
	RFK_WM(0x0c3c, BIT(9), 0x1),
	RFK_WM(0x2344, BIT(31), 0x1),
	RFK_WM(0x4490, BIT(31), 0x1),
	RFK_WM(0x12a0, 0x000ff000, 0xbf),
	RFK_WM(0x32a0, 0x000f0000, 0xb),
	RFK_WM(0x0700, 0x07000000, 0x5),
	RFK_WM(0x20fc, 0xffff0000, 0x3333),
	RFK_WM(0x580c, BIT(15), 0x1),
	RFK_WM(0x5800, 0x0000ffff, 0x0000),
	RFK_WM(0x780c, BIT(15), 0x1),
	RFK_WM(0x7800, 0x0000ffff, 0x0000),
};

static const struct rtwb_reg5_def rtw8852b_dpk_afe_restore_defs[] = {
	RFK_WM(0x20fc, 0xffff0000, 0x0303),
	RFK_WM(0x12b8, BIT(30), 0x0),
	RFK_WM(0x32b8, BIT(30), 0x0),
	RFK_WM(0x5864, 0xc0000000, 0x0),
	RFK_WM(0x7864, 0xc0000000, 0x0),
	RFK_WM(0x2008, 0x01FFFFFF, 0x0),
	RFK_WM(0x0c1c, BIT(2), 0x0),
	RFK_WM(0x0700, BIT(27), 0x0),
	RFK_WM(0x0c70, 0x000003FF, 0x63),
	RFK_WM(0x12a0, 0x000FF000, 0x00),
	RFK_WM(0x32a0, 0x000FF000, 0x00),
	RFK_WM(0x0700, 0x07000000, 0x0),
	RFK_WM(0x5864, BIT(29), 0x0),
	RFK_WM(0x7864, BIT(29), 0x0),
	RFK_WM(0x20fc, 0xffff0000, 0x0000),
	RFK_WM(0x58c8, BIT(24), 0x0),
	RFK_WM(0x78c8, BIT(24), 0x0),
	RFK_WM(0x0c3c, BIT(9), 0x0),
	RFK_WM(0x580c, BIT(15), 0x0),
	RFK_WM(0x58e4, 0x18000000, 0x1),
	RFK_WM(0x58e4, 0x18000000, 0x2),
	RFK_WM(0x780c, BIT(15), 0x0),
	RFK_WM(0x78e4, 0x18000000, 0x1),
	RFK_WM(0x78e4, 0x18000000, 0x2),
};

static const struct rtwb_reg5_def rtw8852b_dpk_kip_defs[] = {
	RFK_WM(0x8008, 0xffffffff, 0x00000000),
	RFK_WM(0x8088, 0xffffffff, 0x80000000),
};

/* abs(sign_extend32(v, 11)) */
static uint32_t
rtwb_dpk_abs_s12(uint32_t v)
{
	int32_t s = (int32_t)((v & 0xfff) << 20) >> 20;

	return s < 0 ? -s : s;
}

/* _dpk_bkup_kip */
static void
rtwb_dpk_bkup_kip(struct rtwb_softc *sc, const uint32_t *reg,
    uint32_t reg_bkup[][RTW8852B_DPK_KIP_REG_NUM], int path)
{
	int i;

	for (i = 0; i < RTW8852B_DPK_KIP_REG_NUM; i++) {
		reg_bkup[path][i] = rtwb_phy_read32_mask(sc,
		    reg[i] + (path << 8), MASKDWORD);
		DPRINTF(("%s: [DPK] Backup 0x%x = %x\n", DEVNAME(sc),
		    reg[i] + (path << 8), reg_bkup[path][i]));
	}
}

/* _dpk_reload_kip */
static void
rtwb_dpk_reload_kip(struct rtwb_softc *sc, const uint32_t *reg,
    uint32_t reg_bkup[][RTW8852B_DPK_KIP_REG_NUM], int path)
{
	int i;

	for (i = 0; i < RTW8852B_DPK_KIP_REG_NUM; i++) {
		rtwb_phy_write32_mask(sc, reg[i] + (path << 8), MASKDWORD,
		    reg_bkup[path][i]);
		DPRINTF(("%s: [DPK] Reload 0x%x = %x\n", DEVNAME(sc),
		    reg[i] + (path << 8), reg_bkup[path][i]));
	}
}

/* _dpk_order_convert */
static uint8_t
rtwb_dpk_order_convert(struct rtwb_softc *sc)
{
	uint8_t order, val;

	order = rtwb_phy_read32_mask(sc, R_LDL_NORM, B_LDL_NORM_OP);
	val = 0x3 >> order;

	DPRINTF(("%s: [DPK] convert MDPD order to 0x%x\n", DEVNAME(sc), val));
	return val;
}

/* _dpk_onoff */
static void
rtwb_dpk_onoff(struct rtwb_softc *sc, int path, int off)
{
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;
	uint8_t val, kidx = dpk->cur_idx[path];

	val = dpk->is_dpk_enable && !off && dpk->bp[path][kidx].path_ok;

	rtwb_phy_write32_mask(sc, R_DPD_CH0A + (path << 8) + (kidx << 2),
	    MASKBYTE3, rtwb_dpk_order_convert(sc) << 1 | val);

	DPRINTF(("%s: [DPK] S%d[%d] DPK %s\n", DEVNAME(sc), path, kidx,
	    dpk->is_dpk_enable && !off ? "enable" : "disable"));
}

/* _dpk_one_shot */
static void
rtwb_dpk_one_shot(struct rtwb_softc *sc, int path, uint8_t id)
{
	uint16_t dpk_cmd;

	dpk_cmd = (id << 8) | (0x19 + (path << 4));
	rtwb_phy_write32_mask(sc, R_NCTL_CFG, MASKDWORD, dpk_cmd);

	/* read_poll_timeout_atomic(..., val == 0x55, 1, 20000, ...) */
	if (rtwb_poll32(sc, 0xbff8 + RTWB_PHY_CR_BASE, MASKBYTE0, 0x55,
	    1, 20000, NULL))
		DPRINTF(("%s: [DPK] one-shot over 20ms\n", DEVNAME(sc)));

	delay(1);

	rtwb_phy_write32_mask(sc, R_KIP_RPT1, MASKDWORD, 0x00030000);

	/* read_poll_timeout_atomic(..., val == 0x8000, 1, 2000, ...) */
	if (rtwb_poll32(sc, 0x80fc + RTWB_PHY_CR_BASE, MASKLWORD, 0x8000,
	    1, 2000, NULL))
		DPRINTF(("%s: [DPK] one-shot over 20ms\n", DEVNAME(sc)));

	rtwb_phy_write32_mask(sc, R_NCTL_N1, MASKBYTE0, 0x0);

	DPRINTF(("%s: [DPK] one-shot 0x%x = 0x%x\n", DEVNAME(sc), id,
	    dpk_cmd));
}

/* _dpk_rx_dck */
static void
rtwb_dpk_rx_dck(struct rtwb_softc *sc, int path)
{
	rtwb_phy_write_rf_v1(sc, path, RR_RXBB2, RR_EN_TIA_IDA, 0x3);
	rtwb_rfk_set_rx_dck(sc, path);
}

/* _dpk_information */
static void
rtwb_dpk_information(struct rtwb_softc *sc, int path)
{
	const struct rtwb_chan *chan = &sc->sc_chan;
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;
	uint8_t kidx = dpk->cur_idx[path];

	dpk->bp[path][kidx].band = chan->band_type;
	dpk->bp[path][kidx].ch = chan->channel;
	dpk->bp[path][kidx].bw = chan->band_width;

	DPRINTF(("%s: [DPK] S%d[%d]: TSSI %d, band %d, CH%d, bw %d\n",
	    DEVNAME(sc), path, kidx, sc->sc_rfk.is_tssi_mode[path],
	    dpk->bp[path][kidx].band, dpk->bp[path][kidx].ch,
	    dpk->bp[path][kidx].bw));
}

/* _dpk_bb_afe_setting */
static void
rtwb_dpk_bb_afe_setting(struct rtwb_softc *sc, uint8_t kpath)
{
	rtwb_rfk_parser(sc, rtw8852b_dpk_afe_defs);

	if (sc->sc_chan.band_width == RTW89_CHANNEL_WIDTH_80) {
		rtwb_phy_write32_mask(sc, R_P0_CFCH_BW1, B_P0_CFCH_EX, 0x1);
		rtwb_phy_write32_mask(sc, R_PATH1_BW_SEL_V1,
		    B_PATH1_BW_SEL_EX, 0x1);
	}

	DPRINTF(("%s: [DPK] Set BB/AFE (kpath=%d)\n", DEVNAME(sc), kpath));
}

/* _dpk_bb_afe_restore */
static void
rtwb_dpk_bb_afe_restore(struct rtwb_softc *sc, uint8_t kpath)
{
	rtwb_rfk_parser(sc, rtw8852b_dpk_afe_restore_defs);

	DPRINTF(("%s: [DPK] Restore BB/AFE (kpath=%d)\n", DEVNAME(sc),
	    kpath));

	if (sc->sc_chan.band_width == RTW89_CHANNEL_WIDTH_80) {
		rtwb_phy_write32_mask(sc, R_P0_CFCH_BW1, B_P0_CFCH_EX, 0x0);
		rtwb_phy_write32_mask(sc, R_PATH1_BW_SEL_V1,
		    B_PATH1_BW_SEL_EX, 0x0);
	}
}

/* _dpk_tssi_pause */
static void
rtwb_dpk_tssi_pause(struct rtwb_softc *sc, int path, int is_pause)
{
	rtwb_phy_write32_mask(sc, R_P0_TSSI_TRK + (path << 13),
	    B_P0_TSSI_TRK_EN, is_pause);

	DPRINTF(("%s: [DPK] S%d TSSI %s\n", DEVNAME(sc), path,
	    is_pause ? "pause" : "resume"));
}

/* _dpk_kip_restore */
static void
rtwb_dpk_kip_restore(struct rtwb_softc *sc, int path)
{
	rtwb_rfk_parser(sc, rtw8852b_dpk_kip_defs);

	if (sc->sc_cv > RTWB_CHIP_CAV)
		rtwb_phy_write32_mask(sc, R_DPD_COM + (path << 8),
		    B_DPD_COM_OF, 0x1);

	DPRINTF(("%s: [DPK] S%d restore KIP\n", DEVNAME(sc), path));
}

/* _dpk_lbk_rxiqk */
static void
rtwb_dpk_lbk_rxiqk(struct rtwb_softc *sc, int path)
{
	uint8_t cur_rxbb;
	uint32_t tmp;

	cur_rxbb = rtwb_phy_read_rf_v1(sc, path, RR_MOD, RFREG_MASKRXBB);

	rtwb_phy_write32_mask(sc, R_MDPK_RX_DCK, B_MDPK_RX_DCK_EN, 0x1);
	rtwb_phy_write32_mask(sc, R_IQK_RES + (path << 8), B_IQK_RES_RXCFIR,
	    0x0);

	tmp = rtwb_phy_read_rf_v1(sc, path, RR_CFGCH, RFREG_MASK);
	rtwb_phy_write_rf_v1(sc, path, RR_RSV4, RFREG_MASK, tmp);
	rtwb_phy_write_rf_v1(sc, path, RR_MOD, RFREG_MASKMODE, 0xd);
	rtwb_phy_write_rf_v1(sc, path, RR_RXK, RR_RXK_PLLEN, 0x1);

	if (cur_rxbb >= 0x11)
		rtwb_phy_write_rf_v1(sc, path, RR_TXIQK, RR_TXIQK_ATT1, 0x13);
	else if (cur_rxbb <= 0xa)
		rtwb_phy_write_rf_v1(sc, path, RR_TXIQK, RR_TXIQK_ATT1, 0x00);
	else
		rtwb_phy_write_rf_v1(sc, path, RR_TXIQK, RR_TXIQK_ATT1, 0x05);

	rtwb_phy_write_rf_v1(sc, path, RR_XGLNA2, RR_XGLNA2_SW, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_RXKPLL, RR_RXKPLL_POW, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_RXKPLL, RFREG_MASK, 0x80014);
	delay(70);

	rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
	rtwb_phy_write32_mask(sc, R_IQK_DIF4, B_IQK_DIF4_RXT, 0x025);

	rtwb_dpk_one_shot(sc, path, LBK_RXIQK);

	tmp = rtwb_phy_read32_mask(sc, R_RXIQC, MASKDWORD);
	DPRINTF(("%s: [DPK] S%d LBK RXIQC = 0x%x\n", DEVNAME(sc), path, tmp));

	rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_RXK, RR_RXK_PLLEN, 0x0);
	rtwb_phy_write32_mask(sc, R_MDPK_RX_DCK, B_MDPK_RX_DCK_EN, 0x0);
	rtwb_phy_write32_mask(sc, R_KPATH_CFG, B_KPATH_CFG_ED, 0x0);
	rtwb_phy_write32_mask(sc, R_LOAD_COEF + (path << 8), B_LOAD_COEF_DI,
	    0x1);
	rtwb_phy_write_rf_v1(sc, path, RR_MOD, RFREG_MASKMODE, 0x5);
}

/* _dpk_get_thermal */
static void
rtwb_dpk_get_thermal(struct rtwb_softc *sc, uint8_t kidx, int path)
{
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;

	rtwb_phy_write_rf_v1(sc, path, RR_TM, RR_TM_TRI, 0x1);
	rtwb_phy_write_rf_v1(sc, path, RR_TM, RR_TM_TRI, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_TM, RR_TM_TRI, 0x1);

	delay(200);

	dpk->bp[path][kidx].ther_dpk = rtwb_phy_read_rf_v1(sc, path, RR_TM,
	    RR_TM_VAL);

	DPRINTF(("%s: [DPK] thermal@DPK = 0x%x\n", DEVNAME(sc),
	    dpk->bp[path][kidx].ther_dpk));
}

/* _dpk_rf_setting */
static void
rtwb_dpk_rf_setting(struct rtwb_softc *sc, uint8_t gain, int path,
    uint8_t kidx)
{
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;
	uint32_t rf0, rf11, rf1a;

	if (dpk->bp[path][kidx].band == RTW89_BAND_2G) {
		rtwb_phy_write_rf_v1(sc, path, RR_MOD, RFREG_MASK, 0x50220);
		rtwb_phy_write_rf_v1(sc, path, RR_RXBB, RR_RXBB_FATT, 0xf2);
		rtwb_phy_write_rf_v1(sc, path, RR_LUTDBG, RR_LUTDBG_TIA, 0x1);
		rtwb_phy_write_rf_v1(sc, path, RR_TIA, RR_TIA_N6, 0x1);
	} else {
		rtwb_phy_write_rf_v1(sc, path, RR_MOD, RFREG_MASK, 0x50220);
		rtwb_phy_write_rf_v1(sc, path, RR_RXA2, RR_RAA2_SWATT, 0x5);
		rtwb_phy_write_rf_v1(sc, path, RR_LUTDBG, RR_LUTDBG_TIA, 0x1);
		rtwb_phy_write_rf_v1(sc, path, RR_TIA, RR_TIA_N6, 0x1);
		rtwb_phy_write_rf_v1(sc, path, RR_RXA_LNA, RFREG_MASK, 0x920FC);
		rtwb_phy_write_rf_v1(sc, path, RR_XALNA2, RFREG_MASK, 0x002C0);
		rtwb_phy_write_rf_v1(sc, path, RR_IQGEN, RFREG_MASK, 0x38800);
	}

	rtwb_phy_write_rf_v1(sc, path, RR_RCKD, RR_RCKD_BW, 0x1);
	rtwb_phy_write_rf_v1(sc, path, RR_BTC, RR_BTC_TXBB,
	    dpk->bp[path][kidx].bw + 1);
	rtwb_phy_write_rf_v1(sc, path, RR_BTC, RR_BTC_RXBB, 0x0);

	rf0 = rtwb_phy_read_rf_v1(sc, path, RR_MOD, RFREG_MASK);
	rf11 = rtwb_phy_read_rf_v1(sc, path, RR_TXIG, RFREG_MASK);
	rf1a = rtwb_phy_read_rf_v1(sc, path, RR_BTC, RFREG_MASK);
	DPRINTF(("%s: [DPK] ARF 0x0/0x11/0x1a = 0x%x/ 0x%x/ 0x%x\n",
	    DEVNAME(sc), rf0, rf11, rf1a));
}

/* _dpk_bypass_rxcfir */
static void
rtwb_dpk_bypass_rxcfir(struct rtwb_softc *sc, int path, int is_bypass)
{
	uint32_t val;

	if (is_bypass) {
		rtwb_phy_write32_mask(sc, R_RXIQC + (path << 8),
		    B_RXIQC_BYPASS2, 0x1);
		rtwb_phy_write32_mask(sc, R_RXIQC + (path << 8),
		    B_RXIQC_BYPASS, 0x1);
		val = rtwb_phy_read32_mask(sc, R_RXIQC + (path << 8),
		    MASKDWORD);
		DPRINTF(("%s: [DPK] Bypass RXIQC (0x8%d3c = 0x%x)\n",
		    DEVNAME(sc), 1 + path, val));
	} else {
		rtwb_phy_write32_clr(sc, R_RXIQC + (path << 8),
		    B_RXIQC_BYPASS2);
		rtwb_phy_write32_clr(sc, R_RXIQC + (path << 8),
		    B_RXIQC_BYPASS);
		val = rtwb_phy_read32_mask(sc, R_RXIQC + (path << 8),
		    MASKDWORD);
		DPRINTF(("%s: [DPK] restore 0x8%d3c = 0x%x\n",
		    DEVNAME(sc), 1 + path, val));
	}
}

/* _dpk_tpg_sel */
static void
rtwb_dpk_tpg_sel(struct rtwb_softc *sc, int path, uint8_t kidx)
{
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;

	if (dpk->bp[path][kidx].bw == RTW89_CHANNEL_WIDTH_80)
		rtwb_phy_write32_clr(sc, R_TPG_MOD, B_TPG_MOD_F);
	else if (dpk->bp[path][kidx].bw == RTW89_CHANNEL_WIDTH_40)
		rtwb_phy_write32_mask(sc, R_TPG_MOD, B_TPG_MOD_F, 0x2);
	else
		rtwb_phy_write32_mask(sc, R_TPG_MOD, B_TPG_MOD_F, 0x1);

	DPRINTF(("%s: [DPK] TPG_Select for bw %d\n", DEVNAME(sc),
	    dpk->bp[path][kidx].bw));
}

/* _dpk_table_select */
static void
rtwb_dpk_table_select(struct rtwb_softc *sc, int path, uint8_t kidx,
    uint8_t gain)
{
	uint8_t val;

	val = 0x80 + kidx * 0x20 + gain * 0x10;
	rtwb_phy_write32_mask(sc, R_DPD_CH0 + (path << 8), MASKBYTE3, val);
	DPRINTF(("%s: [DPK] table select for Kidx[%d], Gain[%d] (0x%x)\n",
	    DEVNAME(sc), kidx, gain, val));
}

/* _dpk_sync_check: returns 1 if the sync failed. */
static int
rtwb_dpk_sync_check(struct rtwb_softc *sc, int path, uint8_t kidx)
{
#define DPK_SYNC_TH_DC_I	200
#define DPK_SYNC_TH_DC_Q	200
#define DPK_SYNC_TH_CORR	170
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;
	uint16_t dc_i, dc_q;
	uint8_t corr_val, corr_idx;

	rtwb_phy_write32_clr(sc, R_KIP_RPT1, B_KIP_RPT1_SEL);

	corr_idx = rtwb_phy_read32_mask(sc, R_RPT_COM, B_PRT_COM_CORI);
	corr_val = rtwb_phy_read32_mask(sc, R_RPT_COM, B_PRT_COM_CORV);

	DPRINTF(("%s: [DPK] S%d Corr_idx / Corr_val = %d / %d\n",
	    DEVNAME(sc), path, corr_idx, corr_val));

	dpk->corr_idx[path][kidx] = corr_idx;
	dpk->corr_val[path][kidx] = corr_val;

	rtwb_phy_write32_mask(sc, R_KIP_RPT1, B_KIP_RPT1_SEL, 0x9);

	dc_i = rtwb_phy_read32_mask(sc, R_RPT_COM, B_PRT_COM_DCI);
	dc_q = rtwb_phy_read32_mask(sc, R_RPT_COM, B_PRT_COM_DCQ);

	dc_i = rtwb_dpk_abs_s12(dc_i);
	dc_q = rtwb_dpk_abs_s12(dc_q);

	DPRINTF(("%s: [DPK] S%d DC I/Q, = %d / %d\n", DEVNAME(sc), path,
	    dc_i, dc_q));

	dpk->dc_i[path][kidx] = dc_i;
	dpk->dc_q[path][kidx] = dc_q;

	return dc_i > DPK_SYNC_TH_DC_I || dc_q > DPK_SYNC_TH_DC_Q ||
	    corr_val < DPK_SYNC_TH_CORR;
}

/* _dpk_sync */
static int
rtwb_dpk_sync(struct rtwb_softc *sc, int path, uint8_t kidx)
{
	rtwb_dpk_one_shot(sc, path, SYNC);

	return rtwb_dpk_sync_check(sc, path, kidx);
}

/* _dpk_dgain_read */
static uint16_t
rtwb_dpk_dgain_read(struct rtwb_softc *sc)
{
	uint16_t dgain;

	rtwb_phy_write32_mask(sc, R_KIP_RPT1, B_KIP_RPT1_SEL, 0x0);

	dgain = rtwb_phy_read32_mask(sc, R_RPT_COM, B_PRT_COM_DCI);

	DPRINTF(("%s: [DPK] DGain = 0x%x\n", DEVNAME(sc), dgain));
	return dgain;
}

/* _dpk_dgain_mapping: RXBB adjustment for the measured digital gain. */
static int8_t
rtwb_dpk_dgain_mapping(struct rtwb_softc *sc, uint16_t dgain)
{
	static const uint16_t bnd[15] = {
		0xbf1, 0xaa5, 0x97d, 0x875, 0x789, 0x6b7, 0x5fc, 0x556,
		0x4c1, 0x43d, 0x3c7, 0x35e, 0x2ac, 0x262, 0x220
	};
	int8_t offset;

	if (dgain >= bnd[0])
		offset = 0x6;
	else if (bnd[0] > dgain && dgain >= bnd[1])
		offset = 0x6;
	else if (bnd[1] > dgain && dgain >= bnd[2])
		offset = 0x5;
	else if (bnd[2] > dgain && dgain >= bnd[3])
		offset = 0x4;
	else if (bnd[3] > dgain && dgain >= bnd[4])
		offset = 0x3;
	else if (bnd[4] > dgain && dgain >= bnd[5])
		offset = 0x2;
	else if (bnd[5] > dgain && dgain >= bnd[6])
		offset = 0x1;
	else if (bnd[6] > dgain && dgain >= bnd[7])
		offset = 0x0;
	else if (bnd[7] > dgain && dgain >= bnd[8])
		offset = -1;
	else if (bnd[8] > dgain && dgain >= bnd[9])
		offset = -2;
	else if (bnd[9] > dgain && dgain >= bnd[10])
		offset = -3;
	else if (bnd[10] > dgain && dgain >= bnd[11])
		offset = -4;
	else if (bnd[11] > dgain && dgain >= bnd[12])
		offset = -5;
	else if (bnd[12] > dgain && dgain >= bnd[13])
		offset = -6;
	else if (bnd[13] > dgain && dgain >= bnd[14])
		offset = -7;
	else if (bnd[14] > dgain)
		offset = -8;
	else
		offset = 0x0;

	DPRINTF(("%s: [DPK] DGain offset = %d\n", DEVNAME(sc), offset));
	return offset;
}

/* _dpk_gainloss_read */
static uint8_t
rtwb_dpk_gainloss_read(struct rtwb_softc *sc)
{
	rtwb_phy_write32_mask(sc, R_KIP_RPT1, B_KIP_RPT1_SEL, 0x6);
	rtwb_phy_write32_mask(sc, R_DPK_CFG2, B_DPK_CFG2_ST, 0x1);

	return rtwb_phy_read32_mask(sc, R_RPT_COM, B_PRT_COM_GL);
}

/* _dpk_gainloss */
static void
rtwb_dpk_gainloss(struct rtwb_softc *sc, int path, uint8_t kidx)
{
	rtwb_dpk_table_select(sc, path, kidx, 1);
	rtwb_dpk_one_shot(sc, path, GAIN_LOSS);
}

/* _dpk_kip_preset */
static void
rtwb_dpk_kip_preset(struct rtwb_softc *sc, int path, uint8_t kidx)
{
	rtwb_dpk_tpg_sel(sc, path, kidx);
	rtwb_dpk_one_shot(sc, path, KIP_PRESET);
}

/* _dpk_kip_pwr_clk_on */
static void
rtwb_dpk_kip_pwr_clk_on(struct rtwb_softc *sc, int path)
{
	rtwb_phy_write32_mask(sc, R_NCTL_RPT, MASKDWORD, 0x00000080);
	rtwb_phy_write32_mask(sc, R_KIP_SYSCFG, MASKDWORD, 0x807f030a);
	rtwb_phy_write32_mask(sc, R_CFIR_SYS + (path << 8), MASKDWORD,
	    0xce000a08);

	DPRINTF(("%s: [DPK] KIP Power/CLK on\n", DEVNAME(sc)));
}

/* _dpk_kip_set_txagc */
static void
rtwb_dpk_kip_set_txagc(struct rtwb_softc *sc, int path, uint8_t txagc)
{
	rtwb_phy_write_rf_v1(sc, path, RR_TXAGC, RFREG_MASK, txagc);
	rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
	rtwb_dpk_one_shot(sc, path, DPK_TXAGC);
	rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x0);

	DPRINTF(("%s: [DPK] set TXAGC = 0x%x\n", DEVNAME(sc), txagc));
}

/* _dpk_kip_set_rxagc */
static void
rtwb_dpk_kip_set_rxagc(struct rtwb_softc *sc, int path)
{
	uint32_t tmp, rxbb, rf_rxbb;

	tmp = rtwb_phy_read_rf_v1(sc, path, RR_MOD, RFREG_MASK);
	rtwb_phy_write32_mask(sc, R_KIP_MOD, B_KIP_MOD, tmp);
	rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
	rtwb_dpk_one_shot(sc, path, DPK_RXAGC);
	rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x0);
	rtwb_phy_write32_mask(sc, R_KIP_RPT1, B_KIP_RPT1_SEL_V1, 0x8);

	rxbb = rtwb_phy_read32_mask(sc, R_RPT_COM, B_PRT_COM_RXBB_V1);
	rf_rxbb = rtwb_phy_read_rf_v1(sc, path, RR_MOD, RFREG_MASKRXBB);
	DPRINTF(("%s: [DPK] set RXBB = 0x%x (RF0x0[9:5] = 0x%x)\n",
	    DEVNAME(sc), rxbb, rf_rxbb));
}

/* _dpk_set_offset */
static uint8_t
rtwb_dpk_set_offset(struct rtwb_softc *sc, int path, int8_t gain_offset)
{
	uint8_t txagc;

	txagc = rtwb_phy_read_rf_v1(sc, path, RR_TXAGC, RFREG_MASK);

	if (txagc - gain_offset < DPK_TXAGC_LOWER)
		txagc = DPK_TXAGC_LOWER;
	else if (txagc - gain_offset > DPK_TXAGC_UPPER)
		txagc = DPK_TXAGC_UPPER;
	else
		txagc = txagc - gain_offset;

	rtwb_dpk_kip_set_txagc(sc, path, txagc);

	DPRINTF(("%s: [DPK] tmp_txagc (GL=%d) = 0x%x\n", DEVNAME(sc),
	    gain_offset, txagc));
	return txagc;
}

/* _dpk_pas_read */
static int
rtwb_dpk_pas_read(struct rtwb_softc *sc, int is_check)
{
	uint32_t val1_i = 0, val1_q = 0, val2_i = 0, val2_q = 0;
	uint32_t val;
	int i;

	rtwb_phy_write32_mask(sc, R_KIP_RPT1, MASKBYTE2, 0x06);
	rtwb_phy_write32_mask(sc, R_DPK_CFG2, B_DPK_CFG2_ST, 0x0);
	rtwb_phy_write32_mask(sc, R_DPK_CFG3, MASKBYTE2, 0x08);

	if (is_check) {
		rtwb_phy_write32_mask(sc, R_DPK_CFG3, MASKBYTE3, 0x00);
		val1_i = rtwb_phy_read32_mask(sc, R_RPT_COM, MASKHWORD);
		val1_i = rtwb_dpk_abs_s12(val1_i);
		val1_q = rtwb_phy_read32_mask(sc, R_RPT_COM, MASKLWORD);
		val1_q = rtwb_dpk_abs_s12(val1_q);

		rtwb_phy_write32_mask(sc, R_DPK_CFG3, MASKBYTE3, 0x1f);
		val2_i = rtwb_phy_read32_mask(sc, R_RPT_COM, MASKHWORD);
		val2_i = rtwb_dpk_abs_s12(val2_i);
		val2_q = rtwb_phy_read32_mask(sc, R_RPT_COM, MASKLWORD);
		val2_q = rtwb_dpk_abs_s12(val2_q);

		DPRINTF(("%s: [DPK] PAS power %u / %u\n", DEVNAME(sc),
		    val1_i * val1_i + val1_q * val1_q,
		    val2_i * val2_i + val2_q * val2_q));
	} else {
		for (i = 0; i < 32; i++) {
			rtwb_phy_write32_mask(sc, R_DPK_CFG3, MASKBYTE3, i);
			val = rtwb_phy_read32_mask(sc, R_RPT_COM, MASKDWORD);
			DPRINTF(("%s: [DPK] PAS_Read[%02d]= 0x%08x\n",
			    DEVNAME(sc), i, val));
		}
	}

	return val1_i * val1_i + val1_q * val1_q >=
	    (val2_i * val2_i + val2_q * val2_q) * 8 / 5;
}

/* _dpk_agc */
static uint8_t
rtwb_dpk_agc(struct rtwb_softc *sc, int path, uint8_t kidx,
    uint8_t init_txagc, int loss_only)
{
	uint8_t step = DPK_AGC_STEP_SYNC_DGAIN;
	uint8_t tmp_txagc, tmp_rxbb = 0, tmp_gl_idx = 0;
	uint8_t goout = 0, agc_cnt = 0, limited_rxbb = 0;
	uint16_t dgain = 0;
	int8_t offset;
	int limit = 200;

	tmp_txagc = init_txagc;

	do {
		switch (step) {
		case DPK_AGC_STEP_SYNC_DGAIN:
			if (rtwb_dpk_sync(sc, path, kidx)) {
				tmp_txagc = 0xff;
				goout = 1;
				break;
			}

			dgain = rtwb_dpk_dgain_read(sc);

			if (loss_only == 1 || limited_rxbb == 1)
				step = DPK_AGC_STEP_GAIN_LOSS_IDX;
			else
				step = DPK_AGC_STEP_GAIN_ADJ;
			break;

		case DPK_AGC_STEP_GAIN_ADJ:
			tmp_rxbb = rtwb_phy_read_rf_v1(sc, path, RR_MOD,
			    RFREG_MASKRXBB);
			offset = rtwb_dpk_dgain_mapping(sc, dgain);

			if (tmp_rxbb + offset > 0x1f) {
				tmp_rxbb = 0x1f;
				limited_rxbb = 1;
			} else if (tmp_rxbb + offset < 0) {
				tmp_rxbb = 0;
				limited_rxbb = 1;
			} else {
				tmp_rxbb = tmp_rxbb + offset;
			}

			rtwb_phy_write_rf_v1(sc, path, RR_MOD, RFREG_MASKRXBB,
			    tmp_rxbb);
			DPRINTF(("%s: [DPK] Adjust RXBB (%d) = 0x%x\n",
			    DEVNAME(sc), offset, tmp_rxbb));
			if (offset || agc_cnt == 0) {
				if (sc->sc_chan.band_width <
				    RTW89_CHANNEL_WIDTH_80)
					rtwb_dpk_bypass_rxcfir(sc, path, 1);
				else
					rtwb_dpk_lbk_rxiqk(sc, path);
			}
			if (dgain > 1922 || dgain < 342)
				step = DPK_AGC_STEP_SYNC_DGAIN;
			else
				step = DPK_AGC_STEP_GAIN_LOSS_IDX;

			agc_cnt++;
			break;

		case DPK_AGC_STEP_GAIN_LOSS_IDX:
			rtwb_dpk_gainloss(sc, path, kidx);
			tmp_gl_idx = rtwb_dpk_gainloss_read(sc);

			if ((tmp_gl_idx == 0 && rtwb_dpk_pas_read(sc, 1)) ||
			    tmp_gl_idx >= 7)
				step = DPK_AGC_STEP_GL_GT_CRITERION;
			else if (tmp_gl_idx == 0)
				step = DPK_AGC_STEP_GL_LT_CRITERION;
			else
				step = DPK_AGC_STEP_SET_TX_GAIN;
			break;

		case DPK_AGC_STEP_GL_GT_CRITERION:
			if (tmp_txagc == 0x2e) {
				goout = 1;
				DPRINTF(("%s: [DPK] Txagc@lower bound\n",
				    DEVNAME(sc)));
			} else {
				tmp_txagc = rtwb_dpk_set_offset(sc, path, 0x3);
			}
			step = DPK_AGC_STEP_GAIN_LOSS_IDX;
			agc_cnt++;
			break;

		case DPK_AGC_STEP_GL_LT_CRITERION:
			if (tmp_txagc == 0x3f) {
				goout = 1;
				DPRINTF(("%s: [DPK] Txagc@upper bound\n",
				    DEVNAME(sc)));
			} else {
				/* rtw89 passes 0xfe as s8 */
				tmp_txagc = rtwb_dpk_set_offset(sc, path, -2);
			}
			step = DPK_AGC_STEP_GAIN_LOSS_IDX;
			agc_cnt++;
			break;

		case DPK_AGC_STEP_SET_TX_GAIN:
			tmp_txagc = rtwb_dpk_set_offset(sc, path, tmp_gl_idx);
			goout = 1;
			agc_cnt++;
			break;

		default:
			goout = 1;
			break;
		}
	} while (!goout && agc_cnt < 6 && limit-- > 0);

	DPRINTF(("%s: [DPK] Txagc / RXBB for DPK = 0x%x / 0x%x\n",
	    DEVNAME(sc), tmp_txagc, tmp_rxbb));

	return tmp_txagc;
}

/* _dpk_set_mdpd_para */
static void
rtwb_dpk_set_mdpd_para(struct rtwb_softc *sc, uint8_t order)
{
	switch (order) {
	case 0:
		rtwb_phy_write32_mask(sc, R_LDL_NORM, B_LDL_NORM_OP, order);
		rtwb_phy_write32_mask(sc, R_LDL_NORM, B_LDL_NORM_PN, 0x3);
		rtwb_phy_write32_mask(sc, R_MDPK_SYNC, B_MDPK_SYNC_MAN, 0x1);
		break;
	case 1:
	case 2:
		rtwb_phy_write32_mask(sc, R_LDL_NORM, B_LDL_NORM_OP, order);
		rtwb_phy_write32_clr(sc, R_LDL_NORM, B_LDL_NORM_PN);
		rtwb_phy_write32_clr(sc, R_MDPK_SYNC, B_MDPK_SYNC_MAN);
		break;
	default:
		DPRINTF(("%s: [DPK] Wrong MDPD order (0x%x)\n", DEVNAME(sc),
		    order));
		break;
	}

	DPRINTF(("%s: [DPK] Set MDPD order to 0x%x for IDL\n", DEVNAME(sc),
	    order));
}

/* _dpk_idl_mpa */
static void
rtwb_dpk_idl_mpa(struct rtwb_softc *sc, int path, uint8_t kidx)
{
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;

	if (dpk->bp[path][kidx].bw < RTW89_CHANNEL_WIDTH_80 &&
	    dpk->bp[path][kidx].band == RTW89_BAND_5G)
		rtwb_dpk_set_mdpd_para(sc, 0x2);
	else
		rtwb_dpk_set_mdpd_para(sc, 0x0);

	rtwb_dpk_one_shot(sc, path, MDPK_IDL);
}

/* _dpk_fill_result */
static void
rtwb_dpk_fill_result(struct rtwb_softc *sc, int phy, int path,
    uint8_t kidx, uint8_t gain, uint8_t txagc)
{
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;
	const uint16_t pwsf = 0x78;
	uint8_t gs = dpk->dpk_gs[phy];

	rtwb_phy_write32_mask(sc, R_COEF_SEL + (path << 8), B_COEF_SEL_MDPD,
	    kidx);

	DPRINTF(("%s: [DPK] Fill txagc/ pwsf/ gs = 0x%x/ 0x%x/ 0x%x\n",
	    DEVNAME(sc), txagc, pwsf, gs));

	dpk->bp[path][kidx].txagc_dpk = txagc;
	rtwb_phy_write32_mask(sc, R_TXAGC_RFK + (path << 8),
	    0x3F << ((gain << 3) + (kidx << 4)), txagc);

	dpk->bp[path][kidx].pwsf = pwsf;
	rtwb_phy_write32_mask(sc, R_DPD_BND + (path << 8) + (kidx << 2),
	    0x1FF << (gain << 4), pwsf);

	rtwb_phy_write32_mask(sc, R_LOAD_COEF + (path << 8),
	    B_LOAD_COEF_MDPD, 0x1);
	rtwb_phy_write32_mask(sc, R_LOAD_COEF + (path << 8),
	    B_LOAD_COEF_MDPD, 0x0);

	dpk->bp[path][kidx].gs = gs;
	if (dpk->dpk_gs[phy] == 0x7f)
		rtwb_phy_write32_mask(sc,
		    R_DPD_CH0A + (path << 8) + (kidx << 2), MASKDWORD,
		    0x007f7f7f);
	else
		rtwb_phy_write32_mask(sc,
		    R_DPD_CH0A + (path << 8) + (kidx << 2), MASKDWORD,
		    0x005b5b5b);

	rtwb_phy_write32_mask(sc, R_DPD_CH0A + (path << 8) + (kidx << 2),
	    B_DPD_ORDER_V1, rtwb_dpk_order_convert(sc));
	rtwb_phy_write32_mask(sc, R_DPD_V1 + (path << 8), MASKDWORD, 0x0);
	rtwb_phy_write32_mask(sc, R_MDPK_SYNC, B_MDPK_SYNC_SEL, 0x0);
}

/* _dpk_reload_check */
static int
rtwb_dpk_reload_check(struct rtwb_softc *sc, int path)
{
	const struct rtwb_chan *chan = &sc->sc_chan;
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;
	int is_reload = 0;
	uint8_t idx;

	for (idx = 0; idx < RTW89_DPK_BKUP_NUM; idx++) {
		if (chan->band_type != dpk->bp[path][idx].band ||
		    chan->channel != dpk->bp[path][idx].ch)
			continue;

		rtwb_phy_write32_mask(sc, R_COEF_SEL + (path << 8),
		    B_COEF_SEL_MDPD, idx);
		dpk->cur_idx[path] = idx;
		is_reload = 1;
		DPRINTF(("%s: [DPK] reload S%d[%d] success\n", DEVNAME(sc),
		    path, idx));
	}

	return is_reload;
}

/* _dpk_main: returns 1 if the calibration of the path failed. */
static int
rtwb_dpk_main(struct rtwb_softc *sc, int phy, int path, uint8_t gain)
{
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;
	uint8_t txagc = 0x38, kidx = dpk->cur_idx[path];
	int is_fail = 0;

	DPRINTF(("%s: [DPK] S%d[%d] DPK Start\n", DEVNAME(sc), path, kidx));

	rtwb_rfk_rf_direct_cntrl(sc, path, 0);
	rtwb_rfk_drf_direct_cntrl(sc, path, 0);

	rtwb_dpk_kip_pwr_clk_on(sc, path);
	rtwb_dpk_kip_set_txagc(sc, path, txagc);
	rtwb_dpk_rf_setting(sc, gain, path, kidx);
	rtwb_dpk_rx_dck(sc, path);

	rtwb_dpk_kip_preset(sc, path, kidx);
	rtwb_dpk_kip_set_rxagc(sc, path);
	rtwb_dpk_table_select(sc, path, kidx, gain);

	txagc = rtwb_dpk_agc(sc, path, kidx, txagc, 0);
	DPRINTF(("%s: [DPK] Adjust txagc = 0x%x\n", DEVNAME(sc), txagc));

	if (txagc == 0xff) {
		is_fail = 1;
	} else {
		rtwb_dpk_get_thermal(sc, kidx, path);

		rtwb_dpk_idl_mpa(sc, path, kidx);

		rtwb_phy_write_rf_v1(sc, path, RR_MOD, RR_MOD_MASK,
		    RR_MOD_V_RX);

		rtwb_dpk_fill_result(sc, phy, path, kidx, gain, txagc);
	}

	dpk->bp[path][kidx].path_ok = !is_fail;

	DPRINTF(("%s: [DPK] S%d[%d] DPK %s\n", DEVNAME(sc), path, kidx,
	    is_fail ? "Check" : "Success"));

	return is_fail;
}

/* _dpk_cal_select */
static void
rtwb_dpk_cal_select(struct rtwb_softc *sc, int phy, uint8_t kpath)
{
	static const uint32_t kip_reg[] = { 0x813c, 0x8124, 0x8120 };
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;
	uint32_t kip_bkup[RTW8852B_DPK_RF_PATH][RTW8852B_DPK_KIP_REG_NUM];
	uint32_t backup_rf_val[RTW8852B_DPK_RF_PATH][BACKUP_RF_REGS_NR];
	uint32_t backup_bb_val[BACKUP_BB_REGS_NR];
	int is_fail, reloaded[RTW8852B_DPK_RF_PATH];
	int path;

	memset(kip_bkup, 0, sizeof(kip_bkup));

	if (dpk->is_dpk_reload_en) {
		for (path = 0; path < RTW8852B_DPK_RF_PATH; path++) {
			reloaded[path] = rtwb_dpk_reload_check(sc, path);
			if (!reloaded[path] && dpk->bp[path][0].ch)
				dpk->cur_idx[path] = !dpk->cur_idx[path];
			else
				rtwb_dpk_onoff(sc, path, 0);
		}
	} else {
		for (path = 0; path < RTW8852B_DPK_RF_PATH; path++)
			dpk->cur_idx[path] = 0;
	}

	rtwb_rfk_backup_bb_reg(sc, backup_bb_val);

	for (path = 0; path < RTW8852B_DPK_RF_PATH; path++) {
		rtwb_dpk_bkup_kip(sc, kip_reg, kip_bkup, path);
		rtwb_rfk_backup_rf_reg(sc, backup_rf_val[path], path);
		rtwb_dpk_information(sc, path);
		if (sc->sc_rfk.is_tssi_mode[path])
			rtwb_dpk_tssi_pause(sc, path, 1);
	}

	rtwb_dpk_bb_afe_setting(sc, kpath);

	for (path = 0; path < RTW8852B_DPK_RF_PATH; path++) {
		is_fail = rtwb_dpk_main(sc, phy, path, 1);
		rtwb_dpk_onoff(sc, path, is_fail);
	}

	rtwb_dpk_bb_afe_restore(sc, kpath);
	rtwb_rfk_restore_bb_reg(sc, backup_bb_val);

	for (path = 0; path < RTW8852B_DPK_RF_PATH; path++) {
		rtwb_dpk_kip_restore(sc, path);
		rtwb_dpk_reload_kip(sc, kip_reg, kip_bkup, path);
		rtwb_rfk_restore_rf_reg(sc, backup_rf_val[path], path);
		if (sc->sc_rfk.is_tssi_mode[path])
			rtwb_dpk_tssi_pause(sc, path, 0);
	}
}

/*
 * _dpk. rtw89's _dpk_bypass_check skips the calibration when the efuse
 * reports an external PA (rtwdev->fem), but only the 8852A sets those
 * flags; on the 8852B the check is always false and is not ported.
 */
static void
rtwb_dpk_run(struct rtwb_softc *sc, int phy)
{
	DPRINTF(("%s: [DPK] DPK Start (Ver: 0x%x, Cv: %d, RF_para: %d)\n",
	    DEVNAME(sc), RTW8852B_DPK_VER, sc->sc_cv,
	    RTW8852B_RF_REL_VERSION));

	rtwb_dpk_cal_select(sc, phy, RF_AB);
}

/* rtw8852b_dpk (RTW89_PHY_0, RTW89_CHANCTX_0) */
void
rtwb_rfk_dpk(struct rtwb_softc *sc)
{
	uint8_t phy_map = rtwb_coex_phymap(sc, RTW89_PHY_0, 0);
	uint32_t tx_en;

	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_DPK, BTC_WRFK_START);
	rtwb_mac_stop_sch_tx(sc, &tx_en);
	rtwb_rfk_wait_rx_mode(sc, rtwb_rfk_kpath(sc));

	sc->sc_rfk.dpk.is_dpk_enable = 1;
	sc->sc_rfk.dpk.is_dpk_reload_en = 0;
	rtwb_dpk_run(sc, RTW89_PHY_0);

	rtwb_mac_resume_sch_tx(sc, tx_en);
	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_DPK, BTC_WRFK_STOP);
}

/*
 * _dpk_track (rtw8852b_dpk_track, from the track task): follow the
 * thermal drift since the calibration by rescaling each path's DPD power
 * scaling factor, as rtw89 does every RTW89_TRACK_WORK_PERIOD. The
 * arithmetic keeps rtw89's types (s8 deltas and offsets, u16 factors).
 */
void
rtwb_rfk_dpk_track(struct rtwb_softc *sc)
{
	struct rtwb_dpk_info *dpk = &sc->sc_rfk.dpk;
	struct rtwb_dpk_bkup_para *bp;
	int8_t txagc_bb, txagc_bb_tp, ini_diff = 0, txagc_ofst;
	int8_t delta_ther[RTWB_RF_PATH_NUM] = { 0 };
	uint8_t txagc_rf, cur_ther, kidx;
	uint16_t pwsf[2];
	uint32_t tmp;
	int path;

	for (path = 0; path < RTWB_RF_PATH_NUM; path++) {
		kidx = dpk->cur_idx[path];
		bp = &dpk->bp[path][kidx];

		/* ewma_thermal_read */
		cur_ther = sc->sc_phystat.avg_thermal[path] >> 4;

		if (bp->ch && cur_ther)
			delta_ther[path] = bp->ther_dpk - cur_ther;

		if (bp->band == RTW89_BAND_2G)
			delta_ther[path] = delta_ther[path] * 3 / 2;
		else
			delta_ther[path] = delta_ther[path] * 5 / 2;

		txagc_rf = rtwb_phy_read32_mask(sc, R_TXAGC_BB + (path << 13),
		    0x0000003f);

		if (sc->sc_rfk.is_tssi_mode[path]) {
			txagc_bb = rtwb_phy_read32_mask(sc,
			    R_TXAGC_BB + (path << 13), MASKBYTE2);
			txagc_bb_tp = rtwb_phy_read32_mask(sc,
			    R_TXAGC_TP + (path << 13), B_TXAGC_TP);
			txagc_ofst = rtwb_phy_read32_mask(sc,
			    R_TXAGC_BB + (path << 13), MASKBYTE3);

			/* HW TX AGC offset mode */
			tmp = rtwb_phy_read32_mask(sc, R_DPD_COM + (path << 8),
			    B_DPD_COM_OF);
			if (tmp == 0x1)
				txagc_ofst = 0;

			if (txagc_rf && cur_ther)
				ini_diff = txagc_ofst + delta_ther[path];

			tmp = rtwb_phy_read32_mask(sc,
			    R_P0_TXDPD + (path << 13), B_P0_TXDPD);
			if (tmp == 0x0) {
				pwsf[0] = bp->pwsf + txagc_bb_tp - txagc_bb +
				    ini_diff;
				pwsf[1] = bp->pwsf + txagc_bb_tp - txagc_bb +
				    ini_diff;
			} else {
				pwsf[0] = bp->pwsf + ini_diff;
				pwsf[1] = bp->pwsf + ini_diff;
			}
		} else {
			pwsf[0] = (bp->pwsf + delta_ther[path]) & 0x1ff;
			pwsf[1] = (bp->pwsf + delta_ther[path]) & 0x1ff;
		}

		tmp = rtwb_phy_read32_mask(sc, R_DPK_TRK, B_DPK_TRK_DIS);
		if (!tmp && txagc_rf) {
			rtwb_phy_write32_mask(sc,
			    R_DPD_BND + (path << 8) + (kidx << 2),
			    B_DPD_BND_0, pwsf[0]);
			rtwb_phy_write32_mask(sc,
			    R_DPD_BND + (path << 8) + (kidx << 2),
			    B_DPD_BND_1, pwsf[1]);
		}
	}
}
