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
 * Wi-Fi/Bluetooth coexistence (rtw89 coex.c, the MAC coex registers of
 * mac.c and the 8852B hooks of rtw8852b.c and rtw8852b_common.c).
 *
 * The coex mechanism runs on the Wi-Fi firmware; the driver tells it about
 * the Wi-Fi side (H2C), sets the antenna grant lines and the PTA tables, and
 * picks a policy in _run_coex() whenever either side changes state.
 *
 * What is ported is what runs between interface start and the first
 * association: the init notification and the RF calibration notifications.
 * At that point no BT report (C2H) has been processed, so the BT side is
 * seen as off (_update_bt_scbd() reads an empty scoreboard), and Wi-Fi has
 * no link. Actions for other states are not ported yet and say so.
 *
 * H2C formats depend on the firmware's coex version. They are those of
 * the rtw89 btc_ver entry for firmware 0.29.29.0 up to (not including)
 * 0.29.122.0: fcxinit 0, fcxctrl 1, fwlrole 2, fcxslots 1, fcxtdma 3,
 * fcxmreg 2, fcxbtcrpt 105, frptmap 3, drvinfo_ver 0, fcxtrx 0, fcxosi 0,
 * max_role_num 6. The 8852B's coex para_ver is 0: no H2C macro, no dual BT,
 * no WLAN_ACT mux.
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

/* The btc_ver entry whose formats this file implements (see above). */
#define RTWB_BTC_FW_MIN		RTW89_FW_VER_CODE(0, 29, 29, 0)
#define RTWB_BTC_FW_NEXT	RTW89_FW_VER_CODE(0, 29, 122, 0)
#define RTWB_BTC_FCXSLOTS	1
#define RTWB_BTC_FCXTDMA	3
#define RTWB_BTC_FCXMREG	2
#define RTWB_BTC_RPT_FVER	5	/* fcxbtcrpt 105 */
#define RTWB_BTC_MAX_ROLE_NUM	6

/* rtw8852b_chip_info */
#define RTWB_BTC_AFH_GUARD_CH	6

/* fw.c H2C_LEN_CXDRV*, with sizeof(struct rtw89_h2c_cxhdr) = 2 */
#define RTWB_CXDRVHDR_LEN	2
#define RTWB_CXDRVINFO_CTRL_LEN	(4 + RTWB_CXDRVHDR_LEN)
#define RTWB_CXDRVINFO_ROLE_DBCC_LEN 12
#define RTWB_CXDRVINFO_ROLE_SIZE_V2(max_role_num) \
	(4 + 8 * (max_role_num) + RTWB_CXDRVINFO_ROLE_DBCC_LEN + \
	 RTWB_CXDRVHDR_LEN)
#define RTWB_CXDRVINFO_PORT_DATA_OFFSET	4

/* t_def: TDMA parameters by type (only CXTD_OFF is used so far). */
static const struct rtwb_btc_fbtc_tdma rtwb_btc_tdma_off = {
	CXTDMA_OFF, CXFLC_OFF, CXTPS_OFF, 0, 0, 0, 0, 0
};

/* s_def: default slot table. */
static const struct rtwb_btc_fbtc_slot rtwb_btc_s_def[CXST_MAX] = {
	[CXST_OFF]	= { 100, 0x55555555, SLOT_MIX },
	[CXST_B2W]	= { 5,   0xea5a5a5a, SLOT_ISO },
	[CXST_W1]	= { 70,  0xea5a5a5a, SLOT_ISO },
	[CXST_W2]	= { 15,  0xea5a5a5a, SLOT_ISO },
	[CXST_W2B]	= { 15,  0xea5a5a5a, SLOT_ISO },
	[CXST_B1]	= { 250, 0xe5555555, SLOT_MIX },
	[CXST_B2]	= { 7,   0xea5a5a5a, SLOT_MIX },
	[CXST_B3]	= { 5,   0xe5555555, SLOT_MIX },
	[CXST_B4]	= { 50,  0xe5555555, SLOT_MIX },
	[CXST_LK]	= { 20,  0xea5a5a5a, SLOT_ISO },
	[CXST_BLK]	= { 500, 0x55555555, SLOT_MIX },
	[CXST_E2G]	= { 5,   0xea5a5a5a, SLOT_MIX },
	[CXST_E5G]	= { 5,   0xffffffff, SLOT_ISO },
	[CXST_EBT]	= { 5,   0xe5555555, SLOT_MIX },
	[CXST_ENULL]	= { 5,   0x55555555, SLOT_MIX },
	[CXST_WLK]	= { 250, 0xea5a5a5a, SLOT_MIX },
	[CXST_W1FDD]	= { 50,  0xffffffff, SLOT_ISO },
	[CXST_B1FDD]	= { 50,  0xffffdfff, SLOT_ISO },
};

/* cxtbl: PTA coex tables. */
static const uint32_t rtwb_btc_cxtbl[] = {
	0xffffffff, 0xaaaaaaaa, 0xe5555555, 0xee555555, 0xd5555555,
	0x5a5a5a5a, 0xfa5a5a5a, 0xda5a5a5a, 0xea5a5a5a, 0x6a5a5aaa,
	0x6a5a6a5a, 0x6a5a6aaa, 0x6afa5afa, 0xaaaa5aaa, 0xaaffffaa,
	0xaa5555aa, 0xfafafafa, 0xffffddff, 0xdaffdaff, 0xfafadafa,
	0xea6a6a6a, 0xea55556a, 0xaafafafa, 0xfafaaafa, 0xfafffaff,
	0xea6a5a5a, 0xfaff5aff, 0xffffdfff, 0xe6555555,
};

/* rtw89_btc_8852b_mon_reg: registers the firmware reports back. */
static const struct {
	uint16_t	type;
	uint16_t	bytes;
	uint32_t	offset;
} rtwb_btc_mon_reg[] = {
	{ REG_MAC, 4, 0xda24 },
	{ REG_MAC, 4, 0xda28 },
	{ REG_MAC, 4, 0xda2c },
	{ REG_MAC, 4, 0xda30 },
	{ REG_MAC, 4, 0xda4c },
	{ REG_MAC, 4, 0xda10 },
	{ REG_MAC, 4, 0xda20 },
	{ REG_MAC, 4, 0xda34 },
	{ REG_MAC, 4, 0xcef4 },
	{ REG_MAC, 4, 0x8424 },
	{ REG_MAC, 4, 0xd200 },
	{ REG_MAC, 4, 0xd220 },
	{ REG_BB, 4, 0x980 },
	{ REG_BB, 4, 0x4738 },
	{ REG_BB, 4, 0x4688 },
	{ REG_BB, 4, 0x4694 },
};

/* rtw8852bx_btc_preagc_{en,dis}_defs */
static const struct {
	uint32_t	addr;
	uint32_t	mask;
	uint32_t	data;
} rtwb_btc_preagc_en_defs[] = {
	{ 0x46D0, GENMASK(1, 0), 0x3 },
	{ 0x4790, GENMASK(1, 0), 0x3 },
	{ 0x4AD4, GENMASK(31, 0), 0xf },
	{ 0x4AE0, GENMASK(31, 0), 0xf },
	{ 0x4688, GENMASK(31, 24), 0x80 },
	{ 0x476C, GENMASK(31, 24), 0x80 },
	{ 0x4694, GENMASK(7, 0), 0x80 },
	{ 0x4694, GENMASK(15, 8), 0x80 },
	{ 0x4778, GENMASK(7, 0), 0x80 },
	{ 0x4778, GENMASK(15, 8), 0x80 },
	{ 0x4AE4, GENMASK(23, 0), 0x780D1E },
	{ 0x4AEC, GENMASK(23, 0), 0x780D1E },
	{ 0x469C, GENMASK(31, 26), 0x34 },
	{ 0x49F0, GENMASK(31, 26), 0x34 },
}, rtwb_btc_preagc_dis_defs[] = {
	{ 0x46D0, GENMASK(1, 0), 0x0 },
	{ 0x4790, GENMASK(1, 0), 0x0 },
	{ 0x4AD4, GENMASK(31, 0), 0x60 },
	{ 0x4AE0, GENMASK(31, 0), 0x60 },
	{ 0x4688, GENMASK(31, 24), 0x1a },
	{ 0x476C, GENMASK(31, 24), 0x1a },
	{ 0x4694, GENMASK(7, 0), 0x2a },
	{ 0x4694, GENMASK(15, 8), 0x2a },
	{ 0x4778, GENMASK(7, 0), 0x2a },
	{ 0x4778, GENMASK(15, 8), 0x2a },
	{ 0x4AE4, GENMASK(23, 0), 0x79E99E },
	{ 0x4AEC, GENMASK(23, 0), 0x79E99E },
	{ 0x469C, GENMASK(31, 26), 0x26 },
	{ 0x49F0, GENMASK(31, 26), 0x26 },
};

/*
 * MAC coex registers (rtw89 mac.c).
 */

/* rtw89_mac_write_lte: rtw89 writes even if the interface stays busy. */
static int
rtwb_mac_write_lte(struct rtwb_softc *sc, uint32_t offset, uint32_t val)
{
	int error;

	/*
	 * read_poll_timeout(rtw89_read8, R_AX_LTE_CTRL + 3, BIT(5)); a CMAC
	 * read8 is the 32-bit read done here.
	 */
	error = rtwb_poll32(sc, R_AX_LTE_CTRL, BIT(29), BIT(29), 50, 50000,
	    NULL);
	if (error)
		printf("%s: lte not ready (W)\n", DEVNAME(sc));

	rtwb_write32(sc, R_AX_LTE_WDATA, val);
	rtwb_write32(sc, R_AX_LTE_CTRL, 0xC00F0000 | offset);
	return error;
}

/* rtw89_mac_read_lte */
static int
rtwb_mac_read_lte(struct rtwb_softc *sc, uint32_t offset, uint32_t *val)
{
	int error;

	error = rtwb_poll32(sc, R_AX_LTE_CTRL, BIT(29), BIT(29), 50, 50000,
	    NULL);
	if (error)
		printf("%s: lte not ready (R)\n", DEVNAME(sc));

	rtwb_write32(sc, R_AX_LTE_CTRL, 0x800F0000 | offset);
	*val = rtwb_read32(sc, R_AX_LTE_RDATA);
	return error;
}

/*
 * rtw89_mac_coex_init with the 8852B parameters: RTK PTA mode, inner
 * direction.
 */
static int
rtwb_mac_coex_init(struct rtwb_softc *sc)
{
	uint32_t val32;
	uint16_t val16;
	uint8_t val;
	int error;

	rtwb_write8_set(sc, R_AX_GPIO_MUXCFG, B_AX_ENBT);
	rtwb_write8_set(sc, R_AX_BTC_FUNC_EN, B_AX_PTA_WL_TX_EN);
	rtwb_write8_set(sc, R_AX_BT_COEX_CFG_2 + 1, B_AX_GNT_BT_POLARITY >> 8);
	rtwb_write8_set(sc, R_AX_CSR_MODE, B_AX_STATIS_BT_EN | B_AX_WL_ACT_MSK);
	rtwb_write8_set(sc, R_AX_CSR_MODE + 2, B_AX_BT_CNT_RST >> 16);
	rtwb_write8_clr(sc, R_AX_TRXPTCL_RESP_0 + 3, B_AX_RSP_CHK_BTCCA >> 24);

	val16 = rtwb_read16(sc, R_AX_CCA_CFG_0);
	val16 = (val16 | B_AX_BTCCA_EN) & ~B_AX_BTCCA_BRK_TXOP_EN;
	rtwb_write16(sc, R_AX_CCA_CFG_0, val16);

	if ((error = rtwb_mac_read_lte(sc, R_AX_LTE_SW_CFG_2, &val32)) != 0) {
		printf("%s: read R_AX_LTE_SW_CFG_2 failed\n", DEVNAME(sc));
		return error;
	}
	val32 = val32 & B_AX_WL_RX_CTRL;
	if ((error = rtwb_mac_write_lte(sc, R_AX_LTE_SW_CFG_2, val32)) != 0) {
		printf("%s: write R_AX_LTE_SW_CFG_2 failed\n", DEVNAME(sc));
		return error;
	}

	/* RTW89_MAC_AX_COEX_RTK_MODE */
	val = rtwb_read8(sc, R_AX_GPIO_MUXCFG);
	val &= ~B_AX_BTMODE_MASK;
	val |= FIELD_PREP(B_AX_BTMODE_MASK, MAC_AX_BT_MODE_0_3);
	rtwb_write8(sc, R_AX_GPIO_MUXCFG, val);

	val = rtwb_read8(sc, R_AX_TDMA_MODE);
	rtwb_write8(sc, R_AX_TDMA_MODE, val | B_AX_RTK_BT_ENABLE);

	val = rtwb_read8(sc, R_AX_BT_COEX_CFG_5);
	val &= ~B_AX_BT_RPT_SAMPLE_RATE_MASK;
	val |= FIELD_PREP(B_AX_BT_RPT_SAMPLE_RATE_MASK, MAC_AX_RTK_RATE);
	rtwb_write8(sc, R_AX_BT_COEX_CFG_5, val);

	/* RTW89_MAC_AX_COEX_INNER */
	val = rtwb_read8(sc, R_AX_GPIO_MUXCFG + 1);
	val = (val & ~BIT(2)) | BIT(1);
	rtwb_write8(sc, R_AX_GPIO_MUXCFG + 1, val);

	return 0;
}

/* rtw89_mac_cfg_gnt (struct rtw89_mac_ax_coex_gnt, band[] part) */
static int
rtwb_mac_cfg_gnt(struct rtwb_softc *sc, const struct rtwb_btc_gnt *gnt)
{
	uint32_t val = 0;
	int error;

	if (gnt[0].gnt_bt)
		val |= B_AX_GNT_BT_RFC_S0_SW_VAL | B_AX_GNT_BT_BB_S0_SW_VAL;
	if (gnt[0].gnt_bt_sw_en)
		val |= B_AX_GNT_BT_RFC_S0_SW_CTRL | B_AX_GNT_BT_BB_S0_SW_CTRL;
	if (gnt[0].gnt_wl)
		val |= B_AX_GNT_WL_RFC_S0_SW_VAL | B_AX_GNT_WL_BB_S0_SW_VAL;
	if (gnt[0].gnt_wl_sw_en)
		val |= B_AX_GNT_WL_RFC_S0_SW_CTRL | B_AX_GNT_WL_BB_S0_SW_CTRL;
	if (gnt[1].gnt_bt)
		val |= B_AX_GNT_BT_RFC_S1_SW_VAL | B_AX_GNT_BT_BB_S1_SW_VAL;
	if (gnt[1].gnt_bt_sw_en)
		val |= B_AX_GNT_BT_RFC_S1_SW_CTRL | B_AX_GNT_BT_BB_S1_SW_CTRL;
	if (gnt[1].gnt_wl)
		val |= B_AX_GNT_WL_RFC_S1_SW_VAL | B_AX_GNT_WL_BB_S1_SW_VAL;
	if (gnt[1].gnt_wl_sw_en)
		val |= B_AX_GNT_WL_RFC_S1_SW_CTRL | B_AX_GNT_WL_BB_S1_SW_CTRL;

	if ((error = rtwb_mac_write_lte(sc, R_AX_LTE_SW_CFG_1, val)) != 0) {
		printf("%s: write LTE failed\n", DEVNAME(sc));
		return error;
	}
	return 0;
}

/* rtw89_mac_cfg_plt_ax (band 0) */
static int
rtwb_mac_cfg_plt(struct rtwb_softc *sc, uint8_t tx, uint8_t rx)
{
	uint16_t val;
	int error;

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		return error;

	val = (tx & RTW89_MAC_AX_PLT_LTE_RX ? B_AX_TX_PLT_GNT_LTE_RX : 0) |
	    (tx & RTW89_MAC_AX_PLT_GNT_BT_TX ? B_AX_TX_PLT_GNT_BT_TX : 0) |
	    (tx & RTW89_MAC_AX_PLT_GNT_BT_RX ? B_AX_TX_PLT_GNT_BT_RX : 0) |
	    (tx & RTW89_MAC_AX_PLT_GNT_WL ? B_AX_TX_PLT_GNT_WL : 0) |
	    (rx & RTW89_MAC_AX_PLT_LTE_RX ? B_AX_RX_PLT_GNT_LTE_RX : 0) |
	    (rx & RTW89_MAC_AX_PLT_GNT_BT_TX ? B_AX_RX_PLT_GNT_BT_TX : 0) |
	    (rx & RTW89_MAC_AX_PLT_GNT_BT_RX ? B_AX_RX_PLT_GNT_BT_RX : 0) |
	    (rx & RTW89_MAC_AX_PLT_GNT_WL ? B_AX_RX_PLT_GNT_WL : 0) |
	    B_AX_PLT_EN;
	rtwb_write16(sc, R_AX_BT_PLT, val);
	return 0;
}

/* rtw89_mac_cfg_sb: hand the Wi-Fi scoreboard bits to the BT side. */
static void
rtwb_mac_cfg_sb(struct rtwb_softc *sc, uint32_t val)
{
	uint32_t fw_sb;

	fw_sb = rtwb_read32(sc, R_AX_SCOREBOARD);
	fw_sb = FIELD_GET(B_MAC_AX_SB_FW_MASK, fw_sb);
	fw_sb = fw_sb & ~B_MAC_AX_BTGS1_NOTIFY;
	if (!(sc->sc_flags & RTWB_F_POWERON))
		fw_sb = fw_sb | MAC_AX_NOTIFY_PWR_MAJOR;
	else
		fw_sb = fw_sb | MAC_AX_NOTIFY_TP_MAJOR;
	val = FIELD_GET(B_MAC_AX_SB_DRV_MASK, val);
	val = B_AX_TOGGLE |
	    FIELD_PREP(B_MAC_AX_SB_DRV_MASK, val) |
	    FIELD_PREP(B_MAC_AX_SB_FW_MASK, fw_sb);
	rtwb_write32(sc, R_AX_SCOREBOARD, val);
	delay(1000);	/* avoid BT FW loss information */
}

/* rtw89_mac_cfg_ctrl_path */
static void
rtwb_mac_cfg_ctrl_path(struct rtwb_softc *sc, int wl)
{
	uint8_t val = rtwb_read8(sc, R_AX_SYS_SDIO_CTRL + 3);

	val = wl ? val | BIT(2) : val & ~BIT(2);
	rtwb_write8(sc, R_AX_SYS_SDIO_CTRL + 3, val);
}

/* rtw89_mac_get_ctrl_path */
static int
rtwb_mac_get_ctrl_path(struct rtwb_softc *sc)
{
	uint8_t val;

	val = rtwb_read8(sc, R_AX_SYS_SDIO_CTRL + 3);
	return (val & (B_AX_LTE_MUX_CTRL_PATH >> 24)) != 0;
}

/*
 * 8852B coex hooks (rtw8852b.c, rtw8852b_common.c).
 */

/* rtw8852b_btc_set_rfe */
static void
rtwb_coex_set_rfe(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_module *md = &btc->mdinfo;

	md->rfe_type = sc->sc_efuse.rfe_type;
	md->kt_ver = sc->sc_cv;
	md->bt_solo = 0;
	md->bt0_sw_type = BTC_SWITCH_INTERNAL;

	if (md->rfe_type > 0)
		md->ant.num = (md->rfe_type % 2 ? 2 : 3);
	else
		md->ant.num = 2;

	md->ant.diversity = 0;
	md->ant.isolation = 10;

	if (md->ant.num == 3) {
		md->ant.type = BTC_ANT_DEDICATED;
		md->bt0_pos = BTC_BT_ALONE;
	} else {
		md->ant.type = BTC_ANT_SHARED;
		md->bt0_pos = BTC_BT_BTG;
	}
	btc->btg_pos = md->ant.btg_pos;
	btc->ant_type = md->ant.type;
}

/* rtw8852bx_set_trx_mask */
static void
rtwb_coex_set_trx_mask(struct rtwb_softc *sc, int path, uint8_t group,
    uint32_t val)
{
	rtwb_phy_write_rf_v1(sc, path, RR_LUTWE, RFREG_MASK, 0x20000);
	rtwb_phy_write_rf_v1(sc, path, RR_LUTWA, RFREG_MASK, group);
	rtwb_phy_write_rf_v1(sc, path, RR_LUTWD0, RFREG_MASK, val);
	rtwb_phy_write_rf_v1(sc, path, RR_LUTWE, RFREG_MASK, 0x0);
}

/* __rtw8852bx_btc_set_wl_pri */
static void
rtwb_coex_set_wl_pri(struct rtwb_softc *sc, uint8_t map, int state)
{
	uint32_t bitmap, reg;

	switch (map) {
	case BTC_PRI_MASK_TX_RESP:
		reg = R_BTC_BT_COEX_MSK_TABLE;
		bitmap = B_BTC_PRI_MASK_TX_RESP_V1;
		break;
	case BTC_PRI_MASK_BEACON:
		reg = R_AX_WL_PRI_MSK;
		bitmap = B_AX_PTA_WL_PRI_MASK_BCNQ;
		break;
	case BTC_PRI_MASK_RX_CCK:
		reg = R_BTC_BT_COEX_MSK_TABLE;
		bitmap = B_BTC_PRI_MASK_RXCCK_V1;
		break;
	default:
		return;
	}

	if (state)
		rtwb_write32_set(sc, reg, bitmap);
	else
		rtwb_write32_clr(sc, reg, bitmap);
}

/* __rtw8852bx_btc_init_cfg */
static void
rtwb_coex_init_cfg(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	/* PTA init; rtw89 ignores the result. */
	rtwb_mac_coex_init(sc);

	/* set WL Tx response = Hi-Pri */
	rtwb_coex_set_wl_pri(sc, BTC_PRI_MASK_TX_RESP, 1);
	rtwb_coex_set_wl_pri(sc, BTC_PRI_MASK_BEACON, 1);

	/* set rf gnt debug off */
	rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_WLSEL, RFREG_MASK, 0x0);
	rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_WLSEL, RFREG_MASK, 0x0);

	/* set WL Tx thru in TRX mask table if GNT_WL = 0 && BT_S1 = ss group */
	if (btc->ant_type == BTC_ANT_SHARED) {
		rtwb_coex_set_trx_mask(sc, RF_PATH_A, BTC_BT_SS_GROUP, 0x5ff);
		rtwb_coex_set_trx_mask(sc, RF_PATH_B, BTC_BT_SS_GROUP, 0x5ff);
		/* set path-A(S0) Tx/Rx no-mask if GNT_WL=0 && BT_S1=tx group */
		rtwb_coex_set_trx_mask(sc, RF_PATH_A, BTC_BT_TX_GROUP, 0x5ff);
		rtwb_coex_set_trx_mask(sc, RF_PATH_B, BTC_BT_TX_GROUP, 0x55f);
	} else {
		/* set WL Tx stb if GNT_WL = 0 && BT_S1 = ss group for 3-ant */
		rtwb_coex_set_trx_mask(sc, RF_PATH_A, BTC_BT_SS_GROUP, 0x5df);
		rtwb_coex_set_trx_mask(sc, RF_PATH_B, BTC_BT_SS_GROUP, 0x5df);
		rtwb_coex_set_trx_mask(sc, RF_PATH_A, BTC_BT_TX_GROUP, 0x5ff);
		rtwb_coex_set_trx_mask(sc, RF_PATH_B, BTC_BT_TX_GROUP, 0x5ff);
	}

	/* set PTA break table */
	rtwb_write32(sc, R_BTC_BREAK_TABLE, BTC_BREAK_PARAM);

	/* enable BT counter 0xda40[16,2] = 2b'11 */
	rtwb_write32_set(sc, R_AX_CSR_MODE,
	    B_AX_BT_CNT_RST | B_AX_STATIS_BT_EN);
}

/* __rtw8852bx_ctrl_nbtg_bt_tx: rtw89_phy_write_reg3_tbl of the preagc set */
static void
rtwb_coex_ctrl_nbtg_bt_tx(struct rtwb_softc *sc, int en)
{
	size_t i;

	if (en) {
		for (i = 0; i < nitems(rtwb_btc_preagc_en_defs); i++)
			rtwb_phy_write32_mask(sc,
			    rtwb_btc_preagc_en_defs[i].addr,
			    rtwb_btc_preagc_en_defs[i].mask,
			    rtwb_btc_preagc_en_defs[i].data);
	} else {
		for (i = 0; i < nitems(rtwb_btc_preagc_dis_defs); i++)
			rtwb_phy_write32_mask(sc,
			    rtwb_btc_preagc_dis_defs[i].addr,
			    rtwb_btc_preagc_dis_defs[i].mask,
			    rtwb_btc_preagc_dis_defs[i].data);
	}
}

/*
 * Firmware commands (coex.c _send_fw_cmd, fw.c rtw89_fw_h2c_cx*).
 */

/* _send_fw_cmd without H2C macro support (io_oflld_type NO_SUPPORT). */
static int
rtwb_coex_send_fw_cmd(struct rtwb_softc *sc, uint8_t func, const void *buf,
    size_t len)
{
	struct rtwb_btc_wl_info *wl = &sc->sc_btc.wl;

	if (len > BTC_H2C_MAXLEN || len == 0)
		return EINVAL;
	if (!wl->init_ok)
		return EINVAL;
	if ((wl->rf_off_pre == BTC_LPS_RF_OFF &&
	    wl->rf_off == BTC_LPS_RF_OFF) ||
	    (wl->lps_pre == BTC_LPS_RF_OFF && wl->lps == BTC_LPS_RF_OFF))
		return EINVAL;

	/*
	 * rtw89_fw_h2c_raw_with_hdr(BTFC_SET, ..., rack false, dack true).
	 * rtw89 counts a failed send but reports success to the caller.
	 */
	rtwb_fw_h2c_send(sc, H2C_CAT_OUTSRC, BTFC_SET, func, 0, 1, buf, len);
	return 0;
}

/* rtw89_fw_h2c_cxdrv_init (fcxinit 0) */
static int
rtwb_coex_h2c_cxdrv_init(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	const struct rtwb_btc_module *md = &btc->mdinfo;
	uint8_t h2c[14];			/* struct rtw89_h2c_cxinit */

	memset(h2c, 0, sizeof(h2c));
	h2c[0] = CXDRVINFO_INIT;		/* hdr.type */
	h2c[1] = sizeof(h2c) - RTWB_CXDRVHDR_LEN;
	h2c[2] = md->ant.type;
	h2c[3] = md->ant.num;
	h2c[4] = md->ant.isolation;
	h2c[5] = FIELD_PREP(RTW89_H2C_CXINIT_ANT_INFO_POS, md->ant.single_pos) |
	    FIELD_PREP(RTW89_H2C_CXINIT_ANT_INFO_DIVERSITY, md->ant.diversity) |
	    FIELD_PREP(RTW89_H2C_CXINIT_ANT_INFO_BTG_POS, md->ant.btg_pos) |
	    FIELD_PREP(RTW89_H2C_CXINIT_ANT_INFO_STREAM_CNT,
	    md->ant.stream_cnt);
	h2c[6] = md->rfe_type;
	h2c[7] = md->kt_ver;
	h2c[8] = FIELD_PREP(RTW89_H2C_CXINIT_MOD_INFO_BT_SOLO, md->bt_solo) |
	    FIELD_PREP(RTW89_H2C_CXINIT_MOD_INFO_BT_POS, md->bt0_pos) |
	    FIELD_PREP(RTW89_H2C_CXINIT_MOD_INFO_SW_TYPE, md->bt0_sw_type) |
	    FIELD_PREP(RTW89_H2C_CXINIT_MOD_INFO_WA_TYPE, md->wa_type);
	h2c[9] = md->kt_ver_adie;
	h2c[10] = RTWB_BTC_AFH_GUARD_CH;	/* init_info.wl_guard_ch */
	/* dbcc_en and cx_other (bt_ext.func_type) are 0 on this chip. */
	h2c[11] = FIELD_PREP(RTW89_H2C_CXINIT_INFO_WL_ONLY, btc->dm.wl_only) |
	    FIELD_PREP(RTW89_H2C_CXINIT_INFO_WL_INITOK, btc->wl.init_ok) |
	    FIELD_PREP(RTW89_H2C_CXINIT_INFO_BT_ONLY, btc->dm.bt_only);

	return rtwb_fw_h2c_send(sc, H2C_CAT_OUTSRC, BTFC_SET, SET_DRV_INFO,
	    0, 0, h2c, sizeof(h2c));
}

/* rtw89_fw_h2c_cxdrv_ctrl (fcxctrl 1: no trace step) */
static int
rtwb_coex_h2c_cxdrv_ctrl(struct rtwb_softc *sc)
{
	const struct rtwb_btc_ctrl *ctrl = &sc->sc_btc.ctrl;
	uint8_t cmd[RTWB_CXDRVINFO_CTRL_LEN];
	uint32_t v;

	cmd[0] = CXDRVINFO_CTRL;
	cmd[1] = RTWB_CXDRVINFO_CTRL_LEN - RTWB_CXDRVHDR_LEN;
	v = (ctrl->manual ? BIT(0) : 0) |
	    (ctrl->igno_bt ? BIT(1) : 0) |
	    (ctrl->always_freerun ? BIT(2) : 0);
	htolem32((uint32_t *)&cmd[2], v);

	return rtwb_fw_h2c_send(sc, H2C_CAT_OUTSRC, BTFC_SET, SET_DRV_INFO,
	    0, 0, cmd, sizeof(cmd));
}

/*
 * rtw89_fw_h2c_cxdrv_role_v2. As in rtw89, the per-port fields run past
 * the message (5 ports of 16 bytes against room for max_role_num slots of
 * 8) and the DBCC block overwrites what lies under it; only `len' bytes are
 * sent.
 */
static int
rtwb_coex_h2c_cxdrv_role(struct rtwb_softc *sc)
{
	const struct rtwb_btc_wl_role_info *r = &sc->sc_btc.wl.role_info;
	const struct rtwb_btc_wl_rlink *rl;
	uint8_t cmd[6 + (12 + RTWB_CXDRVINFO_PORT_DATA_OFFSET) * RTW89_PORT_NUM];
	uint32_t rmap = r->role_map, v;
	size_t len, offset;
	uint8_t *p;
	int i;

	len = RTWB_CXDRVINFO_ROLE_SIZE_V2(RTWB_BTC_MAX_ROLE_NUM);
	CTASSERT(sizeof(cmd) >= RTWB_CXDRVINFO_ROLE_SIZE_V2(
	    RTWB_BTC_MAX_ROLE_NUM));
	memset(cmd, 0, sizeof(cmd));

	cmd[0] = CXDRVINFO_ROLE;
	cmd[1] = len - RTWB_CXDRVHDR_LEN;
	cmd[2] = r->connect_cnt;
	cmd[3] = r->link_mode;
	v = (rmap & BIT(RTW89_WIFI_ROLE_NONE) ? BIT(0) : 0) |
	    (rmap & BIT(RTW89_WIFI_ROLE_STATION) ? BIT(1) : 0) |
	    (rmap & BIT(RTW89_WIFI_ROLE_AP) ? BIT(2) : 0) |
	    (rmap & BIT(RTW89_WIFI_ROLE_AP_VLAN) ? BIT(3) : 0) |
	    (rmap & BIT(RTW89_WIFI_ROLE_ADHOC) ? BIT(4) : 0) |
	    (rmap & BIT(RTW89_WIFI_ROLE_ADHOC_MASTER) ? BIT(5) : 0) |
	    (rmap & BIT(RTW89_WIFI_ROLE_MESH_POINT) ? BIT(6) : 0) |
	    (rmap & BIT(RTW89_WIFI_ROLE_MONITOR) ? BIT(7) : 0) |
	    (rmap & BIT(RTW89_WIFI_ROLE_P2P_DEVICE) ? BIT(8) : 0) |
	    (rmap & BIT(RTW89_WIFI_ROLE_P2P_CLIENT) ? BIT(9) : 0) |
	    (rmap & BIT(RTW89_WIFI_ROLE_P2P_GO) ? BIT(10) : 0) |
	    (rmap & BIT(RTW89_WIFI_ROLE_NAN) ? BIT(11) : 0);
	htolem16((uint16_t *)&cmd[4], v);

	for (i = 0; i < RTW89_PORT_NUM; i++) {
		rl = &r->rlink[i];
		p = &cmd[6 + (12 + RTWB_CXDRVINFO_PORT_DATA_OFFSET) * i];
		p[0] = (rl->connected & 0x1) |
		    FIELD_PREP(GENMASK(3, 1), rl->pid) |
		    FIELD_PREP(BIT(4), rl->phy) |
		    FIELD_PREP(BIT(5), rl->noa) |
		    FIELD_PREP(GENMASK(7, 6), rl->rf_band);
		p[1] = (rl->client_ps & 0x1) |
		    FIELD_PREP(GENMASK(7, 1), rl->bw);
		p[2] = rl->role;
		p[3] = rl->ch;
		htolem32((uint32_t *)&p[4], rl->noa_dur);
	}

	offset = len - RTWB_CXDRVINFO_ROLE_DBCC_LEN;
	htolem32((uint32_t *)&cmd[offset], r->mrole_type);
	htolem32((uint32_t *)&cmd[offset + 4], r->mrole_noa_duration);
	v = lemtoh32((uint32_t *)&cmd[offset + 8]);
	v &= ~(BIT(0) | BIT(1) | GENMASK(3, 2) | BIT(4));
	v |= FIELD_PREP(BIT(0), r->dbcc_en) |
	    FIELD_PREP(BIT(1), r->dbcc_chg) |
	    FIELD_PREP(GENMASK(3, 2), r->dbcc_2g_phy) |
	    FIELD_PREP(BIT(4), r->link_mode_chg);
	htolem32((uint32_t *)&cmd[offset + 8], v);

	return rtwb_fw_h2c_send(sc, H2C_CAT_OUTSRC, BTFC_SET, SET_DRV_INFO,
	    0, 0, cmd, len);
}

/* _fw_set_drv_info */
static void
rtwb_coex_fw_set_drv_info(struct rtwb_softc *sc, uint8_t index)
{
	switch (index) {
	case CXDRVINFO_INIT:
		rtwb_coex_h2c_cxdrv_init(sc);
		break;
	case CXDRVINFO_ROLE:
		rtwb_coex_h2c_cxdrv_role(sc);
		break;
	case CXDRVINFO_CTRL:
		rtwb_coex_h2c_cxdrv_ctrl(sc);
		break;
	default:
		/* TRX, TXPWR, FDDT, MLO and OSI need newer coex versions. */
		printf("%s: coex drv info %u not ported\n", DEVNAME(sc), index);
		break;
	}
}

/* rtw89_btc_fw_set_slots (fcxslots 1: struct rtw89_btc_btf_set_slot_table) */
static void
rtwb_coex_fw_set_slots(struct rtwb_softc *sc)
{
	const struct rtwb_btc_fbtc_slot *slot = sc->sc_btc.dm.slot;
	uint8_t tbl[2 + 8 * CXST_MAX];
	uint8_t *p;
	int i;

	tbl[0] = BTF_SET_SLOT_TABLE_VER;
	tbl[1] = CXST_MAX;
	for (i = 0, p = &tbl[2]; i < CXST_MAX; i++, p += 8) {
		htolem16((uint16_t *)&p[0], slot[i].dur);
		htolem32((uint32_t *)&p[2], slot[i].cxtbl);
		htolem16((uint16_t *)&p[6], slot[i].cxtype);
	}

	rtwb_coex_send_fw_cmd(sc, SET_SLOT_TABLE, tbl, sizeof(tbl));
}

/* btc_fw_set_monreg (fcxmreg 2: struct rtw89_btc_btf_set_mon_reg_v1) */
static void
rtwb_coex_fw_set_monreg(struct rtwb_softc *sc)
{
	uint8_t buf[2 + 8 * nitems(rtwb_btc_mon_reg)];
	uint8_t *p;
	size_t i;

	CTASSERT(nitems(rtwb_btc_mon_reg) <= CXMREG_MAX_V2);

	buf[0] = RTWB_BTC_FCXMREG;
	buf[1] = nitems(rtwb_btc_mon_reg);
	for (i = 0, p = &buf[2]; i < nitems(rtwb_btc_mon_reg); i++, p += 8) {
		htolem16((uint16_t *)&p[0], rtwb_btc_mon_reg[i].type);
		htolem16((uint16_t *)&p[2], rtwb_btc_mon_reg[i].bytes);
		htolem32((uint32_t *)&p[4], rtwb_btc_mon_reg[i].offset);
	}

	rtwb_coex_send_fw_cmd(sc, SET_MREG_TABLE, buf, sizeof(buf));
}

/*
 * rtw89_btc_fw_en_rpt (fcxbtcrpt 105): one struct
 * rtw89_btc_btf_set_report_v1 per report type.
 */
static void
rtwb_coex_fw_en_rpt(struct rtwb_softc *sc, int force_exec, uint32_t rpt_map)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	uint8_t r[9];
	uint32_t i;
	int error = 0;

	if (!force_exec && rpt_map == btc->rpt_en_map)
		return;

	r[0] = RTWB_BTC_RPT_FVER;
	for (i = 0; i < RPT_EN_MONITER; i++) {
		htolem32((uint32_t *)&r[1], i);
		htolem32((uint32_t *)&r[5], (rpt_map & BIT(i)) ? 1 : 0);
		error = rtwb_coex_send_fw_cmd(sc, SET_REPORT_EN, r, sizeof(r));
	}

	if (!error)
		btc->rpt_en_map = rpt_map;
}

/* rtw89_btc_fw_rpt_ver (frptmap 3), for the reports used here */
static uint32_t
rtwb_coex_fw_rpt_ver(uint32_t rpt)
{
	switch (rpt) {
	case RPT_EN_TDMA:
		return BIT(0);
	case RPT_EN_CYCLE:
		return BIT(1);
	case RPT_EN_MREG:
		return BIT(2);
	case RPT_EN_BT_VER_INFO:
		return BIT(3);
	case RPT_EN_BT_SCAN_INFO:
		return BIT(4);
	case RPT_EN_BT_DEVICE_INFO:
		return BIT(5);
	case RPT_EN_BT_AFH_MAP:
		return BIT(6);
	case RPT_EN_BT_AFH_MAP_LE:
		return BIT(7);
	case RPT_EN_BT_TX_PWR_LVL:
		return 0;
	default:
		return 0;
	}
}

/*
 * _set_fw_report_map. Only BT0 exists (no dual BT); its link and version
 * fields stay empty until BT reports (C2H) are handled.
 */
static void
rtwb_coex_set_fw_report_map(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_bt_info *bt0 = &btc->bt0;
	uint32_t rpt_map = btc->rpt_en_map;
	uint32_t bt_fw_ver, bitmap;
	int bt_ver_unknown = 0;

	if (wl->rf_off == 1 || wl->lps != BTC_LPS_OFF) {
		rtwb_coex_fw_en_rpt(sc, 0, 0);
		return;
	}

	rpt_map |= rtwb_coex_fw_rpt_ver(RPT_EN_MREG);

	bitmap = rtwb_coex_fw_rpt_ver(RPT_EN_BT_SCAN_INFO);
	if (bt0->run_patch_code && bt0->enable_now)
		rpt_map |= bitmap;
	else
		rpt_map &= ~bitmap;

	/* chip_id_to_bt_rom_code_id(RTL8852B) is 0x8852. */
	bt_fw_ver = bt0->ver_info_fw & 0xffff;
	if (bt_fw_ver == 0 || (bt_fw_ver == 0x8852 && bt0->run_patch_code))
		bt_ver_unknown = 1;

	bitmap = rtwb_coex_fw_rpt_ver(RPT_EN_BT_VER_INFO);
	if (bt0->enable_now && bt_ver_unknown)
		rpt_map |= bitmap;
	else
		rpt_map &= ~bitmap;

	bitmap = rtwb_coex_fw_rpt_ver(RPT_EN_BT_AFH_MAP) |
	    rtwb_coex_fw_rpt_ver(RPT_EN_BT_AFH_MAP_LE) |
	    rtwb_coex_fw_rpt_ver(RPT_EN_BT_TX_PWR_LVL);
	if (bt0->link_cnt_now)
		rpt_map |= bitmap;
	else
		rpt_map &= ~bitmap;

	bitmap = rtwb_coex_fw_rpt_ver(RPT_EN_BT_DEVICE_INFO);
	if (bt0->a2dp_exist && bt0->a2dp_play_latency)
		rpt_map |= bitmap;
	else
		rpt_map &= ~bitmap;

	rtwb_coex_fw_en_rpt(sc, 0, rpt_map);
}

/*
 * Scoreboard: bits each side shows the other (coex.c).
 */

/* _sned_h2c_w2bscbd for BT0 without H2C macro support */
static void
rtwb_coex_send_w2bscbd(struct rtwb_softc *sc, int force_exec)
{
	struct rtwb_btc_wl_info *wl = &sc->sc_btc.wl;

	if (wl->scbd_chg || force_exec) {
		rtwb_mac_cfg_sb(sc, wl->scbd);
		wl->scbd_chg = 0;
	}
}

/* _write_scbd: only BT0 exists (no dual BT). */
static void
rtwb_coex_write_scbd(struct rtwb_softc *sc, uint32_t val, int state)
{
	struct rtwb_btc_wl_info *wl = &sc->sc_btc.wl;
	uint32_t scbd;

	if (state)
		scbd = wl->scbd | val;
	else
		scbd = wl->scbd & ~val;

	if (val & (BTC_WSCB_CTCODE | BTC_WSCB_RXGAIN | BTC_WSCB_RXGAIN_56G)) {
		/* instant exec */
		wl->scbd = scbd;
		rtwb_mac_cfg_sb(sc, wl->scbd);
	} else if ((val & (BTC_WSCB_ACTIVE | BTC_WSCB_ON | BTC_WSCB_WLRFK)) ||
	    scbd != wl->scbd) {
		/* written out by _action_common() at the end of _run_coex() */
		wl->scbd = scbd;
		wl->scbd_chg = 1;
	}
}

/* _update_bt_ctrl_lps (BT0 only) */
static void
rtwb_coex_update_bt_ctrl_lps(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_bt_info *bt0 = &btc->bt0;
	struct rtwb_btc_dm *dm = &btc->dm;
	int lps_ctrl = 0;

	if (dm->out_of_band || dm->freerun)
		lps_ctrl = 0;
	else if (bt0->whql_test)
		lps_ctrl = 1;
	else if (bt0->a2dp_exist || bt0->hfp_exist || bt0->pan_exist)
		lps_ctrl = 1;

	if (dm->lps_ctrl_scbd != lps_ctrl) {
		dm->lps_ctrl_scbd = lps_ctrl;
		dm->lps_ctrl_change = 1;
	} else
		dm->lps_ctrl_change = 0;
}

/* _reset_btc_var(BTC_RESET_BTINFO) for the fields kept here */
static void
rtwb_coex_reset_bt_info(struct rtwb_softc *sc)
{
	memset(&sc->sc_btc.bt0, 0, sizeof(sc->sc_btc.bt0));
}

/*
 * _update_bt_scbd(BTC_BT_1ST): derive the BT state from the scoreboard
 * value the firmware last reported (zero until C2H handling exists).
 */
static void
rtwb_coex_update_bt_scbd(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_bt_info *bt = &btc->bt0;
	uint32_t val;

	btc->dm.lps_ctrl_change = 0;

	val = bt->scbd_c2h;
	if (val == 0xffffffff)
		return;

	bt->enable_now = (val & BTC_BSCB_ON) != 0;

	/* reset bt info if bt re-enable */
	if (bt->enable_now && !bt->enable_last) {
		rtwb_coex_reset_bt_info(sc);
		bt->scbd_c2h = val;
		bt->enable_now = 1;
		bt->rf_band_map = BIT(RTW89_BAND_2G);
		bt->link_weight[BTC_BT_B2G] = 5;	/* no-profile */
	}
	bt->enable_last = bt->enable_now;

	bt->mbx_avl = (val & BTC_BSCB_ACT) != 0;
	bt->whql_test = (val & BTC_BSCB_WHQL) != 0;
	bt->btg_type = (val & BTC_BSCB_BT_S1) ? BTC_BT_BTG : BTC_BT_ALONE;
	bt->a2dp_exist = (val & BTC_BSCB_A2DP_ACT) != 0;
	bt->pan_exist = (val & BTC_BSCB_PAN_ACT) != 0;
	bt->hfp_exist = (val & BTC_BSCB_HFP_ACT) != 0;
	bt->lna_constrain = 4 + ((val & BTC_BSCB_BT_LNAB0) != 0) +
	    ((val & BTC_BSCB_BT_LNAB1) != 0) * 2;
	bt->hi_lna_rx = (val & BTC_BSCB_BT_HILNA) != 0;
	bt->connect = (val & BTC_BSCB_BT_CONNECT) != 0;
	bt->run_patch_code = (val & BTC_BSCB_PATCH_CODE) != 0;
	bt->scbd = val;

	rtwb_coex_update_bt_ctrl_lps(sc);
}

/*
 * Binding: which Wi-Fi hardware band and which BT take part in TDD
 * (TDMA) or FDD coexistence (coex.c _set_coex_binding, _set_bind_info).
 *
 * On the 8852B there is one BT (no dual BT, no external SoC) and no MLO, so
 * rtw89's path_hwb ends up mapping both RF paths to hardware band 0
 * (BTC_MLO_RF_2_PLUS_0). rtw89 never sets sit_xmap, so the TDD map is
 * empty and the FDD map is the Wi-Fi/BT band overlap. Only the binding
 * fields used so far are kept; the BT profile summary (bt_smap) that
 * runtime policies need comes with BT report handling.
 */
static void
rtwb_coex_set_bind_info(struct rtwb_softc *sc, struct rtwb_btc_bind_info *bd,
    const uint8_t map[BTC_RF_NUM])
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_bt_info *bt = &btc->bt0;
	uint8_t b2g_score = 0, b5g_score = 0, rf_band_map;
	int i, j;

	memset(bd, 0, sizeof(*bd));

	for (i = 0; i < BTC_BT_BMAX; i++)
		if (!bt->enable_now)
			bt->link_weight[i] = 0;

	rf_band_map = map[BTC_RF_S0] | map[BTC_RF_S1];
	if (rf_band_map & BIT(RTW89_BAND_2G))
		b2g_score += bt->link_weight[BTC_BT_B2G];
	if (rf_band_map & BIT(RTW89_BAND_5G))
		b5g_score += bt->link_weight[BTC_BT_B5G];

	if (b2g_score == 0 && b5g_score == 0)
		bd->rf_band = 0;
	else if (b5g_score > b2g_score)
		bd->rf_band = BIT(BTC_BT_B5G);
	else
		bd->rf_band = BIT(BTC_BT_B2G);

	for (i = 0; i < BTC_RF_NUM; i++)
		if (map[i] & bd->rf_band)
			bd->bt_sel |= BIT(BTC_BT_1ST);

	/* Both paths are on hardware band 0. */
	bd->wl_hwb_sel = BIT(RTW89_MAC_0);
	bd->wl_link_mode = btc->wl.role_info.link_mode;

	if (!(bd->bt_sel & BIT(BTC_BT_1ST)))
		return;
	for (j = BTC_BT_B2G; j <= BTC_BT_B5G; j++) {
		if (!(bd->rf_band & BIT(j)))
			continue;
		if (bt->link_weight[j] > bd->bt_link_weight)
			bd->bt_link_weight = bt->link_weight[j];
	}
}

/* _set_coex_binding */
static void
rtwb_coex_set_coex_binding(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_dm *dm = &btc->dm;
	uint8_t wl_rf_band = 0, fit_xmap, tdd_map[BTC_RF_NUM];
	uint8_t fdd_map[BTC_RF_NUM];
	int i;

	/* fit_xmap of hardware band 0, the band both RF paths map to */
	if (wl->rf_band_map[RTW89_PHY_0] & BIT(RTW89_BAND_2G))
		wl_rf_band |= BIT(RTW89_BAND_2G);
	if (wl->rf_band_map[RTW89_PHY_0] &
	    (BIT(RTW89_BAND_5G) | BIT(RTW89_BAND_6G)))
		wl_rf_band |= BIT(RTW89_BAND_5G);
	fit_xmap = wl_rf_band & btc->bt0.rf_band_map;

	for (i = 0; i < BTC_RF_NUM; i++) {
		tdd_map[i] = 0;		/* sit_xmap (0) * fit_xmap */
		fdd_map[i] = fit_xmap;	/* !sit_xmap * fit_xmap */
	}

	rtwb_coex_set_bind_info(sc, &dm->tdd_bind, tdd_map);
	rtwb_coex_set_bind_info(sc, &dm->fdd_bind, fdd_map);

	dm->out_of_band = !dm->tdd_bind.rf_band && !dm->fdd_bind.rf_band;
	dm->fdd_en = dm->fdd_bind.rf_band != 0;
	dm->tdd_en = dm->tdd_bind.rf_band != 0;
}

/* _check_freerun: shared antenna */
static int
rtwb_coex_check_freerun(struct rtwb_softc *sc)
{
	/* rtwb_coex_ntfy_init() only enables coex with a shared antenna. */
	sc->sc_btc.dm.trx_para_level = 0;
	return 0;
}

/*
 * Antenna grants (coex.c _set_gnt, _set_bt_plut, _set_ant).
 */

static void
rtwb_coex_set_gnt(struct rtwb_softc *sc, uint8_t phy_map, uint8_t wl_state,
    uint8_t bt_state)
{
	struct rtwb_btc_dm *dm = &sc->sc_btc.dm;
	int i;

	if (phy_map > BTC_PHY_ALL)
		return;

	for (i = 0; i < RTW89_PHY_NUM; i++) {
		if (!(phy_map & BIT(i)))
			continue;

		switch (wl_state) {
		case BTC_GNT_HW:
			dm->gnt_set[i].gnt_wl_sw_en = 0;
			dm->gnt_set[i].gnt_wl = 0;
			break;
		case BTC_GNT_SW_LO:
			dm->gnt_set[i].gnt_wl_sw_en = 1;
			dm->gnt_set[i].gnt_wl = 0;
			break;
		case BTC_GNT_SW_HI:
			dm->gnt_set[i].gnt_wl_sw_en = 1;
			dm->gnt_set[i].gnt_wl = 1;
			break;
		default:
			break;
		}

		/* gnt_bt1/gnt_zb are kept by rtw89 but not used on AX. */
		switch (bt_state) {
		case BTC_GNT_HW:
			dm->gnt_set[i].gnt_bt_sw_en = 0;
			dm->gnt_set[i].gnt_bt = 0;
			break;
		case BTC_GNT_SW_LO:
			dm->gnt_set[i].gnt_bt_sw_en = 1;
			dm->gnt_set[i].gnt_bt = 0;
			break;
		case BTC_GNT_SW_HI:
			dm->gnt_set[i].gnt_bt_sw_en = 1;
			dm->gnt_set[i].gnt_bt = 1;
			break;
		default:
			break;
		}
	}

	/* The WLAN_ACT state is only used with BTC_FEAT_WLAN_ACT_MUX. */
	rtwb_mac_cfg_gnt(sc, dm->gnt_set);
}

/* _set_bt_plut (fwlrole 2, no DBCC) */
static void
rtwb_coex_set_bt_plut(struct rtwb_softc *sc, uint8_t phy_map, uint8_t tx_val,
    uint8_t rx_val)
{
	if (phy_map & BTC_PHY_0)
		rtwb_mac_cfg_plt(sc, tx_val, rx_val);
}

/*
 * _set_ant. The WLAN_ACT argument rtw89 passes to _set_gnt() is dropped:
 * it has no effect without BTC_FEAT_WLAN_ACT_MUX.
 */
static void
rtwb_coex_set_ant(struct rtwb_softc *sc, int force_exec, uint8_t phy_map,
    uint8_t type)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_dm *dm = &btc->dm;
	uint32_t ant_path_type = (phy_map << 8) + type;
	int cx_ctrl;

	if (dm->run_reason == BTC_RSN_NTFY_POWEROFF ||
	    dm->run_reason == BTC_RSN_NTFY_RADIO_STATE ||
	    dm->run_reason == BTC_RSN_CMD_SET_COEX)
		force_exec = FC_EXEC;

	if (wl->role_info.link_mode != BTC_WLINK_DB_MCC &&
	    dm->wl_btg_rx == 2)
		force_exec = FC_EXEC;

	if (!force_exec && ant_path_type == dm->set_ant_path)
		return;
	else if (dm->run_reason != BTC_RSN_NTFY_WL_RFK &&
	    wl->rfk_info.state != BTC_WRFK_STOP)
		return;

	dm->set_ant_path = ant_path_type;

	switch (type) {
	case BTC_ANT_WPOWERON:
		cx_ctrl = BTC_CTRL_BY_BT;
		break;
	case BTC_ANT_WINIT:
		cx_ctrl = BTC_CTRL_BY_WL;
		/* To avoid BT MP driver case (bt_enable but no mailbox) */
		if (btc->bt0.enable_now && btc->bt0.run_patch_code)
			rtwb_coex_set_gnt(sc, BTC_PHY_ALL, BTC_GNT_SW_LO,
			    BTC_GNT_SW_HI);
		else
			rtwb_coex_set_gnt(sc, BTC_PHY_ALL, BTC_GNT_SW_HI,
			    BTC_GNT_SW_LO);
		break;
	case BTC_ANT_WONLY:
		cx_ctrl = BTC_CTRL_BY_WL;
		rtwb_coex_set_gnt(sc, BTC_PHY_ALL, BTC_GNT_SW_HI,
		    BTC_GNT_SW_LO);
		break;
	case BTC_ANT_WOFF:
		cx_ctrl = BTC_CTRL_BY_BT;
		rtwb_coex_set_gnt(sc, BTC_PHY_ALL, BTC_GNT_SW_LO,
		    BTC_GNT_SW_HI);
		break;
	case BTC_ANT_FDD:
		cx_ctrl = BTC_CTRL_BY_WL;
		rtwb_coex_set_gnt(sc, BTC_PHY_ALL, BTC_GNT_SW_HI, BTC_GNT_HW);
		break;
	case BTC_ANT_FREERUN:
		cx_ctrl = BTC_CTRL_BY_WL;
		rtwb_coex_set_gnt(sc, BTC_PHY_ALL, BTC_GNT_SW_HI,
		    BTC_GNT_SW_HI);
		break;
	case BTC_ANT_WRFK:
	case BTC_ANT_WRFK2:	/* WRFK2 also keeps BT from transmitting */
		cx_ctrl = BTC_CTRL_BY_WL;
		rtwb_coex_set_gnt(sc, BTC_PHY_ALL, BTC_GNT_SW_HI,
		    BTC_GNT_SW_LO);
		break;
	case BTC_ANT_PTA:
	default:
		/* No DBCC: both PHYs follow the PTA. */
		cx_ctrl = BTC_CTRL_BY_WL;
		rtwb_coex_set_gnt(sc, BTC_PHY_ALL, BTC_GNT_HW, BTC_GNT_HW);
		break;
	}

	rtwb_mac_cfg_ctrl_path(sc, cx_ctrl);
	rtwb_coex_set_bt_plut(sc, phy_map, BTC_PLT_GNT_WL, BTC_PLT_GNT_WL);
}

/*
 * Policies: TDMA and slot tables sent to the firmware (coex.c _set_policy,
 * rtw89_btc_set_policy_v1, _fw_set_policy).
 */

/* _set_tdma_bind */
static void
rtwb_coex_set_tdma_bind(struct rtwb_softc *sc, int tdma_on)
{
	struct rtwb_btc_dm *dm = &sc->sc_btc.dm;
	struct rtwb_btc_bind_info *bind;

	if (dm->tdd_en)
		bind = &dm->tdd_bind;	/* tdd = 1 && fdd = 0 or 1 */
	else
		bind = &dm->fdd_bind;	/* tdd = 0 && fdd = 1 */

	/* notify BT TDMA on/off by scoreboard for ACL/Scan schedule */
	rtwb_coex_write_scbd(sc, BTC_WSCB_TDMA, tdma_on);

	dm->tdma.bind = ((bind->bt_sel & 0xf) << 4) +
	    (bind->wl_hwb_sel & 0x3);
	if (dm->tdd_en)
		dm->tdma.bind |= BIT(2);
	if (dm->fdd_en)
		dm->tdma.bind |= BIT(3);

	/*
	 * The null-TX role for two hardware bands needs both bands bound,
	 * which cannot happen without DBCC.
	 */
}

/*
 * rtw89_btc_set_policy_v1. Only the TDMA-off policies are ported; the
 * others need BT profile state from firmware reports.
 */
static int
rtwb_coex_set_policy_v1(struct rtwb_softc *sc, uint16_t policy_type)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;
	struct rtwb_btc_fbtc_slot *off = &dm->slot[CXST_OFF];
	uint8_t type;

	if (btc->wl.lps) {
		dm->slot[CXST_E2G] = rtwb_btc_s_def[CXST_E2G];
		dm->slot[CXST_E5G] = rtwb_btc_s_def[CXST_E5G];
		dm->slot[CXST_EBT] = rtwb_btc_s_def[CXST_EBT];
	}

	type = FIELD_GET(BTC_CXP_MASK, policy_type);
	if (type != BTC_CXP_OFF) {
		printf("%s: coex policy 0x%04x not ported\n", DEVNAME(sc),
		    policy_type);
		return EOPNOTSUPP;
	}

	/* BTC_CXP_OFF: TDMA off */
	dm->tdma = rtwb_btc_tdma_off;
	*off = rtwb_btc_s_def[CXST_OFF];

	switch (policy_type) {
	case BTC_CXP_OFF_BT:
		off->cxtbl = rtwb_btc_cxtbl[2];
		break;
	case BTC_CXP_OFF_WL:
		off->cxtbl = rtwb_btc_cxtbl[1];
		break;
	case BTC_CXP_OFF_WL2:
		off->cxtbl = rtwb_btc_cxtbl[1];
		off->cxtype = SLOT_ISO;
		break;
	case BTC_CXP_OFF_EQ0:
		off->cxtbl = rtwb_btc_cxtbl[0];
		off->cxtype = SLOT_ISO;
		break;
	case BTC_CXP_OFF_EQ1:
		off->cxtbl = rtwb_btc_cxtbl[16];
		break;
	case BTC_CXP_OFF_EQ2:
		off->cxtbl = rtwb_btc_cxtbl[0];
		break;
	case BTC_CXP_OFF_EQ3:
		off->cxtbl = rtwb_btc_cxtbl[24];
		break;
	case BTC_CXP_OFF_EQ4:
		off->cxtbl = rtwb_btc_cxtbl[26];
		break;
	case BTC_CXP_OFF_EQ5:
		off->cxtbl = rtwb_btc_cxtbl[27];
		break;
	case BTC_CXP_OFF_BWB0:
		off->cxtbl = rtwb_btc_cxtbl[5];
		break;
	case BTC_CXP_OFF_BWB1:
		off->cxtbl = rtwb_btc_cxtbl[8];
		break;
	case BTC_CXP_OFF_BWB2:
		off->cxtbl = rtwb_btc_cxtbl[7];
		break;
	case BTC_CXP_OFF_BWB3:
		off->cxtbl = rtwb_btc_cxtbl[6];
		break;
	default:
		break;
	}

	/* The leak slot needs leak_ap, which only NULL-AP policies set. */

	if (dm->tdma_instant_excute || dm->lps_ctrl_change) {
		dm->tdma.option_ctrl |= BIT(0);
		btc->update_policy_force = 1;
	}

	rtwb_coex_set_tdma_bind(sc, 0);
	return 0;
}

/* _append_tdma (fcxtdma 3: struct rtw89_btc_fbtc_tdma_v3) */
static void
rtwb_coex_append_tdma(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;
	const struct rtwb_btc_fbtc_tdma *t = &dm->tdma;
	uint8_t *p = &btc->policy[btc->policy_len];

	if (!btc->update_policy_force &&
	    memcmp(&dm->tdma, &dm->tdma_now, sizeof(dm->tdma)) == 0)
		return;

	p[0] = CXPOLICY_TDMA;
	p[1] = 12;			/* sizeof(struct rtw89_btc_fbtc_tdma_v3) */
	p[2] = RTWB_BTC_FCXTDMA;	/* fver */
	p[3] = 0;
	p[4] = p[5] = 0;
	p[6] = t->type;
	p[7] = t->rxflctrl;
	p[8] = t->txflctrl;
	p[9] = t->bind;
	p[10] = t->leak_n;
	p[11] = t->ext_ctrl;
	p[12] = t->rxflctrl_role;
	p[13] = t->option_ctrl;
	btc->policy_len += BTC_TLV_HDR_LEN + 12;
}

/* _append_slot_v1: one struct btc_fbtc_1slot TLV per changed slot */
static void
rtwb_coex_append_slot(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;
	uint8_t *p;
	int i;

	for (i = 0; i < CXST_MAX; i++) {
		if (!btc->update_policy_force &&
		    memcmp(&dm->slot[i], &dm->slot_now[i],
		    sizeof(dm->slot[i])) == 0)
			continue;

		p = &btc->policy[btc->policy_len];
		p[0] = CXPOLICY_SLOT;
		p[1] = 10;		/* sizeof(struct btc_fbtc_1slot) */
		p[2] = RTWB_BTC_FCXSLOTS;
		p[3] = i;
		htolem16((uint16_t *)&p[4], dm->slot[i].dur);
		htolem32((uint32_t *)&p[6], dm->slot[i].cxtbl);
		htolem16((uint16_t *)&p[10], dm->slot[i].cxtype);
		btc->policy_len += BTC_TLV_HDR_LEN + 10;
	}
}

/* _fw_set_policy */
static void
rtwb_coex_fw_set_policy(struct rtwb_softc *sc, uint16_t policy_type,
    uint8_t action)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;

	dm->run_action = action;

	btc->policy_len = 0;
	btc->policy_type = policy_type;

	rtwb_coex_append_tdma(sc);
	rtwb_coex_append_slot(sc);

	if (btc->policy_len == 0 || btc->policy_len > RTW89_BTC_POLICY_MAXLEN)
		return;

	if (dm->tdma.rxflctrl == CXFLC_NULLP ||
	    dm->tdma.rxflctrl == CXFLC_QOSNULL)
		btc->btc_ctrl_lps = 1;
	else
		btc->btc_ctrl_lps = dm->lps_ctrl_scbd;

	/*
	 * rtw89_set_coex_ctrl_lps(): with btc_ctrl_lps set, rtw89 leaves LPS
	 * here. rtwb never enters LPS, so there is nothing to leave.
	 */

	if (rtwb_coex_send_fw_cmd(sc, SET_CX_POLICY, btc->policy,
	    btc->policy_len) == 0) {
		dm->tdma_now = dm->tdma;
		memcpy(dm->slot_now, dm->slot, sizeof(dm->slot_now));
	}

	btc->update_policy_force = 0;
}

/* _set_policy */
static void
rtwb_coex_set_policy(struct rtwb_softc *sc, uint16_t policy_type,
    uint8_t action)
{
	if (rtwb_coex_set_policy_v1(sc, policy_type) != 0)
		return;
	rtwb_coex_fw_set_policy(sc, policy_type, action);
}

/*
 * Common actions at the end of each run (coex.c _action_common and its
 * helpers).
 */

/* _wl_req_mac (fcxosi 0) */
static void
rtwb_coex_wl_req_mac(struct rtwb_softc *sc, uint8_t mac)
{
	struct rtwb_btc_wl_info *wl = &sc->sc_btc.wl;

	if (mac == wl->pta_req_mac)
		return;

	wl->pta_req_mac = mac;

	if (mac == RTW89_MAC_0)
		rtwb_write32_clr(sc, R_AX_BTC_CFG, B_AX_WL_SRC);
	else
		rtwb_write32_set(sc, R_AX_BTC_CFG, B_AX_WL_SRC);
}

/*
 * _set_btg_ctrl (shared antenna, fcxosi 0). With one hardware band the
 * outsrc RF bands of both paths are equal ("2+0").
 */
static void
rtwb_coex_set_btg_ctrl(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_bt_info *bt = &btc->bt0;
	struct rtwb_btc_dm *dm = &btc->dm;
	uint8_t is_btg;

	if (!(bt->run_patch_code && bt->enable_now))
		is_btg = BTC_BTGCTRL_DISABLE;
	else if (wl->rf_band_map[RTW89_MAC_0] & BIT(RTW89_BAND_2G) ||
	    wl->rf_band_map[RTW89_MAC_1] & BIT(RTW89_BAND_2G))
		is_btg = BTC_BTGCTRL_ENABLE;
	else
		is_btg = BTC_BTGCTRL_DISABLE;

	/* bb call ctrl_btg() in WL FW by slot */
	if (wl->role_info.link_mode == BTC_WLINK_DB_MCC)
		is_btg = BTC_BTGCTRL_BB_GNT_FWCTRL;

	if (is_btg == dm->wl_btg_rx)
		return;
	dm->wl_btg_rx = is_btg;

	/* skip setup if btg_ctrl set by wl fw */
	if (is_btg > BTC_BTGCTRL_ENABLE)
		return;

	rtwb_phy_ctrl_btg_bt_rx(sc, is_btg);
}

/*
 * _set_wl_preagc_ctrl (fcxosi 0). rtw89 reads back the pre-AGC state only
 * once a firmware register report has found it; until then wl_pre_agc_rb
 * stays NOTFOUND.
 */
static void
rtwb_coex_set_wl_preagc_ctrl(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_wl_role_info *rinfo = &wl->role_info;
	struct rtwb_btc_bt_info *bt = &btc->bt0;
	struct rtwb_btc_dm *dm = &btc->dm;
	uint8_t is_preagc;

	if (!(bt->run_patch_code && bt->enable_now))
		is_preagc = BTC_PREAGC_DISABLE;
	else if (dm->tdd_bind.rf_band == BIT(RTW89_BAND_5G))
		is_preagc = BTC_PREAGC_DISABLE;
	else if (rinfo->link_mode == BTC_WLINK_NOLINK ||
	    bt->link_cnt_now == 0)
		is_preagc = BTC_PREAGC_DISABLE;
	else if (dm->tdma_now.type != CXTDMA_OFF &&
	    !bt->hfp_exist && !bt->hid_exist &&
	    dm->fddt_train == BTC_FDDT_DISABLE)
		is_preagc = BTC_PREAGC_DISABLE;
	else if (rinfo->dbcc_en && rinfo->dbcc_2g_phy != RTW89_PHY_1)
		is_preagc = BTC_PREAGC_DISABLE;
	else if (btc->ant_type == BTC_ANT_SHARED)
		is_preagc = BTC_PREAGC_DISABLE;
	else
		is_preagc = BTC_PREAGC_ENABLE;

	if (rinfo->link_mode == BTC_WLINK_DB_MCC)
		is_preagc = BTC_PREAGC_BB_FWCTRL;

	if ((wl->coex_mode == BTC_MODE_NORMAL &&
	    (dm->run_reason == BTC_RSN_NTFY_INIT ||
	    dm->run_reason == BTC_RSN_NTFY_SWBAND ||
	    dm->wl_pre_agc_rb != dm->wl_pre_agc)) ||
	    is_preagc != dm->wl_pre_agc) {
		dm->wl_pre_agc = is_preagc;

		if (is_preagc > BTC_PREAGC_ENABLE)
			return;

		rtwb_coex_ctrl_nbtg_bt_tx(sc, is_preagc);
	}
}

/*
 * _set_wl_tx_limit: TX time and retry limits for connected stations while
 * BT has HFP/HID links. Applying them needs station state, which comes
 * with association; without a link rtw89 keeps the defaults set at reset.
 */
static void
rtwb_coex_set_wl_tx_limit(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;

	if (btc->wl.role_info.link_mode == BTC_WLINK_NOLINK &&
	    !dm->wl_tx_limit.enable &&
	    dm->wl_tx_limit.tx_time == BTC_MAX_TX_TIME_DEF &&
	    dm->wl_tx_limit.tx_retry == BTC_MAX_TX_RETRY_DEF)
		return;

	printf("%s: coex tx limit not ported\n", DEVNAME(sc));
}

/*
 * _set_bt_afh_info: tell BT which 2.4 GHz channel Wi-Fi uses. Only
 * connected, active role links count, so there is nothing to send before
 * association (the info equals the last one sent: all zero).
 */
static void
rtwb_coex_set_bt_afh_info(struct rtwb_softc *sc)
{
	struct rtwb_btc_wl_role_info *r = &sc->sc_btc.wl.role_info;

	if (r->connect_cnt == 0 && !r->link_mode_chg)
		return;

	printf("%s: coex afh info not ported\n", DEVNAME(sc));
}

/* _set_bt_rx_agc */
static void
rtwb_coex_set_bt_rx_agc(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	int bt_hi_lna_rx = 0;

	if (btc->wl.role_info.link_mode != BTC_WLINK_NOLINK &&
	    btc->dm.wl_btg_rx)
		bt_hi_lna_rx = 1;

	if (bt_hi_lna_rx == btc->bt0.hi_lna_rx)
		return;

	rtwb_coex_write_scbd(sc, BTC_WSCB_BT_HILNA, bt_hi_lna_rx);
}

/*
 * _set_rf_trx_para: Wi-Fi/BT TX power and RX gain levels for a bound
 * link. rtw89 does nothing while no Wi-Fi link is bound.
 */
static void
rtwb_coex_set_rf_trx_para(struct rtwb_softc *sc)
{
	if (sc->sc_btc.dm.tdd_bind.wl_link_mode == BTC_WLINK_NOLINK)
		return;

	printf("%s: coex rf trx para not ported\n", DEVNAME(sc));
}

/* _set_bt_rx_scan_pri */
static void
rtwb_coex_set_bt_rx_scan_pri(struct rtwb_softc *sc)
{
	rtwb_coex_write_scbd(sc, BTC_WSCB_RXSCAN_PRI,
	    sc->sc_btc.bt0.scan_rx_low_pri);
}

/*
 * _action_common. _update_zb_coex_tbl needs BTC_WA_HFP_ZB, which the
 * 8852B doesn't set. _set_phl_bt_slot_req only informs MCC scheduling,
 * which rtwb doesn't do.
 */
static void
rtwb_coex_action_common(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_dm *dm = &btc->dm;

	rtwb_coex_wl_req_mac(sc, wl->role_info.pta_req_band);
	rtwb_coex_set_btg_ctrl(sc);
	rtwb_coex_set_wl_preagc_ctrl(sc);
	rtwb_coex_set_wl_tx_limit(sc);
	rtwb_coex_set_bt_afh_info(sc);
	rtwb_coex_set_bt_rx_agc(sc);
	rtwb_coex_set_rf_trx_para(sc);
	rtwb_coex_set_bt_rx_scan_pri(sc);
	rtwb_coex_set_fw_report_map(sc);

	if (dm->run_reason == BTC_RSN_NTFY_INIT ||
	    dm->run_reason == BTC_RSN_NTFY_RADIO_STATE ||
	    dm->run_reason == BTC_RSN_NTFY_POWEROFF)
		rtwb_coex_fw_set_drv_info(sc, CXDRVINFO_ROLE);

	rtwb_coex_send_w2bscbd(sc, 0);

	dm->tdma_instant_excute = 0;
	dm->lps_ctrl_change = 0;
	wl->role_info.link_mode_chg = 0;
}

/*
 * Actions (coex.c _action_*).
 */

/* _action_wl_init */
static void
rtwb_coex_action_wl_init(struct rtwb_softc *sc)
{
	rtwb_coex_set_ant(sc, FC_EXEC, BTC_PHY_ALL, BTC_ANT_WINIT);
	rtwb_coex_set_policy(sc, BTC_CXP_OFF_BT, BTC_ACT_WL_INIT);
}

/* _action_bt_off */
static void
rtwb_coex_action_bt_off(struct rtwb_softc *sc)
{
	rtwb_coex_set_ant(sc, FC_EXEC, BTC_PHY_ALL, BTC_ANT_WONLY);
	rtwb_coex_set_policy(sc, BTC_CXP_OFF_BT, BTC_ACT_BT_OFF);
}

/* _action_wl_off (no second BT: bt1.whql_test is never set) */
static void
rtwb_coex_action_wl_off(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_dm *dm = &btc->dm;

	if (wl->rf_off || dm->bt_only)
		rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_WOFF);
	else if (wl->lps == BTC_LPS_RF_ON || btc->bt0.whql_test)
		rtwb_coex_set_ant(sc, FC_EXEC, BTC_PHY_ALL, BTC_ANT_PTA);

	if (dm->out_of_band)
		rtwb_coex_set_policy(sc, BTC_CXP_OFF_EQ0, BTC_ACT_WL_OFF);
	else if (btc->bt0.whql_test)
		rtwb_coex_set_policy(sc, BTC_CXP_OFFB_BWB4, BTC_ACT_WL_OFF);
	else
		rtwb_coex_set_policy(sc, BTC_CXP_OFF_BT, BTC_ACT_WL_OFF);
}

/* _action_wl_rfk */
static void
rtwb_coex_action_wl_rfk(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	if (btc->wl.rfk_info.state != BTC_WRFK_START)
		return;

	btc->dm.tdma_instant_excute = 1;

	/* rtw89 also tests the state for ONESHOT_START here, never true. */
	if (btc->ant_type == BTC_ANT_SHARED) {
		rtwb_coex_set_ant(sc, FC_EXEC, BTC_PHY_ALL, BTC_ANT_WRFK2);
		rtwb_coex_set_policy(sc, BTC_CXP_OFF_WL2, BTC_ACT_WL_RFK);
	} else {
		rtwb_coex_set_ant(sc, FC_EXEC, BTC_PHY_ALL, BTC_ANT_WRFK);
		rtwb_coex_set_policy(sc, BTC_CXP_OFF_WL, BTC_ACT_WL_RFK);
	}
}

/*
 * _run_coex. The freerun, Wi-Fi-only, WHQL, scan and link actions are not
 * ported yet: they need Wi-Fi role state or BT reports.
 */
static void
rtwb_coex_run(struct rtwb_softc *sc, uint8_t reason)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_dm *dm = &btc->dm;

	dm->run_reason = reason;

	if (!wl->init_ok)
		return;

	if (wl->rf_off_pre == wl->rf_off && wl->lps_pre == wl->lps &&
	    !dm->lps_ctrl_change && !dm->lps_ctrl_scbd) {
		if (reason == BTC_RSN_NTFY_POWEROFF ||
		    reason == BTC_RSN_NTFY_RADIO_STATE)
			return;
		if (wl->rf_off == 1 || wl->lps == BTC_LPS_RF_OFF)
			return;
	}

	/* _update_run_ctrl_info only sends with fcxctrl >= 9. */

	if (reason == BTC_RSN_NTFY_INIT || reason == BTC_RSN_NTFY_RADIO_STATE)
		rtwb_coex_update_bt_scbd(sc);

	dm->freerun = 0;
	dm->fddt_train = BTC_FDDT_DISABLE;
	btc->bt0.scan_rx_low_pri = 0;

	rtwb_coex_set_coex_binding(sc);
	dm->freerun_chk = rtwb_coex_check_freerun(sc);

	if (btc->ctrl.always_freerun || dm->wl_only) {
		printf("%s: coex action (freerun/wl only) not ported\n",
		    DEVNAME(sc));
		return;
	}

	if (wl->rf_off || dm->bt_only || wl->lps)
		rtwb_coex_action_wl_off(sc);
	else if (reason == BTC_RSN_NTFY_INIT)
		rtwb_coex_action_wl_init(sc);
	else if (!btc->bt0.enable_now)	/* no external SoC: func_type 0 */
		rtwb_coex_action_bt_off(sc);
	else if (btc->bt0.whql_test) {
		printf("%s: coex action (bt whql) not ported\n", DEVNAME(sc));
		return;
	} else if (wl->rfk_info.state != BTC_WRFK_STOP)
		rtwb_coex_action_wl_rfk(sc);
	else {
		printf("%s: coex action (scan/link) not ported\n",
		    DEVNAME(sc));
		return;
	}

	rtwb_coex_action_common(sc);
}

/*
 * Notifications from the rest of the driver.
 */

/* rtw89_btc_init: _reset_btc_var(BTC_RESET_ALL), then init_ok. */
void
rtwb_coex_init(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	memset(btc, 0, sizeof(*btc));

	btc->dm.tdma_now = rtwb_btc_tdma_off;
	btc->dm.tdma = rtwb_btc_tdma_off;
	memcpy(btc->dm.slot_now, rtwb_btc_s_def, sizeof(btc->dm.slot_now));
	memcpy(btc->dm.slot, rtwb_btc_s_def, sizeof(btc->dm.slot));
	btc->dm.wl_tx_limit.tx_time = BTC_MAX_TX_TIME_DEF;
	btc->dm.wl_tx_limit.tx_retry = BTC_MAX_TX_RETRY_DEF;
	btc->dm.wl_pre_agc_rb = BTC_PREAGC_NOTFOUND;
	btc->mdinfo.ant.isolation = RTW89_BTC_DEFAULT_ANISO;

	btc->dm.run_reason = BTC_RSN_NONE;
	btc->dm.run_action = BTC_ACT_NONE;
	btc->wl.init_ok = 1;
}

/*
 * _set_wl_tx_power without the TRX info H2C (fcxtrx 0). rtw89 calls it
 * with phy_map RTW89_PHY_0, which is 0, so the level never changes and
 * nothing is written.
 */
static void
rtwb_coex_set_wl_tx_power(struct rtwb_softc *sc, uint32_t level,
    uint8_t phy_map)
{
	struct rtwb_btc_dm *dm = &sc->sc_btc.dm;
	int level_chg = 0;

	if (phy_map & BIT(RTW89_PHY_0))
		level_chg = dm->wl_tx_power[RTW89_PHY_0] != level;
	if (phy_map & BIT(RTW89_PHY_1))
		level_chg |= dm->wl_tx_power[RTW89_PHY_1] != level;
	if (!level_chg)
		return;

	printf("%s: coex wl tx power not ported\n", DEVNAME(sc));
}

/* _set_init_info, as called from rtw89_btc_ntfy_init */
static void
rtwb_coex_set_init_info(struct rtwb_softc *sc)
{
	rtwb_coex_fw_set_drv_info(sc, CXDRVINFO_INIT);
	rtwb_coex_fw_set_drv_info(sc, CXDRVINFO_CTRL);
	rtwb_coex_fw_set_slots(sc);
	rtwb_coex_fw_set_monreg(sc);
	/* _set_ext_interface needs fcxgpiodbg >= 7. */
	rtwb_coex_set_wl_tx_power(sc, RTW89_BTC_WL_DEF_TX_PWR, RTW89_PHY_0);
}

/* rtw89_btc_ntfy_init */
void
rtwb_coex_ntfy_init(struct rtwb_softc *sc, uint8_t mode)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	uint32_t fw_ver;

	fw_ver = RTW89_FW_VER_CODE(sc->sc_fw.ver[0], sc->sc_fw.ver[1],
	    sc->sc_fw.ver[2], sc->sc_fw.ver[3]);
	if (fw_ver < RTWB_BTC_FW_MIN || fw_ver >= RTWB_BTC_FW_NEXT) {
		printf("%s: coex formats for firmware %u.%u.%u not ported\n",
		    DEVNAME(sc), sc->sc_fw.ver[0], sc->sc_fw.ver[1],
		    sc->sc_fw.ver[2]);
		return;
	}

	wl->coex_mode = mode;
	dm->wl_only = mode == BTC_MODE_WL;
	dm->bt_only = mode == BTC_MODE_BT;
	wl->rf_off = mode == BTC_MODE_WLOFF;
	btc->ctrl.always_freerun = mode == BTC_MODE_COTX;

	if (!wl->init_ok)
		return;

	btc->bt0.enable_now = 1;
	btc->bt0.run_patch_code = 1;

	rtwb_coex_set_rfe(sc);
	if (btc->ant_type != BTC_ANT_SHARED) {
		/* RFE types with three antennas */
		printf("%s: dedicated-antenna coex not ported\n",
		    DEVNAME(sc));
		wl->init_ok = 0;
		return;
	}
	rtwb_coex_init_cfg(sc);

	rtwb_coex_write_scbd(sc,
	    BTC_WSCB_ACTIVE | BTC_WSCB_ON | BTC_WSCB_BTLOG, 1);

	/*
	 * Wi-Fi still owns the PTA, as left by an earlier run. rtw89 only
	 * records this in dm->error, which nothing but debugfs reads.
	 */
	if (rtwb_mac_get_ctrl_path(sc))
		DPRINTF(("%s: coex PTA owner warning\n", DEVNAME(sc)));

	rtwb_coex_set_init_info(sc);
	rtwb_coex_set_wl_tx_power(sc, RTW89_BTC_WL_DEF_TX_PWR, RTW89_PHY_0);
	rtwb_coex_fw_set_monreg(sc);
	rtwb_coex_fw_set_slots(sc);
	rtwb_coex_fw_set_drv_info(sc, CXDRVINFO_INIT);
	rtwb_coex_fw_set_drv_info(sc, CXDRVINFO_CTRL);

	rtwb_coex_run(sc, BTC_RSN_NTFY_INIT);
}

/* rtw89_btc_ntfy_radio_state */
void
rtwb_coex_ntfy_radio_state(struct rtwb_softc *sc, int rf_state)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;

	switch (rf_state) {
	case BTC_RFCTRL_WL_OFF:
		wl->rf_off = 1;
		wl->lps = BTC_LPS_OFF;
		break;
	case BTC_RFCTRL_FW_CTRL:
		wl->rf_off = 0;
		wl->lps = BTC_LPS_RF_OFF;
		break;
	case BTC_RFCTRL_LPS_WL_ON:	/* LPS-Protocol (RFon) */
		wl->rf_off = 0;
		wl->lps = BTC_LPS_RF_ON;
		break;
	case BTC_RFCTRL_WL_ON:
	default:
		wl->rf_off = 0;
		wl->lps = BTC_LPS_OFF;
		break;
	}

	if (rf_state == BTC_RFCTRL_WL_ON) {
		rtwb_coex_write_scbd(sc,
		    BTC_WSCB_ACTIVE | BTC_WSCB_ON | BTC_WSCB_BTLOG, 1);
		rtwb_coex_init_cfg(sc);
	} else if (rf_state == BTC_RFCTRL_WL_OFF)
		rtwb_coex_write_scbd(sc, BTC_WSCB_ALL, 0);
	else
		rtwb_coex_write_scbd(sc, BTC_WSCB_ACTIVE, 0);

	btc->dm.tdma_instant_excute = 1;

	rtwb_coex_run(sc, BTC_RSN_NTFY_RADIO_STATE);
	wl->rf_off_pre = wl->rf_off;
	wl->lps_pre = wl->lps;
}

/* rtw89_btc_ntfy_poweroff */
void
rtwb_coex_ntfy_poweroff(struct rtwb_softc *sc)
{
	struct rtwb_btc_wl_info *wl = &sc->sc_btc.wl;

	wl->rf_off = 1;
	wl->lps = BTC_LPS_OFF;

	rtwb_coex_write_scbd(sc, BTC_WSCB_ALL, 0);
	rtwb_coex_run(sc, BTC_RSN_NTFY_POWEROFF);

	wl->rf_off_pre = wl->rf_off;
}

/*
 * rtw89_btc_c2h_handle: coex reports from the firmware (BT state, BT
 * scoreboard, coex run info). rtw89 updates its BT view from them and
 * reruns _run_coex(); for now they are only counted and logged, so the
 * BT side keeps looking off (see the comment at the top of this file).
 */
void
rtwb_coex_c2h_handle(struct rtwb_softc *sc, const uint8_t *buf,
    uint32_t len, uint8_t class, uint8_t func)
{
	if (len < RTW89_C2H_HEADER_LEN || class != BTFC_FW_EVENT)
		return;
	buf += RTW89_C2H_HEADER_LEN;
	len -= RTW89_C2H_HEADER_LEN;

	if ((func & ~BT_C2H_FUNC_BT2ND) == BTF_EVNT_BT_SCBD && len >= 4)
		DPRINTF(("%s: coex C2H: BT%d scoreboard 0x%08x\n",
		    DEVNAME(sc), (func & BT_C2H_FUNC_BT2ND) ? 2 : 1,
		    buf[0] | (buf[1] << 8) | (buf[2] << 16) |
		    ((uint32_t)buf[3] << 24)));
	else
		DPRINTF(("%s: coex C2H: BT%d func %u len %u\n", DEVNAME(sc),
		    (func & BT_C2H_FUNC_BT2ND) ? 2 : 1,
		    func & ~BT_C2H_FUNC_BT2ND, len));
}

/*
 * _ntfy_wl_rfk, as driven by rtw89_btc_ntfy_wl_rfk. rtw89 polls it until
 * it allows the calibration; START and STOP always allow it, and the
 * ONESHOT states return before touching coex for all but RX DCK.
 */
void
rtwb_coex_ntfy_wl_rfk(struct rtwb_softc *sc, uint8_t phy_map, uint8_t type,
    uint8_t state)
{
	struct rtwb_btc_wl_info *wl = &sc->sc_btc.wl;

	wl->rfk_info.type = type;
	wl->rfk_info.path_map = FIELD_GET(BTC_RFK_PATH_MAP, phy_map);
	wl->rfk_info.phy_map = FIELD_GET(BTC_RFK_PHY_MAP, phy_map);
	wl->rfk_info.band = FIELD_GET(BTC_RFK_BAND_MAP, phy_map);

	switch (state) {
	case BTC_WRFK_START:
		wl->rfk_info.state = BTC_WRFK_START;
		rtwb_coex_write_scbd(sc, BTC_WSCB_WLRFK, 1);
		break;
	case BTC_WRFK_ONESHOT_START:
	case BTC_WRFK_ONESHOT_STOP:
		/* RX DCK one-shots fall out of rtw89's switch unallowed. */
		return;
	case BTC_WRFK_STOP:
		wl->rfk_info.state = BTC_WRFK_STOP;
		rtwb_coex_write_scbd(sc, BTC_WSCB_WLRFK, 0);
		break;
	default:
		return;
	}

	/*
	 * rtw89 also arms coex_rfk_chk_work at START, a watchdog for an RFK
	 * that never stops; START and STOP are always paired here.
	 */
	rtwb_coex_run(sc, BTC_RSN_NTFY_WL_RFK);
}

/*
 * rtw89_btc_ntfy_switch_band. Without DBCC this only counts and reruns
 * the coex mechanism.
 */
void
rtwb_coex_ntfy_switch_band(struct rtwb_softc *sc, uint8_t band)
{
	rtwb_coex_run(sc, BTC_RSN_NTFY_SWBAND);
}

/*
 * rtw89_btc_ntfy_role_info and _ntfy_role_info for the states of an
 * interface without a link: BTC_ROLE_START and BTC_ROLE_STOP record the
 * role and return without running coex.
 */
void
rtwb_coex_ntfy_role_info(struct rtwb_softc *sc, uint8_t state)
{
	const struct rtwb_vif *vif = &sc->sc_vif;
	const struct rtwb_chan *chan = &sc->sc_chan;
	struct rtwb_btc_wl_link_info *r;

	if (vif->wifi_role >= RTW89_WIFI_ROLE_MLME_MAX ||
	    vif->port >= nitems(sc->sc_btc.wl.rlink_info))
		return;
	if (state != BTC_ROLE_START && state != BTC_ROLE_STOP)
		return;

	r = &sc->sc_btc.wl.rlink_info[vif->port];
	memset(r, 0, sizeof(*r));
	r->role = vif->wifi_role;
	r->phy = vif->phy_idx;
	r->pid = vif->port;
	r->band = chan->band_type;
	r->ch = chan->channel;
	r->bw = chan->band_width;
	r->connected = MLME_NO_LINK;
	r->active = state == BTC_ROLE_START;
}

/* rtw89_btc_ntfy_conn_rfk */
void
rtwb_coex_ntfy_conn_rfk(struct rtwb_softc *sc, int state)
{
	sc->sc_btc.wl.rfk_info.con_rfk = state;
}

/*
 * rtw89_btc_ntfy_preserve_bt_time: give BT airtime between calibrations
 * while it streams A2DP. rtw89 also learns of A2DP from BT info reports,
 * which are not parsed here; the scoreboard bit is the same state.
 */
void
rtwb_coex_ntfy_preserve_bt_time(struct rtwb_softc *sc, uint32_t ms)
{
	if (!sc->sc_btc.bt0.a2dp_exist)
		return;
	delay(ms * 1000);
}

/* rtw89_btc_phymap */
uint8_t
rtwb_coex_phymap(struct rtwb_softc *sc, int phy_idx, uint8_t paths)
{
	return FIELD_PREP(BTC_RFK_PATH_MAP, paths) |
	    FIELD_PREP(BTC_RFK_PHY_MAP, BIT(phy_idx)) |
	    FIELD_PREP(BTC_RFK_BAND_MAP, sc->sc_chan.band_type);
}
