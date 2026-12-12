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
 * Baseband and RF: register access and parameter table loading (rtw89
 * phy.c, rtw8852b.c, rtw8852b_common.c).
 *
 * The tables are Realtek's, taken unmodified from the firmware file. Each
 * starts with "headline" entries naming the RFE type / chip cut variants
 * it carries; conditional blocks then select the entries for our board.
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

/* Table entry encoding (rtw89 phy.h). */
#define get_phy_headline(addr)		FIELD_GET(GENMASK(31, 28), addr)
#define get_phy_target(addr)		FIELD_GET(GENMASK(27, 0), addr)
#define get_phy_compare(rfe, cv)	(FIELD_PREP(GENMASK(23, 16), rfe) | \
					 FIELD_PREP(GENMASK(7, 0), cv))
#define get_phy_cond(addr)		FIELD_GET(GENMASK(31, 28), addr)
#define get_phy_cond_rfe(addr)		FIELD_GET(GENMASK(23, 16), addr)
#define get_phy_cond_cv(addr)		FIELD_GET(GENMASK(7, 0), addr)

/* enum rtw89_phy_bb_rxsc_start_idx */
#define RTW89_BB_RXSC_START_IDX_FULL	0
#define RTW89_BB_RXSC_START_IDX_20	1
#define RTW89_BB_RXSC_START_IDX_20_1	5
#define RTW89_BB_RXSC_START_IDX_40	9
#define RTW89_BB_RXSC_START_IDX_80	13

/* rtw8852b_chip_info.rf_base_addr */
static const uint32_t rtwb_rf_base_addr[RTWB_RF_PATH_NUM] = {
	0xe000, 0xf000
};

typedef void (*rtwb_phy_cfg_t)(struct rtwb_softc *,
    const struct rtwb_reg2_def *, int, void *);

/* rtw89_phy_check_swsi_busy */
static int
rtwb_phy_check_swsi_busy(struct rtwb_softc *sc)
{
	return rtwb_phy_read32_mask(sc, R_SWSI_V1, B_SWSI_W_BUSY_V1) ||
	    rtwb_phy_read32_mask(sc, R_SWSI_V1, B_SWSI_R_BUSY_V1);
}

/* read_poll_timeout_atomic(rtw89_phy_check_swsi_busy, ..., 1, 30, ...) */
static int
rtwb_phy_wait_swsi_idle(struct rtwb_softc *sc)
{
	int elapsed;

	for (elapsed = 0; rtwb_phy_check_swsi_busy(sc); elapsed++) {
		if (elapsed >= 30)
			return ETIMEDOUT;
		delay(1);
	}
	return 0;
}

/* rtw89_phy_read_rf: direct access through the RF register window. */
static uint32_t
rtwb_phy_read_rf(struct rtwb_softc *sc, int rf_path, uint32_t addr,
    uint32_t mask)
{
	uint32_t direct_addr;

	addr &= 0xff;
	direct_addr = rtwb_rf_base_addr[rf_path] + (addr << 2);
	mask &= RFREG_MASK;

	return rtwb_phy_read32_mask(sc, direct_addr, mask);
}

/* rtw89_phy_read_rf_a: access through the software serial interface. */
static uint32_t
rtwb_phy_read_rf_a(struct rtwb_softc *sc, int rf_path, uint32_t addr,
    uint32_t mask)
{
	uint32_t val;

	if (rtwb_phy_wait_swsi_idle(sc)) {
		printf("%s: read rf busy swsi\n", DEVNAME(sc));
		return INV_RF_DATA;
	}

	mask &= RFREG_MASK;

	val = FIELD_PREP(B_SWSI_READ_ADDR_PATH_V1, rf_path) |
	    FIELD_PREP(B_SWSI_READ_ADDR_ADDR_V1, addr);
	rtwb_phy_write32_mask(sc, R_SWSI_READ_ADDR_V1, B_SWSI_READ_ADDR_V1,
	    val);
	delay(2);

	if (rtwb_poll32(sc, R_SWSI_V1 + RTWB_PHY_CR_BASE,
	    B_SWSI_R_DATA_DONE_V1, B_SWSI_R_DATA_DONE_V1, 1, 30, NULL)) {
		printf("%s: read swsi busy\n", DEVNAME(sc));
		return INV_RF_DATA;
	}

	return rtwb_phy_read32_mask(sc, R_SWSI_V1, mask);
}

/* rtw89_phy_read_rf_v1 */
uint32_t
rtwb_phy_read_rf_v1(struct rtwb_softc *sc, int rf_path, uint32_t addr,
    uint32_t mask)
{
	if (rf_path < 0 || rf_path >= RTWB_RF_PATH_NUM) {
		printf("%s: unsupported rf path (%d)\n", DEVNAME(sc), rf_path);
		return INV_RF_DATA;
	}

	if (FIELD_GET(RTW89_RF_ADDR_ADSEL_MASK, addr))
		return rtwb_phy_read_rf(sc, rf_path, addr, mask);
	else
		return rtwb_phy_read_rf_a(sc, rf_path, addr, mask);
}

/* rtw89_phy_write_rf */
static int
rtwb_phy_write_rf(struct rtwb_softc *sc, int rf_path, uint32_t addr,
    uint32_t mask, uint32_t data)
{
	uint32_t direct_addr;

	addr &= 0xff;
	direct_addr = rtwb_rf_base_addr[rf_path] + (addr << 2);
	mask &= RFREG_MASK;

	rtwb_phy_write32_mask(sc, direct_addr, mask, data);

	/* delay to ensure writing properly */
	delay(1);
	return 0;
}

/* rtw89_phy_write_rf_a */
static int
rtwb_phy_write_rf_a(struct rtwb_softc *sc, int rf_path, uint32_t addr,
    uint32_t mask, uint32_t data)
{
	uint32_t val;
	int b_msk_en = 0;

	if (rtwb_phy_wait_swsi_idle(sc)) {
		printf("%s: write rf busy swsi\n", DEVNAME(sc));
		return ETIMEDOUT;
	}

	data &= RFREG_MASK;
	mask &= RFREG_MASK;

	if (mask != RFREG_MASK) {
		b_msk_en = 1;
		rtwb_phy_write32_mask(sc, R_SWSI_BIT_MASK_V1, RFREG_MASK, mask);
		data = (data << __builtin_ctz(mask)) & RFREG_MASK;
	}

	val = FIELD_PREP(B_SWSI_DATA_BIT_MASK_EN_V1, b_msk_en) |
	    FIELD_PREP(B_SWSI_DATA_PATH_V1, rf_path) |
	    FIELD_PREP(B_SWSI_DATA_ADDR_V1, addr) |
	    FIELD_PREP(B_SWSI_DATA_VAL_V1, data);

	rtwb_phy_write32_mask(sc, R_SWSI_DATA_V1, MASKDWORD, val);
	return 0;
}

/*
 * rtw89_phy_write_rf_v1: addresses with the ADSEL bit go through the
 * direct window, the others through SWSI.
 */
int
rtwb_phy_write_rf_v1(struct rtwb_softc *sc, int rf_path, uint32_t addr,
    uint32_t mask, uint32_t data)
{
	if (rf_path < 0 || rf_path >= RTWB_RF_PATH_NUM) {
		printf("%s: unsupported rf path (%d)\n", DEVNAME(sc), rf_path);
		return EINVAL;
	}

	if (FIELD_GET(RTW89_RF_ADDR_ADSEL_MASK, addr))
		return rtwb_phy_write_rf(sc, rf_path, addr, mask, data);
	else
		return rtwb_phy_write_rf_a(sc, rf_path, addr, mask, data);
}

/*
 * rtw89_phy_sel_headline: pick the headline (RFE type, chip cut) the
 * table's conditional blocks are compared against.
 */
static int
rtwb_phy_sel_headline(const struct rtwb_phy_table *tbl,
    uint32_t *headline_size, uint32_t *headline_idx, uint8_t rfe, uint8_t cv)
{
	uint32_t addr, compare, i;
	uint8_t rfe_para, cv_para, cv_max = 0;
	int case_matched = 0;

	for (i = 0; i < tbl->n_regs; i++) {
		addr = lemtoh32(&tbl->regs[i].addr);
		if (get_phy_headline(addr) != PHY_HEADLINE_VALID)
			break;
	}
	*headline_size = i;
	if (*headline_size == 0)
		return 0;

	/* case 1: RFE match, CV match */
	compare = get_phy_compare(rfe, cv);
	for (i = 0; i < *headline_size; i++) {
		addr = lemtoh32(&tbl->regs[i].addr);
		if (get_phy_target(addr) == compare) {
			*headline_idx = i;
			return 0;
		}
	}

	/* case 2: RFE match, CV don't care */
	compare = get_phy_compare(rfe, PHY_COND_DONT_CARE);
	for (i = 0; i < *headline_size; i++) {
		addr = lemtoh32(&tbl->regs[i].addr);
		if (get_phy_target(addr) == compare) {
			*headline_idx = i;
			return 0;
		}
	}

	/* case 3: RFE match, CV max in table */
	for (i = 0; i < *headline_size; i++) {
		addr = lemtoh32(&tbl->regs[i].addr);
		rfe_para = get_phy_cond_rfe(addr);
		cv_para = get_phy_cond_cv(addr);
		if (rfe_para == rfe && cv_para >= cv_max) {
			cv_max = cv_para;
			*headline_idx = i;
			case_matched = 1;
		}
	}
	if (case_matched)
		return 0;

	/* case 4: RFE don't care, CV max in table */
	for (i = 0; i < *headline_size; i++) {
		addr = lemtoh32(&tbl->regs[i].addr);
		rfe_para = get_phy_cond_rfe(addr);
		cv_para = get_phy_cond_cv(addr);
		if (rfe_para == PHY_COND_DONT_CARE && cv_para >= cv_max) {
			cv_max = cv_para;
			*headline_idx = i;
			case_matched = 1;
		}
	}
	if (case_matched)
		return 0;

	return EINVAL;
}

/*
 * rtw89_phy_init_reg (by_acv is false on the 8852B): run `config' on every
 * entry outside conditional blocks and inside the block that matches the
 * selected headline.
 */
static int
rtwb_phy_init_reg(struct rtwb_softc *sc, const struct rtwb_phy_table *tbl,
    rtwb_phy_cfg_t config, void *arg)
{
	struct rtwb_reg2_def reg;
	uint32_t headline_size = 0, headline_idx = 0;
	uint32_t target = 0, cfg_target, i;
	uint8_t rfe = sc->sc_efuse.rfe_type, cv = sc->sc_cv;
	int is_matched = 1, target_found = 0;

	if (tbl->n_regs == 0)
		return 0;
	if (rtwb_phy_sel_headline(tbl, &headline_size, &headline_idx, rfe,
	    cv)) {
		printf("%s: invalid PHY package: %d/%d\n", DEVNAME(sc),
		    rfe, cv);
		return EINVAL;
	}

	cfg_target = get_phy_target(lemtoh32(&tbl->regs[headline_idx].addr));
	for (i = headline_size; i < tbl->n_regs; i++) {
		reg.addr = lemtoh32(&tbl->regs[i].addr);
		reg.data = lemtoh32(&tbl->regs[i].data);
		switch (get_phy_cond(reg.addr)) {
		case PHY_COND_BRANCH_IF:
		case PHY_COND_BRANCH_ELIF:
			target = get_phy_target(reg.addr);
			break;
		case PHY_COND_BRANCH_ELSE:
			is_matched = 0;
			if (!target_found) {
				printf("%s: failed to load CR %x/%x\n",
				    DEVNAME(sc), reg.addr, reg.data);
				return EINVAL;
			}
			break;
		case PHY_COND_BRANCH_END:
			is_matched = 1;
			target_found = 0;
			break;
		case PHY_COND_CHECK:
			if (target_found) {
				is_matched = 0;
				break;
			}
			if (target == cfg_target) {
				is_matched = 1;
				target_found = 1;
			} else {
				is_matched = 0;
				target_found = 0;
			}
			break;
		default:
			if (is_matched)
				config(sc, &reg, tbl->rf_path, arg);
			break;
		}
	}
	return 0;
}

/* rtw89_phy_config_bb_reg (PHY_0) */
static void
rtwb_phy_config_bb_reg(struct rtwb_softc *sc, const struct rtwb_reg2_def *reg,
    int rf_path, void *arg)
{
	switch (reg->addr) {
	case 0xfe:
		delay(50 * 1000);
		break;
	case 0xfd:
		delay(5 * 1000);
		break;
	case 0xfc:
		delay(1000);
		break;
	case 0xfb:
		delay(50);
		break;
	case 0xfa:
		delay(5);
		break;
	case 0xf9:
		delay(1);
		break;
	default:
		if (reg->data != BYPASS_CR_DATA)
			rtwb_phy_write32(sc, reg->addr, reg->data);
		break;
	}
}

/*
 * BB gain table entries carry no register write; the address word encodes
 * what the data describes (union rtw89_phy_bb_gain_arg).
 */
#define BB_GAIN_ARG_TYPE(a)		((a) & 0xff)
#define BB_GAIN_ARG_RXSC_START(a)	((a) & 0x0f)
#define BB_GAIN_ARG_BW(a)		(((a) >> 4) & 0x0f)
#define BB_GAIN_ARG_PATH(a)		(((a) >> 8) & 0xff)
#define BB_GAIN_ARG_GAIN_BAND(a)	(((a) >> 16) & 0xff)
#define BB_GAIN_ARG_CFG_TYPE(a)		(((a) >> 24) & 0xff)

/* rtw89_phy_cfg_bb_gain_error */
static void
rtwb_phy_cfg_bb_gain_error(struct rtwb_softc *sc, uint32_t arg, uint32_t data)
{
	struct rtwb_bb_gain_info *gain = &sc->sc_bb_gain;
	uint8_t type = BB_GAIN_ARG_TYPE(arg);
	uint8_t path = BB_GAIN_ARG_PATH(arg);
	uint8_t gband = BB_GAIN_ARG_GAIN_BAND(arg);
	int i;

	switch (type) {
	case 0:
		for (i = 0; i < 4; i++, data >>= 8)
			gain->lna_gain[gband][path][i] = data & 0xff;
		break;
	case 1:
		for (i = 4; i < 7; i++, data >>= 8)
			gain->lna_gain[gband][path][i] = data & 0xff;
		break;
	case 2:
		for (i = 0; i < 2; i++, data >>= 8)
			gain->tia_gain[gband][path][i] = data & 0xff;
		break;
	default:
		printf("%s: bb gain error {0x%x:0x%x} with unknown type: %d\n",
		    DEVNAME(sc), arg, data, type);
		break;
	}
}

/* rtw89_phy_cfg_bb_rpl_ofst */
static void
rtwb_phy_cfg_bb_rpl_ofst(struct rtwb_softc *sc, uint32_t arg, uint32_t data)
{
	struct rtwb_bb_gain_info *gain = &sc->sc_bb_gain;
	uint8_t rxsc_start = BB_GAIN_ARG_RXSC_START(arg);
	uint8_t bw = BB_GAIN_ARG_BW(arg);
	uint8_t path = BB_GAIN_ARG_PATH(arg);
	uint8_t gband = BB_GAIN_ARG_GAIN_BAND(arg);
	int8_t *ofst;
	int i, n;

	switch (bw) {
	case RTW89_CHANNEL_WIDTH_20:
		gain->rpl_ofst_20[gband][path] = (int8_t)data;
		return;
	case RTW89_CHANNEL_WIDTH_40:
		ofst = gain->rpl_ofst_40[gband][path];
		if (rxsc_start == RTW89_BB_RXSC_START_IDX_FULL)
			n = 1;
		else if (rxsc_start == RTW89_BB_RXSC_START_IDX_20)
			n = 2;
		else
			return;
		break;
	case RTW89_CHANNEL_WIDTH_80:
		ofst = gain->rpl_ofst_80[gband][path];
		if (rxsc_start == RTW89_BB_RXSC_START_IDX_FULL)
			n = 1;
		else if (rxsc_start == RTW89_BB_RXSC_START_IDX_20)
			n = 4;
		else if (rxsc_start == RTW89_BB_RXSC_START_IDX_40)
			n = 2;
		else
			return;
		break;
	case RTW89_CHANNEL_WIDTH_160:
		ofst = gain->rpl_ofst_160[gband][path];
		if (rxsc_start == RTW89_BB_RXSC_START_IDX_FULL)
			n = 1;
		else if (rxsc_start == RTW89_BB_RXSC_START_IDX_20 ||
		    rxsc_start == RTW89_BB_RXSC_START_IDX_20_1 ||
		    rxsc_start == RTW89_BB_RXSC_START_IDX_40)
			n = 4;
		else if (rxsc_start == RTW89_BB_RXSC_START_IDX_80)
			n = 2;
		else
			return;
		break;
	default:
		printf("%s: bb rpl ofst {0x%x:0x%x} with unknown bw: %d\n",
		    DEVNAME(sc), arg, data, bw);
		return;
	}

	/* The full-band entry is the whole word, sub-bands one byte each. */
	if (rxsc_start == RTW89_BB_RXSC_START_IDX_FULL) {
		ofst[0] = (int8_t)data;
		return;
	}
	for (i = 0; i < n; i++, data >>= 8)
		ofst[rxsc_start + i] = (int8_t)(data & 0xff);
}

/* rtw89_phy_cfg_bb_gain_bypass */
static void
rtwb_phy_cfg_bb_gain_bypass(struct rtwb_softc *sc, uint32_t arg,
    uint32_t data)
{
	struct rtwb_bb_gain_info *gain = &sc->sc_bb_gain;
	uint8_t type = BB_GAIN_ARG_TYPE(arg);
	uint8_t path = BB_GAIN_ARG_PATH(arg);
	uint8_t gband = BB_GAIN_ARG_GAIN_BAND(arg);
	int i;

	switch (type) {
	case 0:
		for (i = 0; i < 4; i++, data >>= 8)
			gain->lna_gain_bypass[gband][path][i] = data & 0xff;
		break;
	case 1:
		for (i = 4; i < 7; i++, data >>= 8)
			gain->lna_gain_bypass[gband][path][i] = data & 0xff;
		break;
	default:
		printf("%s: bb gain bypass {0x%x:0x%x} with unknown type: %d\n",
		    DEVNAME(sc), arg, data, type);
		break;
	}
}

/* rtw89_phy_cfg_bb_gain_op1db */
static void
rtwb_phy_cfg_bb_gain_op1db(struct rtwb_softc *sc, uint32_t arg,
    uint32_t data)
{
	struct rtwb_bb_gain_info *gain = &sc->sc_bb_gain;
	uint8_t type = BB_GAIN_ARG_TYPE(arg);
	uint8_t path = BB_GAIN_ARG_PATH(arg);
	uint8_t gband = BB_GAIN_ARG_GAIN_BAND(arg);
	int i;

	switch (type) {
	case 0:
		for (i = 0; i < 4; i++, data >>= 8)
			gain->lna_op1db[gband][path][i] = data & 0xff;
		break;
	case 1:
		for (i = 4; i < 7; i++, data >>= 8)
			gain->lna_op1db[gband][path][i] = data & 0xff;
		break;
	case 2:
		for (i = 0; i < 4; i++, data >>= 8)
			gain->tia_lna_op1db[gband][path][i] = data & 0xff;
		break;
	case 3:
		for (i = 4; i < 8; i++, data >>= 8)
			gain->tia_lna_op1db[gband][path][i] = data & 0xff;
		break;
	default:
		printf("%s: bb gain op1db {0x%x:0x%x} with unknown type: %d\n",
		    DEVNAME(sc), arg, data, type);
		break;
	}
}

/* rtw89_phy_config_bb_gain_ax */
static void
rtwb_phy_config_bb_gain(struct rtwb_softc *sc, const struct rtwb_reg2_def *reg,
    int rf_path, void *arg)
{
	uint32_t a = reg->addr;

	if (BB_GAIN_ARG_GAIN_BAND(a) >= RTW89_BB_GAIN_BAND_NR)
		return;
	if (BB_GAIN_ARG_PATH(a) >= RTWB_RF_PATH_NUM)
		return;
	if (a >= 0xf9 && a <= 0xfe) {
		printf("%s: bb gain table with flow ctrl\n", DEVNAME(sc));
		return;
	}

	switch (BB_GAIN_ARG_CFG_TYPE(a)) {
	case 0:
		rtwb_phy_cfg_bb_gain_error(sc, a, reg->data);
		break;
	case 1:
		rtwb_phy_cfg_bb_rpl_ofst(sc, a, reg->data);
		break;
	case 2:
		rtwb_phy_cfg_bb_gain_bypass(sc, a, reg->data);
		break;
	case 3:
		rtwb_phy_cfg_bb_gain_op1db(sc, a, reg->data);
		break;
	case 4:
		/* This cfg_type is only used by rfe_type >= 50 with eFEM */
		if (sc->sc_efuse.rfe_type < 50)
			break;
		/* FALLTHROUGH */
	default:
		printf("%s: bb gain {0x%x:0x%x} with unknown cfg type: %d\n",
		    DEVNAME(sc), a, reg->data, BB_GAIN_ARG_CFG_TYPE(a));
		break;
	}
}

/* rtw8852bx_set_txpwr_ul_tb_offset (__rtw8852bx_set_txpwr_ul_tb_offset) */
static void
rtwb_phy_set_txpwr_ul_tb_offset(struct rtwb_softc *sc, int8_t pw_ofst)
{
	if (pw_ofst < -16 || pw_ofst > 15) {
		printf("%s: [ULTB] Err pwr_offset=%d\n", DEVNAME(sc), pw_ofst);
		return;
	}

	rtwb_write32_set(sc, R_AX_PWR_UL_TB_CTRL, B_AX_PWR_UL_TB_CTRL_EN);
	rtwb_write32_mask(sc, R_AX_PWR_UL_TB_1T, B_AX_PWR_UL_TB_1T_MASK,
	    pw_ofst);
	pw_ofst = MAX(pw_ofst - 3, -16);
	rtwb_write32_mask(sc, R_AX_PWR_UL_TB_2T, B_AX_PWR_UL_TB_2T_MASK,
	    pw_ofst);
}

/*
 * rtw89_chip_cfg_txpwr_ul_tb_offset, at association: the default offset
 * again for trigger-based uplink, which an HE AP may ask for.
 */
void
rtwb_phy_cfg_txpwr_ul_tb_offset(struct rtwb_softc *sc)
{
	if (sc->sc_sta.he)
		rtwb_phy_set_txpwr_ul_tb_offset(sc, 0);
}

/*
 * rtw89_phy_set_bss_color (__rtw89_phy_set_bss_color, PHY_0), at
 * association with an HE AP: its BSS color and our AID.
 */
void
rtwb_phy_set_bss_color(struct rtwb_softc *sc)
{
	const struct rtwb_vif *vif = &sc->sc_vif;

	if (!sc->sc_sta.he)
		return;
	rtwb_phy_write32_mask(sc, R_BSS_CLR_MAP_V1, B_BSS_CLR_MAP_VLD0, 1);
	rtwb_phy_write32_mask(sc, R_BSS_CLR_MAP_V1, B_BSS_CLR_MAP_TGT,
	    vif->bss_color);
	rtwb_phy_write32_mask(sc, R_BSS_CLR_MAP_V1, B_BSS_CLR_MAP_STAID,
	    vif->aid);
}

/* rtw8852bx_init_txpwr_unit (__rtw8852bx_init_txpwr_unit, PHY_0) */
static int
rtwb_phy_init_txpwr_unit(struct rtwb_softc *sc)
{
	int error;

	error = rtwb_mac_txpwr_write32(sc, R_AX_PWR_UL_CTRL2, 0x07763333);
	if (error)
		return error;
	error = rtwb_mac_txpwr_write32(sc, R_AX_PWR_COEXT_CTRL, 0x01ebf000);
	if (error)
		return error;
	error = rtwb_mac_txpwr_write32(sc, R_AX_PWR_UL_CTRL0, 0x0002f8ff);
	if (error)
		return error;

	rtwb_phy_set_txpwr_ul_tb_offset(sc, 0);
	return 0;
}

/* rtw8852bx_bb_reset_all (__rtw8852bx_bb_reset_all, PHY_0) */
static void
rtwb_phy_bb_reset_all(struct rtwb_softc *sc)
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

/* rtw89_phy_bb_reset: rtw8852b_bb_reset(PHY_0) */
static void
rtwb_phy_bb_reset(struct rtwb_softc *sc)
{
	rtwb_phy_write32_set(sc, R_P0_TXPW_RSTB, B_P0_TXPW_RSTB_MANON);
	rtwb_phy_write32_set(sc, R_P0_TSSI_TRK, B_P0_TSSI_TRK_EN);
	rtwb_phy_write32_set(sc, R_P1_TXPW_RSTB, B_P1_TXPW_RSTB_MANON);
	rtwb_phy_write32_set(sc, R_P1_TSSI_TRK, B_P1_TSSI_TRK_EN);
	rtwb_phy_bb_reset_all(sc);
	rtwb_phy_write32_clr(sc, R_P0_TXPW_RSTB, B_P0_TXPW_RSTB_MANON);
	rtwb_phy_write32_clr(sc, R_P0_TSSI_TRK, B_P0_TSSI_TRK_EN);
	rtwb_phy_write32_clr(sc, R_P1_TXPW_RSTB, B_P1_TXPW_RSTB_MANON);
	rtwb_phy_write32_clr(sc, R_P1_TSSI_TRK, B_P1_TSSI_TRK_EN);
}

/*
 * rtw89_phy_init_bb_reg: BB parameters, TX power unit, BB gain info, then
 * a BB reset.
 */
int
rtwb_phy_init_bb_reg(struct rtwb_softc *sc)
{
	const struct rtwb_fw_elm_info *ei = &sc->sc_fw.elm;
	int error;

	error = rtwb_phy_init_reg(sc, &ei->bb_tbl, rtwb_phy_config_bb_reg,
	    NULL);
	if (error)
		return error;

	if ((error = rtwb_phy_init_txpwr_unit(sc)) != 0)
		return error;

	error = rtwb_phy_init_reg(sc, &ei->bb_gain, rtwb_phy_config_bb_gain,
	    NULL);
	if (error)
		return error;

	rtwb_phy_bb_reset(sc);
	return 0;
}

/* rtw89_phy_nctl_poll */
static uint32_t
rtwb_phy_nctl_poll(struct rtwb_softc *sc)
{
	rtwb_phy_write32(sc, 0x8080, 0x4);
	delay(1);
	return rtwb_phy_read32(sc, 0x8080);
}

/* rtw89_phy_preinit_rf_nctl_ax (8852B) */
static void
rtwb_phy_preinit_rf_nctl(struct rtwb_softc *sc)
{
	int elapsed;

	/* IQK/DPK clock & reset */
	rtwb_phy_write32_set(sc, R_IOQ_IQK_DPK, 0x3);
	rtwb_phy_write32_set(sc, R_GNT_BT_WGT_EN, 0x1);
	rtwb_phy_write32_set(sc, R_P0_PATH_RST, 0x8000000);
	rtwb_phy_write32_set(sc, R_P1_PATH_RST, 0x8000000);
	rtwb_phy_write32_set(sc, R_IOQ_IQK_DPK, 0x2);

	/* check 0x8080 */
	rtwb_phy_write32(sc, R_NCTL_CFG, 0x8);

	/* read_poll_timeout(rtw89_phy_nctl_poll, ..., 10, 1000, ...) */
	for (elapsed = 0; rtwb_phy_nctl_poll(sc) != 0x4; elapsed += 10) {
		if (elapsed >= 1000) {
			printf("%s: failed to poll nctl block\n", DEVNAME(sc));
			break;
		}
		delay(10);
	}
}

/*
 * rtw89_phy_init_rf_nctl: NCTL (calibration engine) parameters from the
 * firmware file; the 8852B has no post table.
 */
int
rtwb_phy_init_rf_nctl(struct rtwb_softc *sc)
{
	rtwb_phy_preinit_rf_nctl(sc);

	return rtwb_phy_init_reg(sc, &sc->sc_fw.elm.rf_nctl,
	    rtwb_phy_config_bb_reg, NULL);
}

/* rtw89_phy_cofig_rf_reg_store */
static void
rtwb_phy_config_rf_reg_store(struct rtwb_softc *sc,
    const struct rtwb_reg2_def *reg, int rf_path, struct rtwb_rf_reg_info *info)
{
	uint16_t idx = info->curr_idx % RTW89_H2C_RF_PAGE_SIZE;
	uint8_t page = info->curr_idx / RTW89_H2C_RF_PAGE_SIZE;

	if (page >= RTW89_H2C_RF_PAGE_NUM) {
		printf("%s: RF parameters exceed size. path=%d, idx=%d\n",
		    DEVNAME(sc), rf_path, info->curr_idx);
		return;
	}

	info->h2c[page][idx] = htole32((reg->addr << 20) | reg->data);
	info->curr_idx++;
}

/* rtw89_phy_config_rf_reg_v1 */
static void
rtwb_phy_config_rf_reg_v1(struct rtwb_softc *sc,
    const struct rtwb_reg2_def *reg, int rf_path, void *arg)
{
	if (reg->addr == 0xfe) {
		delay(50 * 1000);
		return;
	}

	rtwb_phy_write_rf_v1(sc, rf_path, reg->addr, RFREG_MASK, reg->data);

	if (reg->addr < 0x100)
		return;

	rtwb_phy_config_rf_reg_store(sc, reg, rf_path, arg);
}

/* rtw89_phy_config_rf_reg_fw: send the stored values, one H2C per page. */
static int
rtwb_phy_config_rf_reg_fw(struct rtwb_softc *sc, struct rtwb_rf_reg_info *info)
{
	uint16_t remain = info->curr_idx, len = 0;
	uint8_t i;
	int error = 0;

	if (remain > RTW89_H2C_RF_PAGE_NUM * RTW89_H2C_RF_PAGE_SIZE) {
		printf("%s: rf reg h2c total len %d larger than %d\n",
		    DEVNAME(sc), remain,
		    RTW89_H2C_RF_PAGE_NUM * RTW89_H2C_RF_PAGE_SIZE);
		error = EINVAL;
		goto out;
	}

	for (i = 0; i < RTW89_H2C_RF_PAGE_NUM && remain; i++, remain -= len) {
		len = MIN(remain, RTW89_H2C_RF_PAGE_SIZE);
		error = rtwb_fw_h2c_rf_reg(sc, info, len * 4, i);
		if (error)
			goto out;
	}
out:
	info->curr_idx = 0;
	return error;
}

/*
 * rtw89_phy_init_rf_reg(rtwdev, false): write each path's RF parameters
 * and hand the same values to the firmware.
 */
int
rtwb_phy_init_rf_reg(struct rtwb_softc *sc)
{
	const struct rtwb_phy_table *tbl;
	struct rtwb_rf_reg_info *info;
	int path, error = 0;

	info = malloc(sizeof(*info), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (info == NULL)
		return ENOMEM;

	for (path = RF_PATH_A; path < RTWB_RF_PATH_NUM; path++) {
		tbl = &sc->sc_fw.elm.rf_radio[path];
		info->rf_path = tbl->rf_path;
		error = rtwb_phy_init_reg(sc, tbl, rtwb_phy_config_rf_reg_v1,
		    info);
		if (error)
			break;

		if (rtwb_phy_config_rf_reg_fw(sc, info))
			printf("%s: rf path %d reg h2c config failed\n",
			    DEVNAME(sc), info->rf_path);
	}
	free(info, M_DEVBUF, sizeof(*info));
	return error;
}

/*
 * Rate adaptation (rtw89 phy.c): the firmware picks the TX rates of a
 * station's data frames from the rate mask and capabilities given here.
 */

/* get_mcs_ra_mask: VHT or HE MCS map to rate mask bits */
static uint64_t
rtwb_phy_get_mcs_ra_mask(uint16_t mcs_map, uint8_t highest_mcs, uint8_t gap)
{
	uint64_t ra_mask = 0;
	uint8_t mcs_cap;
	int i, nss;

	for (i = 0, nss = 12; i < 4; i++, mcs_map >>= 2, nss += 12) {
		mcs_cap = mcs_map & 0x3;
		switch (mcs_cap) {
		case 2:
			ra_mask |= GENMASK_ULL(highest_mcs, 0) << nss;
			break;
		case 1:
			ra_mask |= GENMASK_ULL(highest_mcs - gap, 0) << nss;
			break;
		case 0:
			ra_mask |= GENMASK_ULL(highest_mcs - gap * 2, 0) << nss;
			break;
		default:
			break;
		}
	}

	return ra_mask;
}

#define RA_FLOOR_TABLE_SIZE	7
#define RA_FLOOR_UP_GAP		3

/* rtw89_phy_ra_mask_rssi */
static uint64_t
rtwb_phy_ra_mask_rssi(uint8_t rssi, uint8_t ratr_state)
{
	uint8_t rssi_lv_t[RA_FLOOR_TABLE_SIZE] = {30, 44, 48, 52, 56, 60, 100};
	uint8_t rssi_lv = 0;
	int i;

	rssi >>= 1;
	for (i = 0; i < RA_FLOOR_TABLE_SIZE; i++) {
		if (i >= ratr_state)
			rssi_lv_t[i] += RA_FLOOR_UP_GAP;
		if (rssi < rssi_lv_t[i]) {
			rssi_lv = i;
			break;
		}
	}
	if (rssi_lv == 0)
		return 0xffffffffffffffffULL;
	else if (rssi_lv == 1)
		return 0xfffffffffffffff0ULL;
	else if (rssi_lv == 2)
		return 0xffffffffffffefe0ULL;
	else if (rssi_lv == 3)
		return 0xffffffffffffcfc0ULL;
	else if (rssi_lv == 4)
		return 0xffffffffffff8f80ULL;
	else
		return 0xffffffffffff0f00ULL;
}

/* rtw89_phy_ra_mask_recover */
static uint64_t
rtwb_phy_ra_mask_recover(uint64_t ra_mask, uint64_t ra_mask_bak)
{
	if ((ra_mask & ~(RA_MASK_CCK_RATES | RA_MASK_OFDM_RATES)) == 0)
		ra_mask |= (ra_mask_bak &
		    ~(RA_MASK_CCK_RATES | RA_MASK_OFDM_RATES));

	if (ra_mask == 0)
		ra_mask |= (ra_mask_bak &
		    (RA_MASK_CCK_RATES | RA_MASK_OFDM_RATES));

	return ra_mask;
}

/* rtw89_sta_has_beamformer_cap */
int
rtwb_sta_has_beamformer_cap(const struct rtwb_sta *sta)
{
	if (sta->vht_cap & (IEEE80211_VHTCAP_MU_BEAMFORMER |
	    IEEE80211_VHTCAP_SU_BEAMFORMER))
		return 1;
	return sta->he &&
	    ((sta->he_phy_cap[3] & RTWB_HE_PHY3_SU_BEAMFORMER) ||
	    (sta->he_phy_cap[4] & RTWB_HE_PHY4_MU_BEAMFORMER));
}

/*
 * rtw89_phy_ra_sta_update for a station without EHT. No bitrate mask is
 * ever configured (use_cfg_mask, rate_pattern), so the HE GI and LTF are
 * fixed at 2xLTF with 0.8 us GI (rtw89_phy_ra_gi_ltf); there is no P2P,
 * and the station's bandwidth is the channel's: rtwb_bss_chan chooses
 * it from what both sides support, which mac80211 keeps per station.
 */
static void
rtwb_phy_ra_sta_update(struct rtwb_softc *sc, int csi)
{
	static const uint64_t rtwb_ra_mask_ht_rates[4] = {
		RA_MASK_HT_1SS_RATES, RA_MASK_HT_2SS_RATES,
		RA_MASK_HT_3SS_RATES, RA_MASK_HT_4SS_RATES
	};
	static const uint64_t rtwb_ra_mask_vht_rates[4] = {
		RA_MASK_VHT_1SS_RATES, RA_MASK_VHT_2SS_RATES,
		RA_MASK_VHT_3SS_RATES, RA_MASK_VHT_4SS_RATES
	};
	static const uint64_t rtwb_ra_mask_he_rates[4] = {
		RA_MASK_HE_1SS_RATES, RA_MASK_HE_2SS_RATES,
		RA_MASK_HE_3SS_RATES, RA_MASK_HE_4SS_RATES
	};
	struct rtwb_sta *sta = &sc->sc_sta;
	struct rtwb_ra_info *ra = &sta->ra;
	const uint64_t *high_rate_masks = rtwb_ra_mask_ht_rates;
	uint8_t rssi = sta->avg_rssi >> 10;	/* ewma_rssi_read */
	uint8_t bw = sc->sc_chan.band_width;
	uint64_t ra_mask = 0, ra_mask_bak, mask;
	uint8_t mode = 0, csi_mode = RTW89_RA_RPT_MODE_LEGACY;
	uint8_t stbc_en = 0, ldpc_en = 0, fix_giltf = 0;
	int i, sgi, fix_giltf_en = 0;

	memset(ra, 0, sizeof(*ra));
	/* Set the ra mask from sta's capability */
	if (sta->he) {
		mode |= RTW89_RA_MODE_HE;
		csi_mode = RTW89_RA_RPT_MODE_HE;
		/* get_he_ra_mask: MCS11, MCS9, MCS7 (no 160 MHz) */
		ra_mask |= rtwb_phy_get_mcs_ra_mask(sta->he_rx_mcs_80, 11, 2);
		high_rate_masks = rtwb_ra_mask_he_rates;
		if (sta->he_phy_cap[2] & RTWB_HE_PHY2_STBC_RX_UNDER_80MHZ)
			stbc_en = 1;
		if (sta->he_phy_cap[1] & RTWB_HE_PHY1_LDPC_CODING_IN_PAYLOAD)
			ldpc_en = 1;
		fix_giltf_en = 1;
		fix_giltf = RTW89_GILTF_2XHE08;
	} else if (sta->vht) {
		mode |= RTW89_RA_MODE_VHT;
		csi_mode = RTW89_RA_RPT_MODE_VHT;
		/* MCS9 (non-20MHz), MCS8, MCS7 */
		if (bw == RTW89_CHANNEL_WIDTH_20)
			ra_mask |= rtwb_phy_get_mcs_ra_mask(sta->vht_rx_mcs_map,
			    8, 1);
		else
			ra_mask |= rtwb_phy_get_mcs_ra_mask(sta->vht_rx_mcs_map,
			    9, 1);
		high_rate_masks = rtwb_ra_mask_vht_rates;
		if (sta->vht_cap & IEEE80211_VHTCAP_RX_STBC_SS_MASK)
			stbc_en = 1;
		if (sta->vht_cap & IEEE80211_VHTCAP_RX_LDPC)
			ldpc_en = 1;
	} else if (sta->ht) {
		mode |= RTW89_RA_MODE_HT;
		csi_mode = RTW89_RA_RPT_MODE_HT;
		ra_mask |= ((uint64_t)sta->ht_rx_mask[3] << 48) |
		    ((uint64_t)sta->ht_rx_mask[2] << 36) |
		    ((uint64_t)sta->ht_rx_mask[1] << 24) |
		    ((uint64_t)sta->ht_rx_mask[0] << 12);
		high_rate_masks = rtwb_ra_mask_ht_rates;
		if (sta->ht_cap & IEEE80211_HTCAP_RXSTBC_MASK)
			stbc_en = 1;
		if (sta->ht_cap & IEEE80211_HTCAP_LDPC)
			ldpc_en = 1;
	}

	if (sc->sc_chan.band_type == RTW89_BAND_2G) {
		ra_mask |= sta->supp_rates;
		if (sta->supp_rates & 0xf)
			mode |= RTW89_RA_MODE_CCK;
		if (sta->supp_rates & 0xff0)
			mode |= RTW89_RA_MODE_OFDM;
	} else {
		ra_mask |= (uint64_t)sta->supp_rates << 4;
		mode |= RTW89_RA_MODE_OFDM;
	}

	ra_mask_bak = ra_mask;

	if (mode >= RTW89_RA_MODE_HT) {
		mask = 0;
		for (i = 0; i < sc->sc_tx_nss; i++)
			mask |= high_rate_masks[i];
		if (mode & RTW89_RA_MODE_OFDM)
			mask |= RA_MASK_SUBOFDM_RATES;
		if (mode & RTW89_RA_MODE_CCK)
			mask |= RA_MASK_SUBCCK_RATES;
		ra_mask &= mask;
	} else if (mode & RTW89_RA_MODE_OFDM) {
		ra_mask &= (RA_MASK_OFDM_RATES | RA_MASK_SUBCCK_RATES);
	}

	if (mode != RTW89_RA_MODE_CCK)
		ra_mask &= rtwb_phy_ra_mask_rssi(rssi, 0);

	ra_mask = rtwb_phy_ra_mask_recover(ra_mask, ra_mask_bak);

	switch (bw) {
	case RTW89_CHANNEL_WIDTH_80:
		sgi = sta->vht && (sta->vht_cap & IEEE80211_VHTCAP_SGI80);
		break;
	case RTW89_CHANNEL_WIDTH_40:
		sgi = sta->ht && (sta->ht_cap & IEEE80211_HTCAP_SGI40);
		break;
	default:
		bw = RTW89_CHANNEL_WIDTH_20;
		sgi = sta->ht && (sta->ht_cap & IEEE80211_HTCAP_SGI20);
		break;
	}

	if (sta->he_phy_cap[3] & RTWB_HE_PHY3_DCM_MAX_CONST_RX_16_QAM)
		ra->dcm_cap = 1;

	ra->bw_cap = bw;
	ra->er_cap = sta->er_cap;
	ra->mode_ctrl = mode;
	ra->macid = sta->mac_id;
	ra->stbc_cap = stbc_en;
	ra->ldpc_cap = ldpc_en;
	ra->ss_num = MIN(sta->rx_nss, sc->sc_tx_nss) - 1;
	ra->en_sgi = sgi;
	ra->ra_mask = ra_mask;
	ra->fix_giltf_en = fix_giltf_en;
	ra->fix_giltf = fix_giltf;
	ra->partial_bw_er = sta->he &&
	    (sta->he_phy_cap[6] & RTWB_HE_PHY6_PARTIAL_BW_EXT_RANGE);
	ra->band = sc->sc_chan.band_type;

	if (!csi)
		return;

	ra->fixed_csi_rate_en = 0;
	ra->ra_csi_rate_en = 1;
	ra->cr_tbl_sel = 0;
	ra->band_num = sc->sc_vif.phy_idx;
	ra->csi_bw = bw;
	ra->csi_gi_ltf = RTW89_GILTF_LGI_4XHE32;
	ra->csi_mcs_ss_idx = 5;
	ra->csi_mode = csi_mode;
}

/*
 * rtw89_phy_ra_recalc_agg_limit: rate adaptation may aggregate up to the
 * smallest TX Block Ack window in use, or 64 frames without any (one
 * station, no DBCC).
 */
void
rtwb_phy_ra_recalc_agg_limit(struct rtwb_softc *sc)
{
	struct rtwb_sta *sta = &sc->sc_sta;
	uint16_t agg_num = UINT16_MAX;
	int tid;

	for (tid = 0; tid < IEEE80211_NUM_TID; tid++)
		if (sta->ampdu_map & (1 << tid))
			agg_num = MIN(agg_num, sta->ampdu_agg_num[tid]);

	if (agg_num == UINT16_MAX)
		agg_num = 0x3f;
	else
		agg_num = MIN(MAX(agg_num, 1), 256) - 1;

	rtwb_write32_mask(sc, R_AX_AMPDU_AGG_LIMIT,
	    B_AX_RA_TRY_RATE_AGG_LMT_MASK, agg_num);
}

/*
 * rtw89_phy_ra_update (rtw89_phy_ra_update_sta with
 * IEEE80211_RC_SUPP_RATES_CHANGED), every track period: rebuild the RA
 * parameters, which follow the RSSI, and hand them to the firmware.
 * mac80211 iterates the stations it has added to the driver; the AP
 * gets its rate parameters at association, so rtwb starts then.
 */
void
rtwb_phy_ra_update(struct rtwb_softc *sc)
{
	struct rtwb_sta *sta = &sc->sc_sta;
	struct rtwb_ra_info *ra = &sta->ra;

	if (!sta->assoc)
		return;

	rtwb_phy_ra_sta_update(sc, 0);
	ra->upd_mask = 1;
	rtwb_fw_h2c_ra(sc, ra, 0);
}

/*
 * rtw89_phy_ra_update_sta with IEEE80211_RC_BW_CHANGED: the station's
 * bandwidth changed with the channel's.
 */
void
rtwb_phy_ra_bw_changed(struct rtwb_softc *sc)
{
	struct rtwb_sta *sta = &sc->sc_sta;
	struct rtwb_ra_info *ra = &sta->ra;

	if (!sta->assoc)
		return;

	rtwb_phy_ra_sta_update(sc, 0);
	ra->upd_bw_nss_mask = 1;
	rtwb_fw_h2c_ra(sc, ra, 0);
}

/* rtw89_phy_ra_assoc */
void
rtwb_phy_ra_assoc(struct rtwb_softc *sc)
{
	struct rtwb_sta *sta = &sc->sc_sta;
	struct rtwb_ra_info *ra = &sta->ra;
	uint8_t rssi = (sta->avg_rssi >> 10) >> RSSI_FACTOR;
	int csi;

	csi = rtwb_sta_has_beamformer_cap(sta);
	rtwb_phy_ra_sta_update(sc, csi);

	if (rssi > 40)
		ra->init_rate_lv = 1;
	else if (rssi > 20)
		ra->init_rate_lv = 2;
	else if (rssi > 1)
		ra->init_rate_lv = 3;
	else
		ra->init_rate_lv = 0;
	ra->upd_all = 1;
	DPRINTF(("%s: ra assoc: macid = %d, mode = %d, bw = %d, nss = %d, "
	    "lv = %d, mask %llx\n", DEVNAME(sc), ra->macid, ra->mode_ctrl,
	    ra->bw_cap, ra->ss_num, ra->init_rate_lv, ra->ra_mask));

	rtwb_fw_h2c_ra(sc, ra, csi);
}

/*
 * Mirror the firmware's TX rate into the BSS node for ifconfig's media
 * line (ieee80211_media_status reads ni_txmcs, or ni_txrate for a
 * non-HT node); net80211 rate adaptation is not used.
 */
static void
rtwb_phy_ra_rpt_to_node(struct rtwb_softc *sc,
    const struct rtwb_ra_report *rpt)
{
	/* RTW89_HW_RATE_CCK1..OFDM54 in 500 kb/s units */
	static const uint8_t legacy_rate[] = {
		2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108
	};
	struct ieee80211_node *ni = sc->sc_ic.ic_bss;
	struct ieee80211_rateset *rs = &ni->ni_rates;
	int i;

	switch (rpt->mode) {
	case RTW89_RA_RPT_MODE_LEGACY:
		for (i = 0; i < rs->rs_nrates; i++) {
			if ((rs->rs_rates[i] & IEEE80211_RATE_VAL) ==
			    legacy_rate[rpt->mcs]) {
				ni->ni_txrate = i;
				break;
			}
		}
		break;
	case RTW89_RA_RPT_MODE_HT:
		ni->ni_txmcs = rpt->mcs;
		break;
	default:	/* VHT, HE */
		ni->ni_txmcs = rpt->mcs;
		ni->ni_vht_ss = rpt->nss;
		ni->ni_he_ss = rpt->nss;
		break;
	}
}

/*
 * cfg80211_calculate_bitrate for an HT, VHT or HE rate of the RA report,
 * in 100 kb/s, at 20, 40 or 80 MHz (0 otherwise).
 */
static u_int
rtwb_phy_ra_bitrate(const struct rtwb_ra_report *rpt)
{
	/* cfg80211_calculate_bitrate_vht: 1 SS, long GI, in 100 b/s */
	static const uint32_t vht[3][12] = {
		{ 65000, 130000, 195000, 260000, 390000, 520000, 585000,
		  650000, 780000, 867000, 975000, 1083000 },
		{ 135000, 270000, 405000, 540000, 810000, 1080000, 1215000,
		  1350000, 1620000, 1800000, 2025000, 2250000 },
		{ 293000, 585000, 878000, 1170000, 1755000, 2340000, 2633000,
		  2925000, 3510000, 3900000, 4388000, 4875000 },
	};
	/* cfg80211_calculate_bitrate_he: rates_242/484/996 by GI */
	static const uint32_t he[3][3] = {
		{ 114711111, 108333333, 97500000 },
		{ 229411111, 216666666, 195000000 },
		{ 480388888, 453700000, 408333333 },
	};
	static const uint32_t he_div[12] = { 102399, 51201, 34134, 25599,
	    17067, 12801, 11377, 10239, 8532, 7680, 6828, 6144 };
	uint64_t r;
	u_int gi;

	if (rpt->bw > RTW89_CHANNEL_WIDTH_80)
		return 0;
	switch (rpt->mode) {
	case RTW89_RA_RPT_MODE_HT:	/* cfg80211_calculate_bitrate_ht */
		if (rpt->bw > RTW89_CHANNEL_WIDTH_40 || rpt->mcs >= 32)
			return 0;
		r = vht[rpt->bw][rpt->mcs & 7] * 100 * ((rpt->mcs >> 3) + 1);
		break;
	case RTW89_RA_RPT_MODE_VHT:
		if (rpt->mcs > 11)
			return 0;
		r = (uint64_t)vht[rpt->bw][rpt->mcs] * 100 * rpt->nss;
		break;
	case RTW89_RA_RPT_MODE_HE:
		if (rpt->mcs > 11)
			return 0;
		/* rtw89's he_gi: 0.8, 1.6 or 3.2 us */
		if (rpt->gi_ltf == RTW89_GILTF_2XHE08 ||
		    rpt->gi_ltf == RTW89_GILTF_1XHE08)
			gi = 0;
		else if (rpt->gi_ltf == RTW89_GILTF_2XHE16 ||
		    rpt->gi_ltf == RTW89_GILTF_1XHE16)
			gi = 1;
		else
			gi = 2;
		r = (uint64_t)he[rpt->bw][gi] * 6144 / he_div[rpt->mcs] *
		    rpt->nss / 8;
		return r / 10000;
	default:
		return 0;
	}
	if (rpt->gi_ltf)	/* short GI */
		r = r / 9 * 10;
	return (r + 50000) / 100000;
}

/*
 * get_max_amsdu_len: the A-MSDU size mac80211 may build at the rate the
 * firmware reports (agg.max_rc_amsdu_len), from 1 (none) up to the
 * chip's max_amsdu_limit.
 */
static uint16_t
rtwb_phy_max_amsdu_len(const struct rtwb_ra_report *rpt)
{
	u_int bit_rate = rtwb_phy_ra_bitrate(rpt);

	/* lower than ofdm, do not aggregate; nor at legacy rates */
	if (bit_rate < 550 || rpt->might_fallback_legacy)
		return 1;
	/* lower than 20M vht 2ss mcs8, make it small */
	if (bit_rate < 1800)
		return 1200;
	/* lower than 40M vht 2ss mcs9, make it medium */
	if (bit_rate < 4000)
		return 2600;
	/* not yet 80M vht 2ss mcs8/9, make it twice regular packet size */
	if (bit_rate < 7000)
		return 3500;
	return RTWB_MAX_AMSDU_LIMIT;
}

/*
 * __rtw89_phy_c2h_ra_rpt_iter (AX format) for the station: what rate
 * the firmware transmits at, and from it the A-MSDU length limit of the
 * TX path (rtwb_tx_amsdu).
 */
void
rtwb_phy_c2h_ra_rpt(struct rtwb_softc *sc, const uint8_t *buf, uint32_t len)
{
	struct rtwb_sta *sta = &sc->sc_sta;
	struct rtwb_ra_report rpt;
	uint32_t w2, w3;
	uint8_t rate;

	if (len < RTW89_C2H_HEADER_LEN + 8 || !sta->added)
		return;
	w2 = lemtoh32(buf + RTW89_C2H_HEADER_LEN);
	w3 = lemtoh32(buf + RTW89_C2H_HEADER_LEN + 4);
	if (FIELD_GET(RTW89_C2H_RA_RPT_W2_MACID, w2) != sta->mac_id)
		return;

	memset(&rpt, 0, sizeof(rpt));
	rate = FIELD_GET(RTW89_C2H_RA_RPT_W3_MCSNSS, w3);
	rpt.bw = FIELD_GET(RTW89_C2H_RA_RPT_W3_BW, w3);
	rpt.gi_ltf = FIELD_GET(RTW89_C2H_RA_RPT_W3_GILTF, w3);
	rpt.mode = FIELD_GET(RTW89_C2H_RA_RPT_W3_MD_SEL, w3);

	switch (rpt.mode) {
	case RTW89_RA_RPT_MODE_LEGACY:
		/* rtw89_legacy_rate_to_bitrate */
		if (rate > RTW89_HW_RATE_OFDM54)
			return;
		rpt.mcs = rate;
		rpt.might_fallback_legacy = 1;
		break;
	case RTW89_RA_RPT_MODE_HT:
		rpt.mcs = FIELD_GET(RTW89_RA_RATE_MASK_HT_MCS, rate);
		rpt.might_fallback_legacy = (rpt.mcs & 0x07) <= 2;
		break;
	default:	/* VHT, HE */
		rpt.mcs = FIELD_GET(RTW89_RA_RATE_MASK_MCS, rate);
		rpt.nss = FIELD_GET(RTW89_RA_RATE_MASK_NSS, rate) + 1;
		rpt.might_fallback_legacy = rpt.mcs <= 2;
		break;
	}
	rpt.hw_rate = FIELD_PREP(RTW89_HW_RATE_MASK_MOD, rpt.mode) |
	    FIELD_PREP(RTW89_HW_RATE_MASK_VAL, rate);
	rpt.valid = 1;
	sta->max_rc_amsdu_len = rtwb_phy_max_amsdu_len(&rpt);

	if (memcmp(&rpt, &sta->ra_report, sizeof(rpt)) != 0 &&
	    (sc->sc_ic.ic_if.if_flags & IFF_DEBUG))
		printf("%s: tx rate: mode %u mcs %u nss %u bw %u gi_ltf %u, "
		    "rssi %d dBm\n", DEVNAME(sc), rpt.mode, rpt.mcs, rpt.nss,
		    rpt.bw, rpt.gi_ltf,
		    RTWB_RSSI_RAW_TO_DBM(sta->avg_rssi >> 10));
	sta->ra_report = rpt;
	rtwb_phy_ra_rpt_to_node(sc, &rpt);
}
