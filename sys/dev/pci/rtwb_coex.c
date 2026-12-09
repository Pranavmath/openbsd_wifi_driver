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
 * The BT side is learned from the firmware's BT reports (scoreboard, BT
 * info and coex reports, rtw89_btc_c2h_handle), the Wi-Fi side from the
 * driver's notifications (init, radio state, calibrations, scans, roles
 * and station connection, traffic and RSSI, and the EAPOL, DHCP and ICMP
 * frames sent and the keys installed).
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

/* RTW89_COEX_ACT1_WORK_PERIOD, in seconds */
#define RTWB_COEX_ACT1_WORK_PERIOD	1

/* MAC_AX_DFLT_TX_TIME of __rtw89_mac_set_tx_time */
#define RTWB_MAC_AX_DFLT_TX_TIME	5280

/* fw.c H2C_CMC_TBL_LEN */
#define RTWB_H2C_CMC_TBL_LEN	68

/* fw.c H2C_LEN_CXDRV*, with sizeof(struct rtw89_h2c_cxhdr) = 2 */
#define RTWB_CXDRVHDR_LEN	2
#define RTWB_CXDRVINFO_CTRL_LEN	(4 + RTWB_CXDRVHDR_LEN)
#define RTWB_CXDRVINFO_ROLE_DBCC_LEN 12
#define RTWB_CXDRVINFO_ROLE_SIZE_V2(max_role_num) \
	(4 + 8 * (max_role_num) + RTWB_CXDRVINFO_ROLE_DBCC_LEN + \
	 RTWB_CXDRVHDR_LEN)
#define RTWB_CXDRVINFO_PORT_DATA_OFFSET	4

/* t_def: TDMA parameters by type. */
static const struct rtwb_btc_fbtc_tdma rtwb_btc_t_def[] = {
	[CXTD_OFF]	= { CXTDMA_OFF,    CXFLC_OFF, CXTPS_OFF, 0, 0, 0, 0, 0 },
	[CXTD_OFF_B2]	= { CXTDMA_OFF,    CXFLC_OFF, CXTPS_OFF, 0, 0, 1, 0, 0 },
	[CXTD_OFF_EXT]	= { CXTDMA_OFF,    CXFLC_OFF, CXTPS_OFF, 0, 0, 2, 0, 0 },
	[CXTD_FIX]	= { CXTDMA_FIX,    CXFLC_OFF, CXTPS_OFF, 0, 0, 0, 0, 0 },
	[CXTD_PFIX]	= { CXTDMA_FIX,  CXFLC_NULLP,  CXTPS_ON, 0, 5, 0, 0, 0 },
	[CXTD_AUTO]	= { CXTDMA_AUTO,   CXFLC_OFF, CXTPS_OFF, 0, 0, 0, 0, 0 },
	[CXTD_PAUTO]	= { CXTDMA_AUTO, CXFLC_NULLP,  CXTPS_ON, 0, 5, 0, 0, 0 },
	[CXTD_AUTO2]	= { CXTDMA_AUTO2,  CXFLC_OFF, CXTPS_OFF, 0, 0, 0, 0, 0 },
	[CXTD_PAUTO2]	= { CXTDMA_AUTO2, CXFLC_NULLP, CXTPS_ON, 0, 5, 0, 0, 0 }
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

/* __rtw8852bx_btc_wl_s1_standby */
static void
rtwb_coex_wl_s1_standby(struct rtwb_softc *sc, int state)
{
	rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_LUTWE, RFREG_MASK, 0x80000);
	rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_LUTWA, RFREG_MASK, 0x1);
	rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_LUTWD1, RFREG_MASK, 0x31);

	/* set WL standby = Rx for GNT_BT_Tx = 1->0 settle issue */
	if (state)
		rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_LUTWD0, RFREG_MASK,
		    0x179);
	else
		rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_LUTWD0, RFREG_MASK,
		    0x20);

	rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_LUTWE, RFREG_MASK, 0x0);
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
	case CXDRVINFO_SCAN:
		/* rtw89 has no case for it: nothing is sent. */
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
 * _set_fw_report_map. Only BT0 exists (no dual BT).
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
	if (bt0->link_info.link_cnt_now)
		rpt_map |= bitmap;
	else
		rpt_map &= ~bitmap;

	bitmap = rtwb_coex_fw_rpt_ver(RPT_EN_BT_DEVICE_INFO);
	if (bt0->link_info.a2dp_exist && bt0->link_info.a2dp_play_latency)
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
	else if (bt0->link_info.a2dp_exist || bt0->link_info.hfp_exist ||
	    bt0->link_info.pan_exist)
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
 * value the firmware last reported. Like rtw89, the reset on BT enable
 * also clears the stored value; the state derived from it stays.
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
		bt->enable_now = 1;
		bt->rf_band_map = BIT(RTW89_BAND_2G);
		bt->link_weight[BTC_BT_B2G] = 5;	/* no-profile */
	}
	bt->enable_last = bt->enable_now;

	bt->mbx_avl = (val & BTC_BSCB_ACT) != 0;
	bt->whql_test = (val & BTC_BSCB_WHQL) != 0;
	bt->btg_type = (val & BTC_BSCB_BT_S1) ? BTC_BT_BTG : BTC_BT_ALONE;
	bt->link_info.a2dp_exist = (val & BTC_BSCB_A2DP_ACT) != 0;
	bt->link_info.pan_exist = (val & BTC_BSCB_PAN_ACT) != 0;
	bt->link_info.hfp_exist = (val & BTC_BSCB_HFP_ACT) != 0;
	bt->lna_constrain = 4 + ((val & BTC_BSCB_BT_LNAB0) != 0) +
	    ((val & BTC_BSCB_BT_LNAB1) != 0) * 2;
	bt->hi_lna_rx = (val & BTC_BSCB_BT_HILNA) != 0;
	bt->link_info.connect = (val & BTC_BSCB_BT_CONNECT) != 0;
	bt->run_patch_code = (val & BTC_BSCB_PATCH_CODE) != 0;
	bt->scbd = val;

	rtwb_coex_update_bt_ctrl_lps(sc);
}

/*
 * btc_scanning_map: the Wi-Fi states coex handles like a scan. Of the
 * others in the map, rtw89 never sets roaming and handshake.
 */
static int
rtwb_coex_wl_scanning(const struct rtwb_btc_wl_info *wl)
{
	return wl->scan || wl->transacting || wl->_4way || wl->dhcp;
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

/* _slot_set */
static void
rtwb_coex_slot_set(struct rtwb_softc *sc, int sid, uint16_t dur,
    uint32_t tbl, uint16_t type)
{
	struct rtwb_btc_fbtc_slot *slot = &sc->sc_btc.dm.slot[sid];

	slot->dur = dur;
	slot->cxtbl = tbl;
	slot->cxtype = type;
}

/* _slot_set_tbl */
static void
rtwb_coex_slot_set_tbl(struct rtwb_softc *sc, int sid, uint32_t tbl)
{
	sc->sc_btc.dm.slot[sid].cxtbl = tbl;
}

/* The W1 (isolated) and B1 (mixed) slots of the TDMA policies. */
static void
rtwb_coex_slot_set_w1b1(struct rtwb_softc *sc, uint16_t w1_dur,
    uint32_t w1_tbl, uint16_t b1_dur, uint32_t b1_tbl)
{
	rtwb_coex_slot_set(sc, CXST_W1, w1_dur, w1_tbl, SLOT_ISO);
	rtwb_coex_slot_set(sc, CXST_B1, b1_dur, b1_tbl, SLOT_MIX);
}

/* The W1, B1 (BTC_B1_MAX) and B4 slots of the Auto-Slot2 policies. */
static void
rtwb_coex_slot_set_auto2(struct rtwb_softc *sc, uint16_t w1_dur,
    uint32_t w1_tbl, uint32_t b1_tbl, uint16_t b4_dur, uint32_t b4_tbl)
{
	rtwb_coex_slot_set_w1b1(sc, w1_dur, w1_tbl, BTC_B1_MAX, b1_tbl);
	rtwb_coex_slot_set(sc, CXST_B4, b4_dur, b4_tbl, SLOT_MIX);
}

/*
 * rtw89_btc_set_policy_v1. The beacon-protect E-slot null-TX roles
 * (eslot_ctrl) and the leak slot (leak_ap) are only set up for LE audio
 * broadcast and for NULL-AP reports in newer report formats, neither of
 * which this firmware's coex version produces. The slot sync error flag
 * comes from slot reports, which are never enabled, and cli_h2c_cmd from
 * debugfs.
 */
static void
rtwb_coex_set_policy_v1(struct rtwb_softc *sc, uint16_t policy_type)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_bt_link_info *b = &btc->bt0.link_info;
	struct rtwb_btc_fbtc_slot *s = dm->slot;
	const struct rtwb_btc_fbtc_slot *s_def = rtwb_btc_s_def;
	const uint32_t *cxtbl = rtwb_btc_cxtbl;
	uint32_t tbl_w1, tbl_b1, tbl_b4;
	uint16_t dur_1 = 0, dur_2;
	int tdma_on = 0;
	uint8_t type;

	if (wl->lps) {
		s[CXST_E2G] = s_def[CXST_E2G];
		s[CXST_E5G] = s_def[CXST_E5G];
		s[CXST_EBT] = s_def[CXST_EBT];
	}

	type = FIELD_GET(BTC_CXP_MASK, policy_type);

	if (btc->ant_type == BTC_ANT_SHARED) {
		if (wl->_4way)
			tbl_w1 = cxtbl[1];
		else if (b->hid_exist && b->hid_type == BTC_HID_218)
			tbl_w1 = cxtbl[7]; /* Ack/BA no break bt Hi-Pri-rx */
		else
			tbl_w1 = cxtbl[8];

		if (b->hid_exist && b->hid_type == BTC_HID_218) {
			tbl_b1 = cxtbl[4]; /* Ack/BA no break bt Hi-Pri-rx */
			tbl_b4 = cxtbl[4];
		} else {
			tbl_b1 = cxtbl[2];
			tbl_b4 = cxtbl[2];
		}
	} else {
		tbl_b1 = cxtbl[17];
		tbl_b4 = cxtbl[17];

		if (wl->bg_mode)
			tbl_w1 = cxtbl[8];
		else if ((wl->traffic_dir & BIT(RTW89_TFC_UL)) &&
		    b->hid_exist)
			tbl_w1 = cxtbl[19];
		else
			tbl_w1 = cxtbl[16];
	}

	switch (type) {
	case BTC_CXP_USERDEF0:
		btc->update_policy_force = 1;
		dm->tdma = rtwb_btc_t_def[CXTD_OFF];
		s[CXST_OFF] = s_def[CXST_OFF];
		rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[2]);
		break;
	case BTC_CXP_OFF: /* TDMA off */
		tdma_on = 0;
		dm->tdma = rtwb_btc_t_def[CXTD_OFF];
		s[CXST_OFF] = s_def[CXST_OFF];

		switch (policy_type) {
		case BTC_CXP_OFF_BT:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[2]);
			break;
		case BTC_CXP_OFF_WL:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[1]);
			break;
		case BTC_CXP_OFF_WL2:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[1]);
			s[CXST_OFF].cxtype = SLOT_ISO;
			break;
		case BTC_CXP_OFF_EQ0:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[0]);
			s[CXST_OFF].cxtype = SLOT_ISO;
			break;
		case BTC_CXP_OFF_EQ1:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[16]);
			break;
		case BTC_CXP_OFF_EQ2:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[0]);
			break;
		case BTC_CXP_OFF_EQ3:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[24]);
			break;
		case BTC_CXP_OFF_EQ4:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[26]);
			break;
		case BTC_CXP_OFF_EQ5:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[27]);
			break;
		case BTC_CXP_OFF_BWB0:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[5]);
			break;
		case BTC_CXP_OFF_BWB1:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[8]);
			break;
		case BTC_CXP_OFF_BWB2:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[7]);
			break;
		case BTC_CXP_OFF_BWB3:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[6]);
			break;
		default:
			break;
		}
		break;
	case BTC_CXP_OFFB: /* TDMA off + beacon protect */
		tdma_on = 0;
		dm->tdma = rtwb_btc_t_def[CXTD_OFF_B2];
		s[CXST_OFF] = s_def[CXST_OFF];
		rtwb_coex_slot_set(sc, CXST_B2, 10, cxtbl[1], SLOT_ISO);

		switch (policy_type) {
		case BTC_CXP_OFFB_BWB0:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[5]);
			break;
		case BTC_CXP_OFFB_BWB1:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[8]);
			break;
		case BTC_CXP_OFFB_BWB2:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[7]);
			break;
		case BTC_CXP_OFFB_BWB3:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[6]);
			break;
		case BTC_CXP_OFFB_BWB4:
			rtwb_coex_slot_set_tbl(sc, CXST_OFF, cxtbl[2]);
			break;
		}
		break;
	case BTC_CXP_OFFE: /* TDMA off + beacon protect + Ext_control */
		tdma_on = 1;
		dm->tdma = rtwb_btc_t_def[CXTD_OFF_EXT];

		/* To avoid wl-s0 tx break by hid/hfp tx */
		if (b->hid_exist || b->hfp_exist)
			tbl_w1 = cxtbl[16];

		dur_2 = dm->e2g_slot_limit;

		switch (policy_type) {
		case BTC_CXP_OFFE_2GBWISOB: /* for normal-case */
			rtwb_coex_slot_set(sc, CXST_E2G, dur_1, tbl_w1,
			    SLOT_ISO);
			s[CXST_EBT] = s_def[CXST_EBT];
			s[CXST_EBT].dur = dur_2;
			break;
		case BTC_CXP_OFFE_2GISOB: /* for bt no-link */
			rtwb_coex_slot_set(sc, CXST_E2G, dur_1, cxtbl[1],
			    SLOT_ISO);
			s[CXST_EBT] = s_def[CXST_EBT];
			s[CXST_EBT].dur = dur_2;
			break;
		case BTC_CXP_OFFE_DEF:
			s[CXST_E2G] = s_def[CXST_E2G];
			s[CXST_E5G] = s_def[CXST_E5G];
			s[CXST_EBT] = s_def[CXST_EBT];
			s[CXST_ENULL] = s_def[CXST_ENULL];
			s[CXST_EBT].dur = dur_2;
			break;
		case BTC_CXP_OFFE_DEF2:
			rtwb_coex_slot_set(sc, CXST_E2G, 20, cxtbl[1],
			    SLOT_ISO);
			s[CXST_E5G] = s_def[CXST_E5G];
			s[CXST_EBT] = s_def[CXST_EBT];
			s[CXST_ENULL] = s_def[CXST_ENULL];
			s[CXST_EBT].dur = dur_2;
			break;
		case BTC_CXP_OFFE_2GBWMIXB:
			if (b->a2dp_exist)
				rtwb_coex_slot_set(sc, CXST_E2G, dur_1,
				    cxtbl[2], SLOT_MIX);
			else
				rtwb_coex_slot_set(sc, CXST_E2G, dur_1,
				    tbl_w1, SLOT_MIX);
			/* rtw89 sets 40 ms, then overrides it with dur_2. */
			s[CXST_EBT] = s_def[CXST_EBT];
			s[CXST_EBT].dur = dur_2;
			break;
		case BTC_CXP_OFFE_WL: /* for 4-way */
			rtwb_coex_slot_set(sc, CXST_E2G, dur_1, cxtbl[1],
			    SLOT_MIX);
			rtwb_coex_slot_set(sc, CXST_EBT, dur_1, cxtbl[1],
			    SLOT_MIX);
			break;
		default:
			break;
		}
		s[CXST_E5G] = s_def[CXST_E5G];
		s[CXST_OFF] = s_def[CXST_OFF];
		break;
	case BTC_CXP_FIX: /* TDMA Fix-Slot */
		tdma_on = 1;
		dm->tdma = rtwb_btc_t_def[CXTD_FIX];

		switch (policy_type) {
		case BTC_CXP_FIX_TD3030:
			rtwb_coex_slot_set_w1b1(sc, 30, tbl_w1, 30, tbl_b1);
			break;
		case BTC_CXP_FIX_TD5050:
			rtwb_coex_slot_set_w1b1(sc, 50, tbl_w1, 50, tbl_b1);
			break;
		case BTC_CXP_FIX_TD2030:
			rtwb_coex_slot_set_w1b1(sc, 20, tbl_w1, 30, tbl_b1);
			break;
		case BTC_CXP_FIX_TD4010:
			rtwb_coex_slot_set_w1b1(sc, 40, tbl_w1, 10, tbl_b1);
			break;
		case BTC_CXP_FIX_TD4010ISO:
			rtwb_coex_slot_set_w1b1(sc, 40, cxtbl[1], 10, tbl_b1);
			break;
		case BTC_CXP_FIX_TD4010ISO_DL:
			rtwb_coex_slot_set(sc, CXST_W1, 40, cxtbl[25],
			    SLOT_ISO);
			rtwb_coex_slot_set(sc, CXST_B1, 10, cxtbl[25],
			    SLOT_ISO);
			break;
		case BTC_CXP_FIX_TD4010ISO_UL:
			rtwb_coex_slot_set_w1b1(sc, 40, cxtbl[20], 10,
			    cxtbl[25]);
			break;
		case BTC_CXP_FIX_TD7010:
			rtwb_coex_slot_set_w1b1(sc, 70, tbl_w1, 10, tbl_b1);
			break;
		case BTC_CXP_FIX_TD2060:
			rtwb_coex_slot_set_w1b1(sc, 20, tbl_w1, 60, tbl_b1);
			break;
		case BTC_CXP_FIX_TD3060:
			rtwb_coex_slot_set_w1b1(sc, 30, tbl_w1, 60, tbl_b1);
			break;
		case BTC_CXP_FIX_TD2080:
			rtwb_coex_slot_set_w1b1(sc, 20, tbl_w1, 80, tbl_b1);
			break;
		case BTC_CXP_FIX_TDW1B1: /* W1:B1 = user-define */
			rtwb_coex_slot_set_w1b1(sc, dm->slot_dur[CXST_W1],
			    tbl_w1, dm->slot_dur[CXST_B1], tbl_b1);
			break;
		default:
			break;
		}
		break;
	case BTC_CXP_PFIX: /* PS-TDMA Fix-Slot */
		tdma_on = 1;
		dm->tdma = rtwb_btc_t_def[CXTD_PFIX];

		switch (policy_type) {
		case BTC_CXP_PFIX_TD3030:
			rtwb_coex_slot_set_w1b1(sc, 30, tbl_w1, 30, tbl_b1);
			break;
		case BTC_CXP_PFIX_TD5050:
			rtwb_coex_slot_set_w1b1(sc, 50, tbl_w1, 50, tbl_b1);
			break;
		case BTC_CXP_PFIX_TD2030:
			rtwb_coex_slot_set_w1b1(sc, 20, tbl_w1, 30, tbl_b1);
			break;
		case BTC_CXP_PFIX_TD2060:
			rtwb_coex_slot_set_w1b1(sc, 20, tbl_w1, 60, tbl_b1);
			break;
		case BTC_CXP_PFIX_TD3070:
			rtwb_coex_slot_set_w1b1(sc, 30, tbl_w1, 60, tbl_b1);
			break;
		case BTC_CXP_PFIX_TD2080:
			rtwb_coex_slot_set_w1b1(sc, 20, tbl_w1, 80, tbl_b1);
			break;
		case BTC_CXP_PFIX_TDW1B1: /* W1:B1 = user-define */
			rtwb_coex_slot_set_w1b1(sc, dm->slot_dur[CXST_W1],
			    tbl_w1, dm->slot_dur[CXST_B1], tbl_b1);
			break;
		default:
			break;
		}
		break;
	case BTC_CXP_AUTO: /* TDMA Auto-Slot */
		tdma_on = 1;
		dm->tdma = rtwb_btc_t_def[CXTD_AUTO];

		switch (policy_type) {
		case BTC_CXP_AUTO_TD50B1:
			rtwb_coex_slot_set_w1b1(sc, 50, tbl_w1, BTC_B1_MAX,
			    tbl_b1);
			break;
		case BTC_CXP_AUTO_TD60B1:
			rtwb_coex_slot_set_w1b1(sc, 60, tbl_w1, BTC_B1_MAX,
			    tbl_b1);
			break;
		case BTC_CXP_AUTO_TD20B1:
			rtwb_coex_slot_set_w1b1(sc, 20, tbl_w1, BTC_B1_MAX,
			    tbl_b1);
			break;
		case BTC_CXP_AUTO_TDW1B1: /* W1:B1 = user-define */
			rtwb_coex_slot_set_w1b1(sc, dm->slot_dur[CXST_W1],
			    tbl_w1, dm->slot_dur[CXST_B1], tbl_b1);
			break;
		default:
			break;
		}
		break;
	case BTC_CXP_PAUTO: /* PS-TDMA Auto-Slot */
		tdma_on = 1;
		dm->tdma = rtwb_btc_t_def[CXTD_PAUTO];

		switch (policy_type) {
		case BTC_CXP_PAUTO_TD50B1:
			rtwb_coex_slot_set_w1b1(sc, 50, tbl_w1, BTC_B1_MAX,
			    tbl_b1);
			break;
		case BTC_CXP_PAUTO_TD60B1:
			rtwb_coex_slot_set_w1b1(sc, 60, tbl_w1, BTC_B1_MAX,
			    tbl_b1);
			break;
		case BTC_CXP_PAUTO_TD20B1:
			rtwb_coex_slot_set_w1b1(sc, 20, tbl_w1, BTC_B1_MAX,
			    tbl_b1);
			break;
		case BTC_CXP_PAUTO_TDW1B1:
			rtwb_coex_slot_set_w1b1(sc, dm->slot_dur[CXST_W1],
			    tbl_w1, dm->slot_dur[CXST_B1], tbl_b1);
			break;
		default:
			break;
		}
		break;
	case BTC_CXP_AUTO2: /* TDMA Auto-Slot2 */
		tdma_on = 1;
		dm->tdma = rtwb_btc_t_def[CXTD_AUTO2];

		switch (policy_type) {
		case BTC_CXP_AUTO2_TD3050:
			rtwb_coex_slot_set_auto2(sc, 30, tbl_w1, tbl_b1, 50,
			    tbl_b4);
			break;
		case BTC_CXP_AUTO2_TD3070:
			rtwb_coex_slot_set_auto2(sc, 30, tbl_w1, tbl_b1, 70,
			    tbl_b4);
			break;
		case BTC_CXP_AUTO2_TD5050:
			rtwb_coex_slot_set_auto2(sc, 50, tbl_w1, tbl_b1, 50,
			    tbl_b4);
			break;
		case BTC_CXP_AUTO2_TD6060:
			rtwb_coex_slot_set_auto2(sc, 60, tbl_w1, tbl_b1, 60,
			    tbl_b4);
			break;
		case BTC_CXP_AUTO2_TD2080:
			rtwb_coex_slot_set_auto2(sc, 20, tbl_w1, tbl_b1, 80,
			    tbl_b4);
			break;
		case BTC_CXP_AUTO2_TDW1B4: /* W1:B1 = user-define */
			rtwb_coex_slot_set_w1b1(sc, dm->slot_dur[CXST_W1],
			    tbl_w1, dm->slot_dur[CXST_B1], tbl_b1);
			rtwb_coex_slot_set(sc, CXST_B4, dm->slot_dur[CXST_B4],
			    tbl_b4, SLOT_MIX);
			break;
		default:
			break;
		}
		break;
	case BTC_CXP_PAUTO2: /* PS-TDMA Auto-Slot2 */
		tdma_on = 1;
		dm->tdma = rtwb_btc_t_def[CXTD_PAUTO2];

		switch (policy_type) {
		case BTC_CXP_PAUTO2_TD3050:
			rtwb_coex_slot_set_auto2(sc, 30, tbl_w1, tbl_b1, 50,
			    tbl_b4);
			break;
		case BTC_CXP_PAUTO2_TD3070:
			rtwb_coex_slot_set_auto2(sc, 30, tbl_w1, tbl_b1, 70,
			    tbl_b4);
			break;
		case BTC_CXP_PAUTO2_TD5050:
			rtwb_coex_slot_set_auto2(sc, 50, tbl_w1, tbl_b1, 50,
			    tbl_b4);
			break;
		case BTC_CXP_PAUTO2_TD6060:
			rtwb_coex_slot_set_auto2(sc, 60, tbl_w1, tbl_b1, 60,
			    tbl_b4);
			break;
		case BTC_CXP_PAUTO2_TD2080:
			rtwb_coex_slot_set_auto2(sc, 20, tbl_w1, tbl_b1, 80,
			    tbl_b4);
			break;
		case BTC_CXP_PAUTO2_TDW1B4: /* W1:B1 = user-define */
			rtwb_coex_slot_set_w1b1(sc, dm->slot_dur[CXST_W1],
			    tbl_w1, dm->slot_dur[CXST_B1], tbl_b1);
			rtwb_coex_slot_set(sc, CXST_B4, dm->slot_dur[CXST_B4],
			    tbl_b4, SLOT_MIX);
			break;
		default:
			break;
		}
		break;
	}

	if (dm->tdma_instant_excute || dm->tdma_no_sync ||
	    dm->lps_ctrl_change) {
		dm->tdma.option_ctrl |= BIT(0);
		btc->update_policy_force = 1;
	}

	rtwb_coex_set_tdma_bind(sc, tdma_on);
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

	/* rtw89_set_coex_ctrl_lps: coex takes power save over */
	if (btc->btc_ctrl_lps)
		rtwb_leave_lps(sc);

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
	rtwb_coex_set_policy_v1(sc, policy_type);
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
	    bt->link_info.link_cnt_now == 0)
		is_preagc = BTC_PREAGC_DISABLE;
	else if (dm->tdma_now.type != CXTDMA_OFF &&
	    !bt->link_info.hfp_exist && !bt->link_info.hid_exist &&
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
 * The AP's TX time and retry limits (mac.c, fw.c), for _set_wl_tx_limit.
 * The station link shares MAC 0 with the vif.
 */

/* rtw89_fw_h2c_txtime_cmac_tbl */
static int
rtwb_coex_h2c_txtime_cmac_tbl(struct rtwb_softc *sc)
{
	const struct rtwb_btc *btc = &sc->sc_btc;
	uint32_t tbl[RTWB_H2C_CMC_TBL_LEN / 4];
	int i;

	/* Words 8 and up are the masks of the fields set in words 0-7. */
	memset(tbl, 0, sizeof(tbl));
	tbl[0] = FIELD_PREP(GENMASK(6, 0), sc->sc_sta.mac_id) |	/* MACID */
	    BIT(7);						/* OPERATION */
	if (btc->cctl_tx_time) {
		tbl[2] |= BIT(9);			/* AMPDU_TIME_SEL */
		tbl[10] |= BIT(9);
		tbl[3] |= FIELD_PREP(GENMASK(31, 28), btc->ampdu_max_time);
		tbl[11] |= GENMASK(31, 28);		/* AMPDU_MAX_TIME */
	}
	if (btc->cctl_tx_retry_limit) {
		tbl[3] |= BIT(6);			/* DATA_TXCNT_LMT_SEL */
		tbl[11] |= BIT(6);
		tbl[3] |= FIELD_PREP(GENMASK(5, 0), btc->data_tx_cnt_lmt);
		tbl[11] |= GENMASK(5, 0);		/* DATA_TX_CNT_LMT */
	}

	for (i = 0; i < nitems(tbl); i++)
		tbl[i] = htole32(tbl[i]);

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FR_EXCHG,
	    H2C_FUNC_MAC_CCTLINFO_UD, 0, 1, tbl, sizeof(tbl));
}

/* __rtw89_mac_set_tx_time (AX; the 8852B has no 2 GHz TX time limit) */
static int
rtwb_coex_mac_set_tx_time_hw(struct rtwb_softc *sc, uint32_t tx_time)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	uint32_t max_tx_time;
	int error;

	max_tx_time = tx_time == 0 ? RTWB_MAC_AX_DFLT_TX_TIME : tx_time;

	if (btc->cctl_tx_time) {
		btc->ampdu_max_time = ((max_tx_time - 512) >> 9) & 0xf;
		return rtwb_coex_h2c_txtime_cmac_tbl(sc);
	}

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0) {
		printf("%s: failed to check cmac in set txtime\n", DEVNAME(sc));
		return error;
	}
	rtwb_write32_mask(sc, R_AX_AMPDU_AGG_LIMIT, B_AX_AMPDU_MAX_TIME_MASK,
	    max_tx_time >> 5);
	return 0;
}

/* rtw89_mac_set_tx_time */
static int
rtwb_coex_mac_set_tx_time(struct rtwb_softc *sc, int resume,
    uint32_t tx_time)
{
	int error;

	if (!resume) {
		sc->sc_btc.cctl_tx_time = 1;
		return rtwb_coex_mac_set_tx_time_hw(sc, tx_time);
	}
	error = rtwb_coex_mac_set_tx_time_hw(sc, tx_time);
	sc->sc_btc.cctl_tx_time = 0;
	return error;
}

/* rtw89_mac_get_tx_time */
static int
rtwb_coex_mac_get_tx_time(struct rtwb_softc *sc, uint32_t *tx_time)
{
	const struct rtwb_btc *btc = &sc->sc_btc;
	int error;

	if (btc->cctl_tx_time) {
		*tx_time = (btc->ampdu_max_time + 1) << 9;
		return 0;
	}

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0) {
		printf("%s: failed to check cmac in tx_time\n", DEVNAME(sc));
		return error;
	}
	*tx_time = rtwb_read32_mask(sc, R_AX_AMPDU_AGG_LIMIT,
	    B_AX_AMPDU_MAX_TIME_MASK) << 5;
	return 0;
}

/* rtw89_mac_set_tx_retry_limit */
static int
rtwb_coex_mac_set_tx_retry_limit(struct rtwb_softc *sc, int resume,
    uint8_t tx_retry)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	int error;

	btc->data_tx_cnt_lmt = tx_retry & 0x3f;

	if (!resume) {
		btc->cctl_tx_retry_limit = 1;
		return rtwb_coex_h2c_txtime_cmac_tbl(sc);
	}
	error = rtwb_coex_h2c_txtime_cmac_tbl(sc);
	btc->cctl_tx_retry_limit = 0;
	return error;
}

/* rtw89_mac_get_tx_retry_limit */
static int
rtwb_coex_mac_get_tx_retry_limit(struct rtwb_softc *sc, uint8_t *tx_retry)
{
	const struct rtwb_btc *btc = &sc->sc_btc;
	int error;

	if (btc->cctl_tx_retry_limit) {
		*tx_retry = btc->data_tx_cnt_lmt;
		return 0;
	}

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0) {
		printf("%s: failed to check cmac in rty_lmt\n", DEVNAME(sc));
		return error;
	}
	*tx_retry = rtwb_read32_mask(sc, R_AX_TXCNT, B_AX_L_TXCNT_LMT_MASK);
	return 0;
}

/* __rtw89_tx_time_iter, for the AP (rtwb's only station) */
static void
rtwb_coex_tx_time_iter(struct rtwb_softc *sc, int enable, int reenable,
    uint32_t tx_time, uint8_t tx_retry)
{
	struct rtwb_btc_wl_link_info *plink =
	    &sc->sc_btc.wl.rlink_info[sc->sc_vif.port];

	if (!plink->connected)
		return;

	/* backup the original tx time before tx-limit on */
	if (reenable) {
		rtwb_coex_mac_get_tx_time(sc, &plink->tx_time);
		rtwb_coex_mac_get_tx_retry_limit(sc, &plink->tx_retry);
	}

	/* restore the original tx time if no tx-limit */
	if (!enable) {
		rtwb_coex_mac_set_tx_time(sc, 1, plink->tx_time);
		rtwb_coex_mac_set_tx_retry_limit(sc, 1, plink->tx_retry);
	} else {
		rtwb_coex_mac_set_tx_time(sc, 0, tx_time);
		rtwb_coex_mac_set_tx_retry_limit(sc, 0, tx_retry);
	}
}

/*
 * _set_wl_tx_limit: shorter TX bursts and fewer retries while BT has
 * HFP/HID links. rtw89 applies them to every station mac80211 knows; for
 * rtwb that is the AP, once it has been added.
 */
static void
rtwb_coex_set_wl_tx_limit(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;
	struct rtwb_btc_bt_link_info *b = &btc->bt0.link_info;
	uint32_t tx_time;
	uint8_t tx_retry, enable;
	int reenable = 0;

	if (dm->freerun || btc->ctrl.igno_bt || b->link_cnt_now == 0 ||
	    dm->tdd_bind.rf_band == BIT(RTW89_BAND_5G) ||
	    btc->wl.role_info.link_mode == BTC_WLINK_NOLINK) {
		enable = 0;
		tx_time = BTC_MAX_TX_TIME_DEF;
		tx_retry = BTC_MAX_TX_RETRY_DEF;
	} else if ((b->hfp_exist && b->hid_exist) || b->hid_pair_cnt > 1) {
		enable = 1;
		tx_time = BTC_MAX_TX_TIME_L2;
		tx_retry = BTC_MAX_TX_RETRY_L1;
	} else if (b->hfp_exist || b->hid_exist) {
		enable = 1;
		tx_time = BTC_MAX_TX_TIME_L3;
		tx_retry = BTC_MAX_TX_RETRY_L1;
	} else {
		enable = 0;
		tx_time = BTC_MAX_TX_TIME_DEF;
		tx_retry = BTC_MAX_TX_RETRY_DEF;
	}

	if (dm->wl_tx_limit.enable == enable &&
	    dm->wl_tx_limit.tx_time == tx_time &&
	    dm->wl_tx_limit.tx_retry == tx_retry)
		return;

	if (!dm->wl_tx_limit.enable && enable)
		reenable = 1;

	dm->wl_tx_limit.enable = enable;
	dm->wl_tx_limit.tx_time = tx_time;
	dm->wl_tx_limit.tx_retry = tx_retry;

	if (sc->sc_sta.added)
		rtwb_coex_tx_time_iter(sc, enable, reenable, tx_time,
		    tx_retry);
}

/* _get_wl_guard_bw */
static uint8_t
rtwb_coex_get_wl_guard_bw(struct rtwb_softc *sc, uint8_t index)
{
	const struct rtwb_btc_dm *dm = &sc->sc_btc.dm;
	const uint8_t guard_ch = RTWB_BTC_AFH_GUARD_CH;

	/* default AFH channel span = center-ch +- 6MHz */
	switch (index) {
	case RTW89_CHANNEL_WIDTH_20:
		if (dm->freerun || dm->fddt_train)
			return 48;
		return 20 + guard_ch * 2;
	case RTW89_CHANNEL_WIDTH_40:
		return 40 + guard_ch * 2;
	case RTW89_CHANNEL_WIDTH_80:
		return 80 + guard_ch * 2;
	case RTW89_CHANNEL_WIDTH_160:
	case RTW89_CHANNEL_WIDTH_80_80:
		return 160 + guard_ch * 2;
	case RTW89_CHANNEL_WIDTH_320:
		return (uint8_t)(320 + guard_ch * 2);	/* u8, as in rtw89 */
	case RTW89_CHANNEL_WIDTH_5:
		return 5 + guard_ch * 2;
	case RTW89_CHANNEL_WIDTH_10:
		return 10 + guard_ch * 2;
	default:
		return 0;
	}
}

/*
 * _set_bt_afh_info: tell BT which 2.4 GHz channel Wi-Fi uses. Without
 * DBCC only hardware band 0 carries links, and the 8852B's BT is 2.4 GHz
 * only (no BTC_FEAT_BT_6G), so only the 2.4 GHz info of band 0 is built
 * and sent; rtw89 builds the others for its debugfs channel map
 * (_set_wl_ch_map). _set_wl_ch_info needs BTC_FEAT_MULTI_PTA.
 */
static void
rtwb_coex_set_bt_afh_info(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	const struct rtwb_btc_wl_rlink *rl;
	struct rtwb_btc_wl_afh_info afh;
	uint8_t buf[3];
	int i;

	if (wl->rf_off || rtwb_coex_wl_scanning(wl))
		return;

	memset(&afh, 0, sizeof(afh));

	/* skip HW-Band if no tdd/fdd bind */
	if ((btc->dm.tdd_bind.wl_hwb_sel & BIT(RTW89_MAC_0)) ||
	    (btc->dm.fdd_bind.wl_hwb_sel & BIT(RTW89_MAC_0))) {
		for (i = 0; i < RTW89_PORT_NUM; i++) {
			rl = &wl->role_info.rlink[i];

			/* Skip no-active case */
			if (!rl->connected || !rl->active ||
			    rl->rf_band != RTW89_BAND_2G)
				continue;

			/* In addition to AP/P2P, skip if same-rf-band */
			if (afh.en && rl->role != RTW89_WIFI_ROLE_AP &&
			    rl->role != RTW89_WIFI_ROLE_P2P_GO &&
			    rl->role != RTW89_WIFI_ROLE_P2P_CLIENT)
				continue;

			afh.en = 1;
			afh.ch = rl->ch;
			afh.bw = rtwb_coex_get_wl_guard_bw(sc, rl->bw);
			afh.band = rl->rf_band;
		}
	}

	/* return if no-afh-info-change/no wl-bt link change */
	if (memcmp(&wl->afh_info_last, &afh, sizeof(afh)) == 0 &&
	    !btc->bt0.link_info.link_cnt_chg && !wl->link_mode_chg)
		return;

	wl->afh_info_last = afh;

	buf[0] = afh.en;
	buf[1] = afh.ch;
	buf[2] = afh.bw;
	if (btc->bt0.enable_now)
		rtwb_coex_send_fw_cmd(sc, SET_BT_WL_CH_INFO, buf, sizeof(buf));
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
 * _set_rf_trx_para (fcxtrx 0, rtw89_btc_8852b_rf_{ul,dl}_v0), which leaves
 * the Wi-Fi and BT TX power and RX gain unchanged on this chip: rtw89
 * hands the Wi-Fi levels to _set_wl_tx_power() and _set_wl_rx_gain() with
 * phy_map RTW89_PHY_0, which is 0, so neither applies them, and the BT
 * levels (_set_bt_tx_power, _set_bt_rx_gain) need a TDD-bound BT band
 * (tdd_bind.rf_band), which is never set (rtwb_coex_set_coex_binding).
 * FDD training is never enabled. What remains is the Wi-Fi S1 standby
 * mode; the parameter level (trx_para_level) only selects the parameters.
 */
static void
rtwb_coex_set_rf_trx_para(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_dm *dm = &btc->dm;
	uint8_t bmode = dm->tdd_bind.wl_link_mode;
	uint8_t rf_band = dm->tdd_bind.rf_band;
	uint8_t mode = BTC_WLINK_NOLINK, wl_stb_chg;

	/* rtw89 compares the BT band bitmap with RTW89_BAND_* values. */
	if (bmode == BTC_WLINK_NOLINK)
		return;
	else if (rf_band == RTW89_BAND_5G)
		mode = BTC_WLINK_V0_5G;
	else if (rf_band == RTW89_BAND_2G && bmode == BTC_WLINK_STA)
		mode = BTC_WLINK_V0_2G_STA;

	/* no DBCC */
	if (!btc->bt0.enable_now || dm->wl_only || wl->rf_off ||
	    wl->lps == BTC_LPS_RF_OFF || mode == BTC_WLINK_V0_5G)
		wl_stb_chg = 0;
	else
		wl_stb_chg = 1;

	if (wl_stb_chg != dm->wl_stb_chg) {
		dm->wl_stb_chg = wl_stb_chg;
		rtwb_coex_wl_s1_standby(sc, dm->wl_stb_chg);
	}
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

/* _action_wl_only */
static void
rtwb_coex_action_wl_only(struct rtwb_softc *sc)
{
	rtwb_coex_set_ant(sc, FC_EXEC, BTC_PHY_ALL, BTC_ANT_WONLY);
	rtwb_coex_set_policy(sc, BTC_CXP_OFF_BT, BTC_ACT_WL_ONLY);
}

/* _action_freerun */
static void
rtwb_coex_action_freerun(struct rtwb_softc *sc)
{
	rtwb_coex_set_ant(sc, FC_EXEC, BTC_PHY_ALL, BTC_ANT_FREERUN);
	rtwb_coex_set_policy(sc, BTC_CXP_OFF_BT, BTC_ACT_FREERUN);

	sc->sc_btc.dm.freerun = 1;
}

/* _action_bt_whql */
static void
rtwb_coex_action_bt_whql(struct rtwb_softc *sc)
{
	rtwb_coex_set_ant(sc, FC_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);
	rtwb_coex_set_policy(sc, BTC_CXP_OFF_BT, BTC_ACT_BT_WHQL);
}

/* _action_bt_idle */
static void
rtwb_coex_action_bt_idle(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);

	if (btc->ant_type == BTC_ANT_SHARED) { /* shared-antenna */
		switch (btc->state_map) {
		case BTC_WBUSY_BNOSCAN: /* wl-busy + bt idle */
		case BTC_WSCAN_BNOSCAN: /* wl-scan + bt-idle */
			if (btc->bt0.link_info.connect)
				rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD4010,
				    BTC_ACT_BT_IDLE);
			else if (btc->wl.traffic_dir & BIT(RTW89_TFC_DL))
				rtwb_coex_set_policy(sc,
				    BTC_CXP_FIX_TD4010ISO_DL, BTC_ACT_BT_IDLE);
			else
				rtwb_coex_set_policy(sc,
				    BTC_CXP_FIX_TD4010ISO_UL, BTC_ACT_BT_IDLE);
			break;
		case BTC_WBUSY_BSCAN: /* wl-busy + bt-inq */
			rtwb_coex_set_policy(sc, BTC_CXP_PFIX_TD5050,
			    BTC_ACT_BT_IDLE);
			break;
		case BTC_WSCAN_BSCAN: /* wl-scan + bt-inq */
			rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD5050,
			    BTC_ACT_BT_IDLE);
			break;
		case BTC_WLINKING: /* wl-connecting + bt-inq or bt-idle */
			rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD7010,
			    BTC_ACT_BT_IDLE);
			break;
		case BTC_WIDLE: /* wl-idle + bt-idle */
			rtwb_coex_set_policy(sc, BTC_CXP_OFF_BWB1,
			    BTC_ACT_BT_IDLE);
			break;
		}
	} else { /* dedicated-antenna */
		rtwb_coex_set_policy(sc, BTC_CXP_OFF_EQ0, BTC_ACT_BT_IDLE);
	}
}

/* _action_bt_hfp */
static void
rtwb_coex_action_bt_hfp(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;

	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);

	if (btc->ant_type == BTC_ANT_SHARED) {
		if (wl->_4way) {
			rtwb_coex_set_policy(sc, BTC_CXP_OFF_WL,
			    BTC_ACT_BT_HFP);
		} else if (wl->traffic_dir & BIT(RTW89_TFC_UL)) {
			btc->bt0.scan_rx_low_pri = 1;
			rtwb_coex_set_policy(sc, BTC_CXP_OFF_BWB2,
			    BTC_ACT_BT_HFP);
		} else {
			rtwb_coex_set_policy(sc, BTC_CXP_OFF_BWB1,
			    BTC_ACT_BT_HFP);
		}
	} else {
		if (wl->bg_mode)
			rtwb_coex_set_policy(sc, BTC_CXP_OFF_BWB1,
			    BTC_ACT_BT_HFP);
		else if (wl->traffic_dir & BIT(RTW89_TFC_UL))
			rtwb_coex_set_policy(sc, BTC_CXP_OFF_EQ5,
			    BTC_ACT_BT_HFP);
		else
			rtwb_coex_set_policy(sc, BTC_CXP_OFF_EQ2,
			    BTC_ACT_BT_HFP);
	}
}

/* _action_bt_hid (the 8852B's coex para_ver is 0) */
static void
rtwb_coex_action_bt_hid(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_bt_link_info *b = &btc->bt0.link_info;
	uint16_t policy_type = BTC_CXP_OFF_BT;

	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);

	if (btc->ant_type == BTC_ANT_SHARED) { /* shared-antenna */
		if (wl->_4way) {
			policy_type = BTC_CXP_OFF_WL;
		} else if (wl->traffic_dir & BIT(RTW89_TFC_UL)) {
			btc->bt0.scan_rx_low_pri = 1;
			if (b->hid_type & BTC_HID_BLE)
				policy_type = BTC_CXP_OFF_BWB0;
			else
				policy_type = BTC_CXP_OFF_BWB2;
		} else if (b->hid_type == BTC_HID_218) {
			btc->bt0.scan_rx_low_pri = 1;
			policy_type = BTC_CXP_OFF_BWB2;
		} else {
			policy_type = BTC_CXP_OFF_BWB1;
		}
	} else { /* dedicated-antenna */
		if (wl->bg_mode)
			policy_type = BTC_CXP_OFF_BWB1;
		else if (wl->traffic_dir & BIT(RTW89_TFC_UL))
			policy_type = BTC_CXP_OFF_EQ4;
		else
			policy_type = BTC_CXP_OFF_EQ3;
	}

	rtwb_coex_set_policy(sc, policy_type, BTC_ACT_BT_HID);
}

/* _action_bt_a2dp */
static void
rtwb_coex_action_bt_a2dp(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;

	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);

	dm->slot_dur[CXST_W1] = 20;
	dm->slot_dur[CXST_B1] = BTC_B1_MAX;

	switch (btc->state_map) {
	case BTC_WBUSY_BNOSCAN: /* wl-busy + bt-A2DP */
		rtwb_coex_set_policy(sc, BTC_CXP_PAUTO_TDW1B1,
		    BTC_ACT_BT_A2DP);
		break;
	case BTC_WBUSY_BSCAN: /* wl-busy + bt-inq + bt-A2DP */
		rtwb_coex_set_policy(sc, BTC_CXP_PAUTO2_TD3050,
		    BTC_ACT_BT_A2DP);
		break;
	case BTC_WSCAN_BSCAN: /* wl-scan + bt-inq + bt-A2DP */
		rtwb_coex_set_policy(sc, BTC_CXP_AUTO2_TD3050,
		    BTC_ACT_BT_A2DP);
		break;
	case BTC_WSCAN_BNOSCAN: /* wl-scan + bt-A2DP */
	case BTC_WLINKING: /* wl-connecting + bt-A2DP */
		if (btc->wl.rfk_info.con_rfk)
			rtwb_coex_set_policy(sc, BTC_CXP_OFF_BT,
			    BTC_ACT_BT_A2DP);
		else
			rtwb_coex_set_policy(sc, BTC_CXP_AUTO_TDW1B1,
			    BTC_ACT_BT_A2DP);
		break;
	case BTC_WIDLE: /* wl-idle + bt-A2DP */
		rtwb_coex_set_policy(sc, BTC_CXP_AUTO_TD20B1,
		    BTC_ACT_BT_A2DP);
		break;
	}
}

/* _action_bt_a2dpsink */
static void
rtwb_coex_action_bt_a2dpsink(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);

	switch (btc->state_map) {
	case BTC_WBUSY_BNOSCAN: /* wl-busy + bt-A2dp_Sink */
		rtwb_coex_set_policy(sc, BTC_CXP_PFIX_TD2030,
		    BTC_ACT_BT_A2DPSINK);
		break;
	case BTC_WBUSY_BSCAN: /* wl-busy + bt-inq + bt-A2dp_Sink */
		rtwb_coex_set_policy(sc, BTC_CXP_PFIX_TD2060,
		    BTC_ACT_BT_A2DPSINK);
		break;
	case BTC_WSCAN_BNOSCAN: /* wl-scan + bt-A2dp_Sink */
		rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD2030,
		    BTC_ACT_BT_A2DPSINK);
		break;
	case BTC_WSCAN_BSCAN: /* wl-scan + bt-inq + bt-A2dp_Sink */
		rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD2060,
		    BTC_ACT_BT_A2DPSINK);
		break;
	case BTC_WLINKING: /* wl-connecting + bt-A2dp_Sink */
		if (btc->wl.rfk_info.con_rfk)
			rtwb_coex_set_policy(sc, BTC_CXP_OFF_BT,
			    BTC_ACT_BT_A2DPSINK);
		else
			rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD3030,
			    BTC_ACT_BT_A2DPSINK);
		break;
	case BTC_WIDLE: /* wl-idle + bt-A2dp_Sink */
		rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD2080,
		    BTC_ACT_BT_A2DPSINK);
		break;
	}
}

/* _action_bt_pan */
static void
rtwb_coex_action_bt_pan(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_bt_link_info *b = &btc->bt0.link_info;

	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);

	switch (btc->state_map) {
	case BTC_WBUSY_BNOSCAN: /* wl-busy + bt-PAN */
		if (b->a2dp_active || !b->pan_exist) {
			btc->dm.slot_dur[CXST_W1] = 80;
			btc->dm.slot_dur[CXST_B1] = 20;
			rtwb_coex_set_policy(sc, BTC_CXP_PFIX_TDW1B1,
			    BTC_ACT_BT_PAN);
		} else {
			rtwb_coex_set_policy(sc, BTC_CXP_PFIX_TD5050,
			    BTC_ACT_BT_PAN);
		}
		break;
	case BTC_WBUSY_BSCAN: /* wl-busy + bt-inq + bt-PAN */
		rtwb_coex_set_policy(sc, BTC_CXP_PFIX_TD3070, BTC_ACT_BT_PAN);
		break;
	case BTC_WSCAN_BNOSCAN: /* wl-scan + bt-PAN */
		rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD3030, BTC_ACT_BT_PAN);
		break;
	case BTC_WSCAN_BSCAN: /* wl-scan + bt-inq + bt-PAN */
		rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD3060, BTC_ACT_BT_PAN);
		break;
	case BTC_WLINKING: /* wl-connecting + bt-PAN */
		rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD4010ISO,
		    BTC_ACT_BT_PAN);
		break;
	case BTC_WIDLE: /* wl-idle + bt-pan */
		rtwb_coex_set_policy(sc, BTC_CXP_PFIX_TD2080, BTC_ACT_BT_PAN);
		break;
	}
}

/* _action_bt_a2dp_hid */
static void
rtwb_coex_action_bt_a2dp_hid(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;

	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);

	dm->slot_dur[CXST_W1] = 20;
	dm->slot_dur[CXST_B1] = BTC_B1_MAX;

	switch (btc->state_map) {
	case BTC_WBUSY_BNOSCAN: /* wl-busy + bt-A2DP+HID */
	case BTC_WIDLE: /* wl-idle + bt-A2DP */
		rtwb_coex_set_policy(sc, BTC_CXP_PAUTO_TDW1B1,
		    BTC_ACT_BT_A2DP_HID);
		break;
	case BTC_WBUSY_BSCAN: /* wl-busy + bt-inq + bt-A2DP+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_PAUTO2_TD3070,
		    BTC_ACT_BT_A2DP_HID);
		break;
	case BTC_WSCAN_BSCAN: /* wl-scan + bt-inq + bt-A2DP+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_AUTO2_TD3050,
		    BTC_ACT_BT_A2DP_HID);
		break;
	case BTC_WSCAN_BNOSCAN: /* wl-scan + bt-A2DP+HID */
	case BTC_WLINKING: /* wl-connecting + bt-A2DP+HID */
		if (btc->wl.rfk_info.con_rfk)
			rtwb_coex_set_policy(sc, BTC_CXP_OFF_BT,
			    BTC_ACT_BT_A2DP_HID);
		else
			rtwb_coex_set_policy(sc, BTC_CXP_AUTO_TDW1B1,
			    BTC_ACT_BT_A2DP_HID);
		break;
	}
}

/* _action_bt_a2dp_pan */
static void
rtwb_coex_action_bt_a2dp_pan(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);

	switch (btc->state_map) {
	case BTC_WBUSY_BNOSCAN: /* wl-busy + bt-A2DP+PAN */
	case BTC_WBUSY_BSCAN: /* wl-busy + bt-inq + bt-A2DP+PAN */
		rtwb_coex_set_policy(sc, BTC_CXP_PAUTO2_TD3070,
		    BTC_ACT_BT_A2DP_PAN);
		break;
	case BTC_WSCAN_BNOSCAN: /* wl-scan + bt-A2DP+PAN */
		rtwb_coex_set_policy(sc, BTC_CXP_AUTO2_TD5050,
		    BTC_ACT_BT_A2DP_PAN);
		break;
	case BTC_WSCAN_BSCAN: /* wl-scan + bt-inq + bt-A2DP+PAN */
		rtwb_coex_set_policy(sc, BTC_CXP_AUTO2_TD3070,
		    BTC_ACT_BT_A2DP_PAN);
		break;
	case BTC_WLINKING: /* wl-connecting + bt-A2DP+PAN */
		rtwb_coex_set_policy(sc, BTC_CXP_AUTO2_TD3050,
		    BTC_ACT_BT_A2DP_PAN);
		break;
	case BTC_WIDLE: /* wl-idle + bt-A2DP+PAN */
		rtwb_coex_set_policy(sc, BTC_CXP_PAUTO2_TD2080,
		    BTC_ACT_BT_A2DP_PAN);
		break;
	}
}

/* _action_bt_pan_hid */
static void
rtwb_coex_action_bt_pan_hid(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);

	switch (btc->state_map) {
	case BTC_WBUSY_BNOSCAN: /* wl-busy + bt-PAN+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_PFIX_TD3030,
		    BTC_ACT_BT_PAN_HID);
		break;
	case BTC_WBUSY_BSCAN: /* wl-busy + bt-inq + bt-PAN+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_PFIX_TD3070,
		    BTC_ACT_BT_PAN_HID);
		break;
	case BTC_WSCAN_BNOSCAN: /* wl-scan + bt-PAN+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD3030,
		    BTC_ACT_BT_PAN_HID);
		break;
	case BTC_WSCAN_BSCAN: /* wl-scan + bt-inq + bt-PAN+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD3060,
		    BTC_ACT_BT_PAN_HID);
		break;
	case BTC_WLINKING: /* wl-connecting + bt-PAN+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_FIX_TD4010,
		    BTC_ACT_BT_PAN_HID);
		break;
	case BTC_WIDLE: /* wl-idle + bt-PAN+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_PFIX_TD2080,
		    BTC_ACT_BT_PAN_HID);
		break;
	}
}

/* _action_bt_a2dp_pan_hid */
static void
rtwb_coex_action_bt_a2dp_pan_hid(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);

	switch (btc->state_map) {
	case BTC_WBUSY_BNOSCAN: /* wl-busy + bt-A2DP+PAN+HID */
	case BTC_WBUSY_BSCAN: /* wl-busy + bt-inq + bt-A2DP+PAN+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_PAUTO2_TD3070,
		    BTC_ACT_BT_A2DP_PAN_HID);
		break;
	case BTC_WSCAN_BSCAN: /* wl-scan + bt-inq + bt-A2DP+PAN+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_AUTO2_TD3070,
		    BTC_ACT_BT_A2DP_PAN_HID);
		break;
	case BTC_WSCAN_BNOSCAN: /* wl-scan + bt-A2DP+PAN+HID */
	case BTC_WLINKING: /* wl-connecting + bt-A2DP+PAN+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_AUTO2_TD3050,
		    BTC_ACT_BT_A2DP_PAN_HID);
		break;
	case BTC_WIDLE: /* wl-idle + bt-A2DP+PAN+HID */
		rtwb_coex_set_policy(sc, BTC_CXP_PAUTO2_TD2080,
		    BTC_ACT_BT_A2DP_PAN_HID);
		break;
	}
}

/* _action_wl_5g */
static void
rtwb_coex_action_wl_5g(struct rtwb_softc *sc)
{
	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_FDD);
	rtwb_coex_set_policy(sc, BTC_CXP_OFF_EQ0, BTC_ACT_WL_5G);
}

/* _action_wl_other */
static void
rtwb_coex_action_wl_other(struct rtwb_softc *sc)
{
	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);

	if (sc->sc_btc.ant_type == BTC_ANT_SHARED)
		rtwb_coex_set_policy(sc, BTC_CXP_OFFB_BWB0, BTC_ACT_WL_OTHER);
	else
		rtwb_coex_set_policy(sc, BTC_CXP_OFF_EQ0, BTC_ACT_WL_OTHER);
}

/* _action_wl_nc */
static void
rtwb_coex_action_wl_nc(struct rtwb_softc *sc)
{
	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W2G);
	rtwb_coex_set_policy(sc, BTC_CXP_OFF_BT, BTC_ACT_WL_NC);
}

/*
 * _action_by_bt. LE audio (BIS/CIS) links are only reported by LE audio
 * info events, which this firmware's coex version maps to buffer
 * overflow events, so they never exist here.
 */
static void
rtwb_coex_action_by_bt(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_bt_link_info *b = &btc->bt0.link_info;
	uint8_t profile_map = 0;

	if (btc->dm.freerun_chk) {
		rtwb_coex_action_freerun(sc);
		return;
	}

	if (b->hfp_exist)
		profile_map |= BTC_BT_HFP;
	if (b->hid_exist)
		profile_map |= BTC_BT_HID;
	if (b->a2dp_exist)
		profile_map |= BTC_BT_A2DP;
	if (b->pan_exist)
		profile_map |= BTC_BT_PAN;

	switch (profile_map) {
	case BTC_BT_NOPROFILE:
		if (b->pan_active)
			rtwb_coex_action_bt_pan(sc);
		else
			rtwb_coex_action_bt_idle(sc);
		break;
	case BTC_BT_HFP:
		rtwb_coex_action_bt_hfp(sc);
		break;
	case BTC_BT_HFP | BTC_BT_HID:
	case BTC_BT_HID:
		rtwb_coex_action_bt_hid(sc);
		break;
	case BTC_BT_A2DP:
		if (b->a2dp_sink)
			rtwb_coex_action_bt_a2dpsink(sc);
		else if (b->multi_link_now && !b->hid_pair_cnt)
			rtwb_coex_action_bt_a2dp_pan(sc);
		else
			rtwb_coex_action_bt_a2dp(sc);
		break;
	case BTC_BT_PAN:
		rtwb_coex_action_bt_pan(sc);
		break;
	case BTC_BT_A2DP | BTC_BT_HFP:
	case BTC_BT_A2DP | BTC_BT_HID:
	case BTC_BT_A2DP | BTC_BT_HFP | BTC_BT_HID:
		if (b->a2dp_sink)
			rtwb_coex_action_bt_a2dpsink(sc);
		else if (b->pan_active)
			rtwb_coex_action_bt_a2dp_pan_hid(sc);
		else
			rtwb_coex_action_bt_a2dp_hid(sc);
		break;
	case BTC_BT_A2DP | BTC_BT_PAN:
		if (b->a2dp_sink)
			rtwb_coex_action_bt_a2dpsink(sc);
		else
			rtwb_coex_action_bt_a2dp_pan(sc);
		break;
	case BTC_BT_PAN | BTC_BT_HFP:
	case BTC_BT_PAN | BTC_BT_HID:
	case BTC_BT_PAN | BTC_BT_HFP | BTC_BT_HID:
		rtwb_coex_action_bt_pan_hid(sc);
		break;
	case BTC_BT_A2DP | BTC_BT_PAN | BTC_BT_HID:
	case BTC_BT_A2DP | BTC_BT_PAN | BTC_BT_HFP:
	default:
		if (b->a2dp_sink)
			rtwb_coex_action_bt_a2dpsink(sc);
		else
			rtwb_coex_action_bt_a2dp_pan_hid(sc);
		break;
	}
}

/* _action_wl_25g_mcc */
static void
rtwb_coex_action_wl_25g_mcc(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	uint16_t policy_type = BTC_CXP_OFF_BT;

	if (btc->ant_type == BTC_ANT_SHARED) {
		if (btc->wl._4way)
			policy_type = BTC_CXP_OFFE_WL;
		else if (rtwb_coex_wl_scanning(&btc->wl))
			policy_type = BTC_CXP_OFFE_2GBWMIXB;
		else if (btc->bt0.link_info.connect == 0)
			policy_type = BTC_CXP_OFFE_2GISOB;
		else
			policy_type = BTC_CXP_OFFE_2GBWISOB;
	} else { /* dedicated-antenna */
		policy_type = BTC_CXP_OFF_EQ0;
	}

	btc->dm.e2g_slot_limit = BTC_E2G_LIMIT_DEF;

	rtwb_coex_set_ant(sc, NM_EXEC, BTC_PHY_ALL, BTC_ANT_W25G);
	rtwb_coex_set_policy(sc, policy_type, BTC_ACT_WL_25G_MCC);
}

/* _action_wl_scan (no DBCC) */
static void
rtwb_coex_action_wl_scan(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	if (btc->state_map != BTC_WLINKING && btc->ctrl.fw_scan)
		rtwb_coex_action_wl_25g_mcc(sc);
	else if (btc->wl.scan_band != RTW89_BAND_2G)
		rtwb_coex_action_wl_5g(sc);
	else
		rtwb_coex_action_by_bt(sc);
}

/* _update_btc_state_map (DHCP, roaming and handshake: see above) */
static void
rtwb_coex_update_btc_state_map(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_bt_link_info *b = &btc->bt0.link_info;

	if (wl->transacting || wl->_4way || wl->dhcp)
		btc->state_map = BTC_WLINKING;
	else if (wl->scan)
		btc->state_map = b->inq_pag ? BTC_WSCAN_BSCAN :
		    BTC_WSCAN_BNOSCAN;
	else if (wl->busy)
		btc->state_map = b->inq_pag ? BTC_WBUSY_BSCAN :
		    BTC_WBUSY_BNOSCAN;
	else
		btc->state_map = BTC_WIDLE;
}

/* The BTC_WLINK_V0_* mode of a 2.4 GHz link (part of _run_coex). */
static uint8_t
rtwb_coex_mode_v0_2g(uint8_t mode)
{
	switch (mode) {
	case BTC_WLINK_STA:
		return BTC_WLINK_V0_2G_STA;
	case BTC_WLINK_AP:
		return BTC_WLINK_V0_2G_AP;
	case BTC_WLINK_GO:
		return BTC_WLINK_V0_2G_GO;
	case BTC_WLINK_GC:
		return BTC_WLINK_V0_2G_GC;
	case BTC_WLINK_SCC:
		return BTC_WLINK_V0_2G_SCC;
	case BTC_WLINK_SB_MCC:
		return BTC_WLINK_V0_2G_MCC;
	default:
		return BTC_WLINK_V0_OTHER;
	}
}

/*
 * _run_coex. rtwb only has the station role, so the 2.4 GHz AP, P2P and
 * single-band MCC actions are not ported; their link modes cannot occur.
 */
static void
rtwb_coex_run(struct rtwb_softc *sc, uint8_t reason)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_bt_info *bt = &btc->bt0;
	struct rtwb_btc_dm *dm = &btc->dm;
	uint8_t mode = dm->tdd_bind.wl_link_mode;
	uint8_t mode_v0 = BTC_WLINK_V0_OTHER;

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
	bt->scan_rx_low_pri = 0;

	rtwb_coex_set_coex_binding(sc);
	rtwb_coex_update_btc_state_map(sc);

	dm->freerun_chk = rtwb_coex_check_freerun(sc);

	if (btc->ctrl.always_freerun)
		rtwb_coex_action_freerun(sc);
	else if (dm->wl_only)
		rtwb_coex_action_wl_only(sc);
	else if (wl->rf_off || dm->bt_only || wl->lps)
		rtwb_coex_action_wl_off(sc);
	else if (reason == BTC_RSN_NTFY_INIT)
		rtwb_coex_action_wl_init(sc);
	else if (!bt->enable_now)	/* no external SoC: func_type 0 */
		rtwb_coex_action_bt_off(sc);
	else if (bt->whql_test)
		rtwb_coex_action_bt_whql(sc);
	else if (wl->rfk_info.state != BTC_WRFK_STOP)
		rtwb_coex_action_wl_rfk(sc);
	else if (rtwb_coex_wl_scanning(wl) && !wl->rfk_info.con_rfk) {
		rtwb_coex_action_wl_scan(sc);
		bt->scan_rx_low_pri = 1;
	} else {
		if (mode == BTC_WLINK_NOLINK)
			mode_v0 = BTC_WLINK_V0_NOLINK;
		else if (dm->tdd_bind.rf_band == BIT(RTW89_BAND_5G))
			mode_v0 = BTC_WLINK_V0_5G;
		else if ((dm->tdd_bind.rf_band & BIT(RTW89_BAND_5G)) &&
		    (dm->tdd_bind.rf_band & BIT(RTW89_BAND_2G)))
			mode_v0 = BTC_WLINK_V0_25G_MCC;
		else if (dm->tdd_bind.rf_band == BIT(RTW89_BAND_2G))
			mode_v0 = rtwb_coex_mode_v0_2g(mode);
		else if (!(wl->rf_band_map[RTW89_MAC_0] & BIT(RTW89_BAND_2G)) &&
		    !(wl->rf_band_map[RTW89_MAC_1] & BIT(RTW89_BAND_2G)))
			/* no binding, no 2.4 GHz */
			mode_v0 = BTC_WLINK_V0_5G;
		else if (mode == BTC_WLINK_DB_MCC)
			mode_v0 = BTC_WLINK_V0_25G_MCC;
		else
			mode_v0 = rtwb_coex_mode_v0_2g(mode);

		switch (mode_v0) {
		case BTC_WLINK_V0_NOLINK:
			rtwb_coex_action_wl_nc(sc);
			break;
		case BTC_WLINK_V0_2G_STA:
			if (wl->traffic_dir & BIT(RTW89_TFC_DL))
				bt->scan_rx_low_pri = 1;
			rtwb_coex_action_by_bt(sc);	/* _action_wl_2g_sta */
			break;
		case BTC_WLINK_V0_2G_AP:
		case BTC_WLINK_V0_2G_GO:
		case BTC_WLINK_V0_2G_GC:
		case BTC_WLINK_V0_2G_SCC:
		case BTC_WLINK_V0_2G_MCC:
			printf("%s: coex action for link mode %u not ported\n",
			    DEVNAME(sc), mode);
			return;
		case BTC_WLINK_V0_25G_MCC:
			bt->scan_rx_low_pri = 1;
			rtwb_coex_action_wl_25g_mcc(sc);
			break;
		case BTC_WLINK_V0_5G:
			rtwb_coex_action_wl_5g(sc);
			break;
		default:
			rtwb_coex_action_wl_other(sc);
			break;
		}
	}

	rtwb_coex_action_common(sc);
}

/*
 * Notifications from the rest of the driver.
 */

/*
 * rtw89_coex_act1_work: rerun coex a while after a station started to
 * (dis)connect. It does not end the transaction (CONN_END does).
 */
static void
rtwb_coex_act1_task(void *arg)
{
	struct rtwb_softc *sc = arg;

	rw_enter_write(&sc->sc_ioctl_rwl);
	if (sc->sc_flags & RTWB_F_RUNNING) {
		/* and handshake, never set */
		sc->sc_btc.wl._4way = 0;
		sc->sc_btc.wl.dhcp = 0;
		rtwb_coex_run(sc, BTC_RSN_ACT1_WORK);
	}
	rw_exit(&sc->sc_ioctl_rwl);
}

static void
rtwb_coex_act1_timeout(void *arg)
{
	struct rtwb_softc *sc = arg;

	task_add(sc->sc_taskq, &sc->sc_btc.act1_task);
}

/*
 * rtw89_btc_ntfy_specific_packet: the station sent an EAPOL or a DHCP
 * frame (rtwb_coex_ntfy_tx_packet) or installs a key (EAPOL_END). While
 * EAPOL or DHCP frames go out, and for a second after the last one,
 * coex protects the Wi-Fi link as while connecting (BTC_WLINKING). rtw89
 * only counts ARP and ICMP frames here. Called with sc_ioctl_rwl held.
 */
void
rtwb_coex_ntfy_specific_packet(struct rtwb_softc *sc, int type)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	struct rtwb_btc_bt_link_info *b = &btc->bt0.link_info;
	int delay = RTWB_COEX_ACT1_WORK_PERIOD * 1000;

	switch (type) {
	case BTC_PKT_DHCP:
		wl->_4way = 0;
		wl->dhcp = 1;
		break;
	case BTC_PKT_EAPOL:
		wl->_4way = 1;
		wl->dhcp = 0;
		if (b->hfp_exist || b->hid_exist)
			delay /= 2;
		break;
	case BTC_PKT_EAPOL_END:
		wl->_4way = 0;
		timeout_del(&btc->act1_to);
		task_del(sc->sc_taskq, &btc->act1_task);
		break;
	default:
		return;
	}

	if (type != BTC_PKT_EAPOL_END) {
		/* cancel and requeue coex_act1_work */
		task_del(sc->sc_taskq, &btc->act1_task);
		timeout_add_msec(&btc->act1_to, delay);
	}
	rtwb_coex_run(sc, BTC_RSN_NTFY_SPECIFIC_PACKET);
}

/*
 * rtw89_btc_ntfy_{eapol,dhcp,icmp}_packet_work, which leave the deep
 * power mode first.
 */
static void
rtwb_coex_packet_task(struct rtwb_softc *sc, int type)
{
	rw_enter_write(&sc->sc_ioctl_rwl);
	if (sc->sc_flags & RTWB_F_RUNNING) {
		rtwb_leave_ps_mode(sc);
		rtwb_coex_ntfy_specific_packet(sc, type);
	}
	rw_exit(&sc->sc_ioctl_rwl);
}

static void
rtwb_coex_eapol_task(void *arg)
{
	rtwb_coex_packet_task(arg, BTC_PKT_EAPOL);
}

static void
rtwb_coex_dhcp_task(void *arg)
{
	rtwb_coex_packet_task(arg, BTC_PKT_DHCP);
}

static void
rtwb_coex_icmp_task(void *arg)
{
	rtwb_coex_packet_task(arg, BTC_PKT_ICMP);
}

/*
 * rtw89_core_tx_btc_spec_pkt_notify: queue the notification of a frame
 * being sent, from the TX path. rtw89's ARP work only counts the frame.
 */
void
rtwb_coex_ntfy_tx_packet(struct rtwb_softc *sc, int type)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	switch (type) {
	case BTC_PKT_EAPOL:
		task_add(sc->sc_taskq, &btc->eapol_task);
		break;
	case BTC_PKT_DHCP:
		task_add(sc->sc_taskq, &btc->dhcp_task);
		break;
	case BTC_PKT_ICMP:
		task_add(sc->sc_taskq, &btc->icmp_task);
		break;
	}
}

/* Cancel the coex timers and tasks. Called with sc_ioctl_rwl held. */
void
rtwb_coex_stop(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	timeout_del(&btc->devinfo_to);
	task_del(sc->sc_taskq, &btc->devinfo_task);
	timeout_del(&btc->act1_to);
	task_del(sc->sc_taskq, &btc->act1_task);
	task_del(sc->sc_taskq, &btc->eapol_task);
	task_del(sc->sc_taskq, &btc->dhcp_task);
	task_del(sc->sc_taskq, &btc->icmp_task);
}

/*
 * rtw89_btc_init: _reset_btc_var(BTC_RESET_ALL), then init_ok. The coex
 * work items (rtw89_core_init) are set up here, after the reset.
 */
void
rtwb_coex_init(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;

	memset(btc, 0, sizeof(*btc));
	timeout_set(&btc->devinfo_to, rtwb_coex_bt_devinfo_timeout, sc);
	task_set(&btc->devinfo_task, rtwb_coex_bt_devinfo_task, sc);
	timeout_set(&btc->act1_to, rtwb_coex_act1_timeout, sc);
	task_set(&btc->act1_task, rtwb_coex_act1_task, sc);
	task_set(&btc->eapol_task, rtwb_coex_eapol_task, sc);
	task_set(&btc->dhcp_task, rtwb_coex_dhcp_task, sc);
	task_set(&btc->icmp_task, rtwb_coex_icmp_task, sc);

	btc->dm.tdma_now = rtwb_btc_t_def[CXTD_OFF];
	btc->dm.tdma = rtwb_btc_t_def[CXTD_OFF];
	memcpy(btc->dm.slot_now, rtwb_btc_s_def, sizeof(btc->dm.slot_now));
	memcpy(btc->dm.slot, rtwb_btc_s_def, sizeof(btc->dm.slot));
	btc->dm.wl_tx_limit.tx_time = BTC_MAX_TX_TIME_DEF;
	btc->dm.wl_tx_limit.tx_retry = BTC_MAX_TX_RETRY_DEF;
	btc->dm.wl_pre_agc_rb = BTC_PREAGC_NOTFOUND;
	btc->dm.wl_btg_rx_rb = BTC_BTGCTRL_BB_GNT_NOTFOUND;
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
		wl->busy = 0;
		break;
	case BTC_RFCTRL_FW_CTRL:
		wl->rf_off = 0;
		wl->lps = BTC_LPS_RF_OFF;
		wl->busy = 0;
		break;
	case BTC_RFCTRL_LPS_WL_ON:	/* LPS-Protocol (RFon) */
		wl->rf_off = 0;
		wl->lps = BTC_LPS_RF_ON;
		wl->busy = 0;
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
 * BT reports from the firmware (coex.c rtw89_btc_c2h_handle and the
 * handlers it calls).
 */

/* _set_bt_ignore_wlan_act */
static void
rtwb_coex_set_bt_ignore_wlan_act(struct rtwb_softc *sc, uint8_t enable)
{
	rtwb_coex_send_fw_cmd(sc, SET_BT_IGNORE_WLAN_ACT, &enable, 1);
}

/* _update_bt_link_cnt (2.4 GHz link info, no LE audio) */
static void
rtwb_coex_update_bt_link_cnt(struct rtwb_softc *sc)
{
	struct rtwb_btc_bt_info *bt = &sc->sc_btc.bt0;
	struct rtwb_btc_bt_link_info *b = &bt->link_info;
	uint8_t val;

	b->link_cnt_last = b->link_cnt_now;
	b->link_cnt_now = b->hfp_exist + b->hid_exist + b->a2dp_exist +
	    b->pan_exist;
	b->link_cnt_chg = 0;

	if (b->a2dp_sink) {
		val = 70;
	} else if (b->a2dp_exist) {
		val = 40;
		if (b->a2dp_vendor_id == 0x4c)
			val += 10;
		if (b->hid_exist)
			val += 10;
	} else if (b->pan_exist || b->pan_active || b->a2dp_active ||
	    b->inq_pag) {
		val = 30;
	} else if (b->link_cnt_now == 0) {
		val = 5;
	} else {
		val = 9;
	}
	bt->link_weight[BTC_BT_B2G] = val;

	if (b->link_cnt_last != b->link_cnt_now)
		b->link_cnt_chg = 1;
}

/* _update_rssi_state (rtw8852b_chip_info rssi_tol 2) */
static uint8_t
rtwb_coex_update_rssi_state(uint8_t pre_state, uint8_t rssi, uint8_t thresh)
{
	const uint8_t tol = 2;

	if (pre_state == BTC_RSSI_ST_LOW || pre_state == BTC_RSSI_ST_STAY_LOW)
		return rssi >= thresh + tol ? BTC_RSSI_ST_HIGH :
		    BTC_RSSI_ST_STAY_LOW;
	return rssi < thresh ? BTC_RSSI_ST_LOW : BTC_RSSI_ST_STAY_HIGH;
}

/* _update_bt_rssi_level (rtw89_btc_8852b_bt_rssi_thres) */
static uint8_t
rtwb_coex_update_bt_rssi_level(struct rtwb_softc *sc, uint8_t rssi)
{
	static const uint8_t thres[BTC_BT_RSSI_THMAX] = { 50, 40, 30, 20 };
	struct rtwb_btc_bt_link_info *b = &sc->sc_btc.bt0.link_info;
	uint8_t *st;
	int i;

	for (i = 0; i < BTC_BT_RSSI_THMAX; i++) {
		st = &b->rssi_state[i];
		*st = rtwb_coex_update_rssi_state(*st, rssi, thres[i]);
		if (*st == BTC_RSSI_ST_HIGH || *st == BTC_RSSI_ST_STAY_HIGH)
			return BTC_BT_RSSI_THMAX - i;
	}
	return 0;
}

/*
 * _update_bt_info for BT0 on 2.4 GHz (the 8852B's BT has no 5/6 GHz
 * band). The bytes are union btc_btinfo, one bit field set per byte.
 */
static void
rtwb_coex_update_bt_info(struct rtwb_softc *sc, const uint8_t *buf,
    uint32_t len)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_bt_info *bt = &btc->bt0;
	struct rtwb_btc_bt_link_info *b = &bt->link_info;
	uint8_t v;
	int8_t rssi;

	if (len < BTC_BTINFO_MAX)
		return;
	/* Bit7 is used for RF-band: 0:BT_2.4 GHz, 1:BT_5/6 GHz */
	if ((buf[BTC_BTINFO_L1] & 0x7f) != 6)
		return;
	bt->rf_band_map |= BIT(RTW89_BAND_2G);

	if (memcmp(bt->raw_info, buf, BTC_BTINFO_MAX) == 0)
		return;
	memcpy(bt->raw_info, buf, BTC_BTINFO_MAX);

	b->hid_type = 0;

	/* low-Byte2: struct btc_btinfo_lb2 */
	v = bt->raw_info[BTC_BTINFO_L2];
	b->connect = (v & BIT(0)) != 0;
	b->sco_busy = (v & BIT(1)) != 0;
	b->inq_pag = (v & BIT(2)) != 0;
	b->acl_busy = (v & BIT(3)) != 0;
	bt->inq_pag_now = b->inq_pag;
	b->hfp_exist = (v & BIT(4)) != 0;
	b->hid_exist = (v & BIT(5)) != 0;
	b->a2dp_exist = (v & BIT(6)) != 0;
	b->pan_exist = (v & BIT(7)) != 0;
	rtwb_coex_update_bt_link_cnt(sc);
	btc->dm.bt_profile = FIELD_GET(BT_PROFILE_PROTOCOL_MASK, v);

	/* low-Byte3: struct btc_btinfo_lb3 */
	v = bt->raw_info[BTC_BTINFO_L3];
	b->cqddr = (v & BIT(4)) != 0;
	bt->inq = (v & BIT(5)) != 0;
	b->mesh_busy = (v & BIT(6)) != 0;
	bt->pag = (v & BIT(7)) != 0;

	/* high-Byte0: RSSI in dBm, -100..0 to 0..100% (+6 offset, 8852B) */
	rssi = (int8_t)bt->raw_info[BTC_BTINFO_H0];
	b->rssi = MIN(MAX(rssi + 6, -100), 0) + 100;
	bt->rssi_level = rtwb_coex_update_bt_rssi_level(sc, b->rssi);
	btc->dm.bt_rssi = bt->rssi_level;

	/* high-Byte1: struct btc_btinfo_hb1 */
	v = bt->raw_info[BTC_BTINFO_H1];
	b->ble_connect = (v & BIT(0)) != 0;
	if (b->ble_connect) {
		if (b->hid_exist)
			b->hid_type |= BTC_HID_BLE;
		else if (v & BIT(4))		/* voice */
			b->hid_type |= BTC_HID_RCU_VOICE;
		else
			b->hid_type |= BTC_HID_RCU;
	}
	bt->reinit = (v & BIT(1)) != 0;
	b->relink_now = (v & BIT(2)) != 0;
	bt->igno_wl = (v & BIT(3)) != 0;
	if (bt->igno_wl && !btc->wl.rf_off)
		rtwb_coex_set_bt_ignore_wlan_act(sc, 0);
	bt->ble_scan_en = (v & BIT(5)) != 0;
	b->role_sw = (v & BIT(6)) != 0;
	b->multi_link_now = (v & BIT(7)) != 0;

	/* high-Byte2: struct btc_btinfo_hb2 */
	v = bt->raw_info[BTC_BTINFO_H2];
	b->pan_active = (v & BIT(0)) != 0;
	b->afh_update = (v & BIT(1)) != 0;
	b->a2dp_active = (v & BIT(2)) != 0;
	b->slave_role = (v & BIT(3)) != 0;
	b->hid_slot_info = (v >> 4) & 0x3;
	b->hid_pair_cnt = (v >> 6) & 0x3;
	if (!b->ble_connect || b->hid_pair_cnt > 1)
		b->hid_type |= (b->hid_slot_info == BTC_HID_218 ?
		    BTC_HID_218 : BTC_HID_418);

	/* high-Byte3: struct btc_btinfo_hb3 */
	v = bt->raw_info[BTC_BTINFO_H3];
	b->a2dp_bitpool = v & 0x3f;
	b->tx_3m = (v & BIT(6)) != 0;
	b->a2dp_sink = (v & BIT(7)) != 0;

	/*
	 * rtw89 then queues coex_bt_devinfo_work, which clears
	 * play_latency and reruns coex after RTW89_COEX_BT_DEVINFO_WORK_PERIOD.
	 */
	if (!b->a2dp_exist_last && b->a2dp_exist) {
		b->a2dp_vendor_id = 0;
		b->a2dp_flush_time = 0;
		b->a2dp_play_latency = 1;
		timeout_add_sec(&btc->devinfo_to,
		    RTW89_COEX_BT_DEVINFO_WORK_PERIOD);
	}

	rtwb_coex_update_bt_ctrl_lps(sc);
	rtwb_coex_run(sc, BTC_RSN_UPDATE_BT_INFO);
}

/* The monitored-register index of a BB register (_search_reg_index). */
static int
rtwb_coex_search_reg_index(int reg_num, uint32_t addr)
{
	int i;

	for (i = 0; i < reg_num && i < nitems(rtwb_btc_mon_reg); i++) {
		if (rtwb_btc_mon_reg[i].type == REG_BB &&
		    rtwb_btc_mon_reg[i].offset == addr)
			return i;
	}
	return -1;
}

/*
 * The fcxmreg 2 report (struct rtw89_btc_fbtc_mreg_val_v2): the pre-AGC
 * BTG RX and pre-AGC states as the firmware read them,
 * _get_reg_status(BTC_CSTATUS_BB_GNT_MUX_MON and BTC_CSTATUS_BB_PRE_AGC_MON).
 */
static void
rtwb_coex_update_mreg(struct rtwb_softc *sc, const uint8_t *p)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;
	uint32_t addr = btc->btg_pos == RF_PATH_A ? R_BTC_BB_PRE_AGC_S0 :
	    R_BTC_BB_PRE_AGC_S1;
	uint8_t val;
	int i, idx;

	btc->mreg_num = p[1];
	for (i = 0; i < CXMREG_MAX_V2; i++)
		btc->mreg_val[i] = lemtoh32((const uint32_t *)&p[4 + 4 * i]);
	btc->mreg_valid = 1;

	idx = rtwb_coex_search_reg_index(btc->mreg_num, R_BTC_BB_BTG_RX);
	if (idx < 0)
		val = BTC_BTGCTRL_BB_GNT_NOTFOUND;
	else
		val = !(btc->mreg_val[idx] & B_BTC_BB_GNT_MUX);

	if (dm->wl_btg_rx == BTC_BTGCTRL_BB_GNT_FWCTRL)
		dm->wl_btg_rx_rb = BTC_BTGCTRL_BB_GNT_FWCTRL;
	else
		dm->wl_btg_rx_rb = val;

	idx = rtwb_coex_search_reg_index(btc->mreg_num, addr);
	if (idx < 0)
		val = BTC_PREAGC_NOTFOUND;
	else
		val = (btc->mreg_val[idx] & B_BTC_BB_PRE_AGC_MASK) ==
		    B_BTC_BB_PRE_AGC_VAL;

	if (dm->wl_pre_agc == BTC_PREAGC_BB_FWCTRL)
		dm->wl_pre_agc_rb = BTC_PREAGC_BB_FWCTRL;
	else
		dm->wl_pre_agc_rb = val;
}

/*
 * _chk_btc_report for one report. Returns its length including the
 * header, or 0 to stop parsing. The report formats of this firmware's
 * coex version have fixed lengths; a report of another length is dropped
 * with the rest of the event, as rtw89 does.
 *
 * What decisions read is kept: the report map the firmware has enabled
 * (control report), the TDMA sync check, the register values and the BT
 * version and device reports. The rest of the control report (counters,
 * firmware versions, grant values) and the BT scan and AFH reports only
 * feed rtw89's debugfs and error counters no decision reads. The slot,
 * cycle, step, null-TX and GPIO reports are not enabled by the driver,
 * and the firmware does not enable them itself (it only adds TDMA).
 */
static uint32_t
rtwb_coex_chk_btc_report(struct rtwb_softc *sc, const uint8_t *rpt)
{
	struct rtwb_btc_bt_info *bt = &sc->sc_btc.bt0;
	struct rtwb_btc_bt_link_info *b = &bt->link_info;
	struct rtwb_btc_dm *dm = &sc->sc_btc.dm;
	uint8_t rpt_type = rpt[0];
	uint16_t rpt_len = rpt[1] | (rpt[2] << 8);
	const uint8_t *p = &rpt[BTC_RPT_HDR_SIZE];
	uint16_t req_len;

	/* rtw89_btc_fw_rpt_evnt_ver (fwevntrptl 0) */
	if (rpt_type > __BTC_RPT_TYPE_V0_MAX)
		rpt_type = BTC_RPT_TYPE_MAX;
	else if (rpt_type > __BTC_RPT_TYPE_V0_SAME)
		rpt_type++;

	switch (rpt_type) {
	case BTC_RPT_TYPE_CTRL:
		req_len = 80;	/* struct rtw89_btc_fbtc_rpt_ctrl_v105 */
		break;
	case BTC_RPT_TYPE_TDMA:
		/* struct rtw89_btc_fbtc_tdma_v3 (fcxtdma 3) */
		req_len = 4 + sizeof(struct rtwb_btc_fbtc_tdma);
		break;
	case BTC_RPT_TYPE_MREG:
		req_len = 4 + 4 * CXMREG_MAX_V2;
		break;
	case BTC_RPT_TYPE_BT_VER:
		req_len = 16;	/* struct rtw89_btc_fbtc_btver_v1 */
		break;
	case BTC_RPT_TYPE_BT_SCAN:
		req_len = 4 + 4 * CXSCAN_MAX;	/* fcxbtscan 2 */
		break;
	case BTC_RPT_TYPE_BT_AFH:
		req_len = 24;	/* struct rtw89_btc_fbtc_btafh_v2 */
		break;
	case BTC_RPT_TYPE_BT_DEVICE:
		req_len = 12;	/* struct rtw89_btc_fbtc_btdevinfo */
		break;
	default:
		DPRINTF(("%s: coex report type %u not handled\n",
		    DEVNAME(sc), rpt_type));
		return 0;
	}

	if (rpt_len != req_len)
		return 0;

	switch (rpt_type) {
	case BTC_RPT_TYPE_CTRL:
		/* rpt_info.en of struct rtw89_btc_fbtc_rpt_ctrl_v105 */
		sc->sc_btc.rpt_en_map = lemtoh32((const uint32_t *)&p[32]);
		break;
	case BTC_RPT_TYPE_TDMA:	/* _chk_btc_err(BTC_DCNT_TDMA_NONSYNC) */
		if (memcmp(&dm->tdma_now, &p[4], sizeof(dm->tdma_now)) != 0) {
			if (dm->tdma_nonsync_cnt < BTC_CHK_HANG_MAX)
				dm->tdma_nonsync_cnt++;
		} else
			dm->tdma_nonsync_cnt = 0;
		dm->tdma_no_sync = dm->tdma_nonsync_cnt >= BTC_CHK_HANG_MAX;
		break;
	case BTC_RPT_TYPE_MREG:
		rtwb_coex_update_mreg(sc, p);
		break;
	case BTC_RPT_TYPE_BT_VER:	/* _update_bt_report */
		bt->ver_info_fw_coex = lemtoh32((const uint32_t *)&p[4]) & 0xff;
		bt->ver_info_fw = lemtoh32((const uint32_t *)&p[8]);
		bt->feature = lemtoh32((const uint32_t *)&p[12]);
		break;
	case BTC_RPT_TYPE_BT_DEVICE:	/* _update_bt_report */
		b->a2dp_vendor_id = lemtoh16((const uint16_t *)&p[2]);
		b->a2dp_device_name = lemtoh32((const uint32_t *)&p[4]);
		b->a2dp_flush_time = lemtoh32((const uint32_t *)&p[8]);
		break;
	}

	return rpt_len + BTC_RPT_HDR_SIZE;
}

/* _parse_btc_report (btc_ver info_buf 1800) */
static void
rtwb_coex_parse_btc_report(struct rtwb_softc *sc, const uint8_t *buf,
    uint32_t buf_len)
{
	uint32_t index = 0, rpt_len;

	for (;;) {
		if (index + 2 >= 1800 || index + BTC_RPT_HDR_SIZE > buf_len)
			break;
		rpt_len = buf[index + 1] | (buf[index + 2] << 8);
		if (index + rpt_len + BTC_RPT_HDR_SIZE > buf_len)
			break;
		rpt_len = rtwb_coex_chk_btc_report(sc, &buf[index]);
		if (rpt_len == 0)
			break;
		index += rpt_len;
	}
}

/*
 * rtw89_btc_c2h_handle. This firmware's coex version reports nothing
 * for a second BT, and maps BT device and LE audio info events to
 * events rtw89 only counts.
 */
void
rtwb_coex_c2h_handle(struct rtwb_softc *sc, const uint8_t *buf,
    uint32_t len, uint8_t class, uint8_t func)
{
	struct rtwb_btc_bt_info *bt = &sc->sc_btc.bt0;

	if (len < RTW89_C2H_HEADER_LEN || class != BTFC_FW_EVENT)
		return;
	buf += RTW89_C2H_HEADER_LEN;
	len -= RTW89_C2H_HEADER_LEN;

	if (func & BT_C2H_FUNC_BT2ND)
		return;

	switch (func) {
	case BTF_EVNT_RPT:
		/* btc_fw_event: v105 reports carry no B2W scoreboard. */
		rtwb_coex_parse_btc_report(sc, buf, len);
		break;
	case BTF_EVNT_BT_INFO:
		rtwb_coex_update_bt_info(sc, buf, len);
		break;
	case BTF_EVNT_BT_SCBD:
		if (len < 4)
			break;
		bt->scbd_c2h = lemtoh32((const uint32_t *)buf);
		bt->scbd_rb = bt->scbd_c2h;
		rtwb_coex_update_bt_scbd(sc);
		rtwb_coex_run(sc, BTC_RSN_UPDATE_BT_SCBD);
		break;
	default:
		break;
	}
}

/* rtw89_coex_bt_devinfo_work */
void
rtwb_coex_bt_devinfo_task(void *arg)
{
	struct rtwb_softc *sc = arg;

	rw_enter_write(&sc->sc_ioctl_rwl);
	if (sc->sc_flags & RTWB_F_RUNNING) {
		sc->sc_btc.bt0.link_info.a2dp_play_latency = 0;
		rtwb_coex_run(sc, BTC_RSN_BT_DEVINFO_WORK);
	}
	rw_exit(&sc->sc_ioctl_rwl);
}

void
rtwb_coex_bt_devinfo_timeout(void *arg)
{
	struct rtwb_softc *sc = arg;

	task_add(sc->sc_taskq, &sc->sc_btc.devinfo_task);
}

/* rtw89_btc_ntfy_scan_start (scan offload: fw_scan) */
void
rtwb_coex_ntfy_scan_start(struct rtwb_softc *sc, uint8_t band)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;

	wl->scan = 1;
	wl->scan_band = band;
	wl->scan_phy_map |= BIT(RTW89_PHY_0);
	rtwb_coex_fw_set_drv_info(sc, CXDRVINFO_SCAN);
	btc->ctrl.fw_scan = 1;
	rtwb_coex_run(sc, BTC_RSN_NTFY_SCAN_START);
}

/* rtw89_btc_ntfy_scan_finish */
void
rtwb_coex_ntfy_scan_finish(struct rtwb_softc *sc)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;

	wl->scan = 0;
	wl->scan_phy_map &= ~BIT(RTW89_PHY_0);
	rtwb_coex_fw_set_drv_info(sc, CXDRVINFO_SCAN);
	btc->dm.tdma_instant_excute = 1;
	rtwb_coex_run(sc, BTC_RSN_NTFY_SCAN_FINISH);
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

/* _get_role_link_mode */
static uint8_t
rtwb_coex_get_role_link_mode(uint8_t role)
{
	switch (role) {
	case RTW89_WIFI_ROLE_STATION:
	default:
		return BTC_WLINK_STA;
	case RTW89_WIFI_ROLE_P2P_GO:
		return BTC_WLINK_GO;
	case RTW89_WIFI_ROLE_P2P_CLIENT:
		return BTC_WLINK_GC;
	case RTW89_WIFI_ROLE_AP:
		return BTC_WLINK_AP;
	}
}

/*
 * _update_wl_info for hardware band 0, with _update_wl_non_mlo_info (the
 * 8852B has no BTC_FEAT_MLO_SUPPORT) and _modify_role_link_mode.
 *
 * rtwb has one interface, a station: at most one role is connected, so
 * none of the P2P/AP state (client count, NoA, GO with clients) and none
 * of the multi-role link modes (DBCC, SCC, MCC) and multi-role types
 * arise; rtw89 derives them from the connected roles. The special-AP
 * flag rtw89 resets on a link (leak_ap) is not kept (see
 * rtwb_coex_set_policy_v1); the 5 GHz high-channel flag and link_mode_v0
 * are only read by rtw89's debugfs.
 */
static void
rtwb_coex_update_wl_info(struct rtwb_softc *sc,
    const struct rtwb_btc_wl_link_info *wl_linfo)
{
	struct rtwb_btc_wl_info *wl = &sc->sc_btc.wl;
	struct rtwb_btc_wl_role_info *r = &wl->role_info;
	struct rtwb_btc_wl_rlink *rl;
	uint32_t role_map = 0;
	uint8_t bg_mode = 0, link_mode_ori, mode;
	int cnt = 0, i;

	if (wl_linfo->phy != RTW89_PHY_0)
		return;

	rl = &r->rlink[wl_linfo->pid];
	rl->role = wl_linfo->role;
	rl->active = wl_linfo->active;
	rl->pid = wl_linfo->pid;
	rl->phy = wl_linfo->phy;
	rl->rf_band = wl_linfo->band;
	rl->ch = wl_linfo->ch;
	rl->bw = wl_linfo->bw;
	rl->mode = wl_linfo->mode;

	switch (wl_linfo->connected) {
	case MLME_NO_LINK:
		rl->connected = 0;
		break;
	case MLME_LINKED:
		rl->connected = 1;
		break;
	default:
		return;
	}

	wl->rf_band_map[RTW89_PHY_0] = 0;
	mode = BTC_WLINK_NOLINK;
	for (i = 0; i < RTW89_PORT_NUM; i++) {
		rl = &r->rlink[i];
		if (!rl->active || !rl->connected)
			continue;

		role_map |= BIT(rl->role);
		if ((rl->mode & BIT(BTC_WL_MODE_11B)) ||
		    (rl->mode & BIT(BTC_WL_MODE_11G)))
			bg_mode = 1;

		wl->rf_band_map[RTW89_PHY_0] |= BIT(rl->rf_band);
		if (cnt++ == 0)
			mode = rtwb_coex_get_role_link_mode(rl->role);
	}

	link_mode_ori = r->link_mode;
	wl->bg_mode = bg_mode;
	r->role_map = role_map;
	r->pta_req_band = RTW89_PHY_0;	/* no 0+2 for non-MLO */
	r->link_mode = mode;
	r->mrole_type = BTC_WLMROLE_NONE;

	if (r->link_mode != link_mode_ori) {
		r->link_mode_chg = 1;
		wl->link_mode_chg = 1;
	}
}

/*
 * rtw89_btc_ntfy_role_info and _ntfy_role_info, for the station states.
 * The station states describe the AP in sc_sta; the beacon and DTIM
 * periods, MAC ID and address rtw89 records are only read by its debugfs.
 */
void
rtwb_coex_ntfy_role_info(struct rtwb_softc *sc, uint8_t state)
{
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_wl_info *wl = &btc->wl;
	const struct rtwb_vif *vif = &sc->sc_vif;
	const struct rtwb_chan *chan = &sc->sc_chan;
	const struct rtwb_sta *sta = &sc->sc_sta;
	struct rtwb_btc_wl_link_info *r;
	int refresh_role = 0;

	if (vif->wifi_role >= RTW89_WIFI_ROLE_MLME_MAX ||
	    vif->port >= nitems(wl->rlink_info))
		return;

	r = &wl->rlink_info[vif->port];
	memset(r, 0, sizeof(*r));
	r->role = vif->wifi_role;
	r->phy = vif->phy_idx;
	r->pid = vif->port;
	r->active = 1;
	r->band = chan->band_type;
	r->ch = chan->channel;
	r->bw = chan->band_width;
	r->connected = state == BTC_ROLE_MSTS_STA_CONN_END ? MLME_LINKED :
	    MLME_NO_LINK;
	if (state == BTC_ROLE_MSTS_STA_CONN_START ||
	    state == BTC_ROLE_MSTS_STA_CONN_END ||
	    state == BTC_ROLE_MSTS_STA_DIS_CONN) {
		/* net80211 has no HE: BTC_WL_MODE_HE is never set. */
		if (sta->vht)
			r->mode |= BIT(BTC_WL_MODE_VHT);
		if (sta->ht)
			r->mode |= BIT(BTC_WL_MODE_HT);
	}

	switch (state) {
	case BTC_ROLE_START:
		return;
	case BTC_ROLE_STOP:
		r->active = 0;
		return;
	case BTC_ROLE_MSTS_STA_CONN_START:
		/*
		 * rtw89 keeps the TX limit's CMAC table overrides in the
		 * station link, which sta_add creates cleared.
		 */
		btc->cctl_tx_time = 0;
		btc->ampdu_max_time = 0;
		btc->cctl_tx_retry_limit = 0;
		btc->data_tx_cnt_lmt = 0;
		/* FALLTHROUGH */
	case BTC_ROLE_MSTS_STA_DIS_CONN:
		wl->transacting = 1;
		/* cancel and requeue coex_act1_work */
		task_del(sc->sc_taskq, &btc->act1_task);
		timeout_add_sec(&btc->act1_to, RTWB_COEX_ACT1_WORK_PERIOD);
		break;
	case BTC_ROLE_MSTS_STA_CONN_END:
		wl->transacting = 0;
		refresh_role = 1;
		break;
	default:	/* AP states: rtwb has no AP mode */
		return;
	}

	if (refresh_role) {
		rtwb_coex_update_wl_info(sc, r);
		rtwb_coex_fw_set_drv_info(sc, CXDRVINFO_ROLE);
	}

	rtwb_coex_run(sc, BTC_RSN_NTFY_ROLE_INFO);
}

/* rtw89_btc_ntfy_conn_rfk */
void
rtwb_coex_ntfy_conn_rfk(struct rtwb_softc *sc, int state)
{
	sc->sc_btc.wl.rfk_info.con_rfk = state;
}

struct rtwb_btc_wl_sta_iter_data {	/* struct rtw89_btc_wl_sta_iter_data */
	uint8_t		busy_all;
	uint8_t		dir_all;
	uint8_t		rssi_map_all;
	int		is_sta_change;
	int		is_traffic_change;
};

/*
 * __rtw89_btc_ntfy_wl_sta_iter for the station's link.
 *
 * rtw89 copies the vif's traffic statistics over the link's before it
 * reads the link's previous rates and levels. The vif's rates are never
 * set, so the previous rates read 0 and the previous levels are the
 * current ones: any known TX or RX rate counts as a traffic change, and
 * the RX rate drop count (used by BT FDD, not ported) never grows. rtwb
 * keeps that behaviour. The rates and levels rtw89 also copies to the
 * role and TRX information only reach the firmware in CXDRVINFO_TRX,
 * which this coex version lacks, so they are not kept.
 */
static void
rtwb_coex_ntfy_wl_sta_iter(struct rtwb_softc *sc,
    struct rtwb_btc_wl_sta_iter_data *d)
{
	/* rtw89_btc_8852b_wl_rssi_thres */
	static const uint8_t thres[BTC_WL_RSSI_THMAX] = { 70, 60, 50, 40 };
	struct rtwb_btc *btc = &sc->sc_btc;
	struct rtwb_btc_dm *dm = &btc->dm;
	const struct rtwb_traffic_stats *stats = &sc->sc_tfc;
	const struct rtwb_sta *sta = &sc->sc_sta;
	struct rtwb_btc_wl_link_info *link;
	uint8_t busy, dir, rssi_map = 0, *st;
	int i;

	if (sc->sc_vif.port >= nitems(btc->wl.rlink_info))
		return;
	link = &btc->wl.rlink_info[sc->sc_vif.port];
	if (link->connected == MLME_NO_LINK)
		return;

	link->rssi = (sta->avg_rssi >> 10) >> RSSI_FACTOR;
	for (i = 0; i < BTC_WL_RSSI_THMAX; i++) {
		st = &link->rssi_state[i];
		*st = rtwb_coex_update_rssi_state(*st, link->rssi, thres[i]);
		if (*st == BTC_RSSI_ST_LOW || *st == BTC_RSSI_ST_STAY_LOW)
			rssi_map |= BIT(i);
		if (btc->ant_type == BTC_ANT_DEDICATED &&
		    (*st == BTC_RSSI_ST_LOW || *st == BTC_RSSI_ST_HIGH))
			d->is_sta_change = 1;
	}
	d->rssi_map_all |= rssi_map;

	busy = stats->tx_tfc_lv != RTW89_TFC_IDLE ||
	    stats->rx_tfc_lv != RTW89_TFC_IDLE;
	dir = stats->tx_tfc_lv > stats->rx_tfc_lv ? RTW89_TFC_UL :
	    RTW89_TFC_DL;
	if (link->busy != busy || link->dir != dir) {
		d->is_sta_change = 1;
		link->busy = busy;
		link->dir = dir;
	}
	d->busy_all |= busy;
	d->dir_all |= BIT(dir);

	if (sta->ra_report.hw_rate != 0 || sta->rx_hw_rate != 0)
		d->is_traffic_change = 1;

	/* Rerun coex if the firmware read back other BB settings. */
	if ((dm->wl_btg_rx_rb != dm->wl_btg_rx &&
	    dm->wl_btg_rx_rb != BTC_BTGCTRL_BB_GNT_NOTFOUND) ||
	    (dm->wl_pre_agc_rb != dm->wl_pre_agc &&
	    dm->wl_pre_agc_rb != BTC_PREAGC_NOTFOUND))
		d->is_sta_change = 1;
}

/*
 * rtw89_btc_ntfy_wl_sta: Wi-Fi traffic and RSSI, from the track task
 * when the traffic level changes. As in rtw89, the busy scoreboard bit
 * is the state before this update. The notify counters rtw89 keeps are
 * only read by its debugfs.
 */
void
rtwb_coex_ntfy_wl_sta(struct rtwb_softc *sc)
{
	struct rtwb_btc_wl_info *wl = &sc->sc_btc.wl;
	struct rtwb_btc_wl_sta_iter_data d;
	int i;

	memset(&d, 0, sizeof(d));
	/* ieee80211_iterate_stations_atomic: the AP, from sta_add on */
	if (sc->sc_sta.added)
		rtwb_coex_ntfy_wl_sta_iter(sc, &d);

	/* set RSSI level 4 ~ 0 if rssi bit map match */
	wl->rssi_level = 0;
	for (i = BTC_WL_RSSI_THMAX; i > 0; i--) {
		if (d.rssi_map_all & BIT(i - 1)) {
			wl->rssi_level = i;
			break;
		}
	}

	rtwb_coex_write_scbd(sc, BTC_WSCB_WLBUSY, wl->busy);

	if (d.is_traffic_change)
		rtwb_coex_fw_set_drv_info(sc, CXDRVINFO_ROLE);
	if (d.is_sta_change) {
		wl->busy = d.busy_all;
		wl->traffic_dir = d.dir_all;
		rtwb_coex_run(sc, BTC_RSN_NTFY_WL_STA);
	}
}

/*
 * rtw89_btc_ntfy_preserve_bt_time: give BT airtime between calibrations
 * while it streams A2DP.
 */
void
rtwb_coex_ntfy_preserve_bt_time(struct rtwb_softc *sc, uint32_t ms)
{
	if (!sc->sc_btc.bt0.link_info.a2dp_exist)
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
