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
 * RF calibration (rtw89 rtw8852b_rfk.c, rtw8852b_rfk_table.c).
 *
 * At start-up the driver runs the calibrations that don't depend on a
 * channel (rtw8852b_rfk_init): DPD backoff, RC calibration, DAC/ADC DC
 * offset calibration and RX DC offset calibration. Results are read back
 * from the hardware, so register values written from them differ from
 * run to run.
 *
 * Some rtw89 debug messages read registers; rtw89 evaluates them when
 * built with debug messages, as in the reference trace, so those reads
 * are kept. RF reads through SWSI are register writes too.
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

#define ADDC_T_AVG		100

/* rtw8852b_rfk_table.c */
static const struct rtwb_reg5_def rtw8852b_afe_init_defs[] = {
	RFK_WM(0xC0D4, 0xffffffff, 0x4486888c),
	RFK_WM(0xC0D8, 0xffffffff, 0xc6ba10e0),
	RFK_WM(0xc0dc, 0xffffffff, 0x30c52868),
	RFK_WM(0xc0e0, 0xffffffff, 0x05008128),
	RFK_WM(0xc0e4, 0xffffffff, 0x0000272b),
	RFK_WM(0xC1D4, 0xffffffff, 0x4486888c),
	RFK_WM(0xC1D8, 0xffffffff, 0xc6ba10e0),
	RFK_WM(0xc1dc, 0xffffffff, 0x30c52868),
	RFK_WM(0xc1e0, 0xffffffff, 0x05008128),
	RFK_WM(0xc1e4, 0xffffffff, 0x0000272b),
};

static const struct rtwb_reg5_def rtw8852b_check_addc_defs_a[] = {
	RFK_WM(0x20f4, BIT(24), 0x0),
	RFK_WM(0x20f8, 0x80000000, 0x1),
	RFK_WM(0x20f0, 0xff0000, 0x1),
	RFK_WM(0x20f0, 0xf00, 0x2),
	RFK_WM(0x20f0, 0xf, 0x0),
	RFK_WM(0x20f0, 0xc0, 0x2),
};

static const struct rtwb_reg5_def rtw8852b_check_addc_defs_b[] = {
	RFK_WM(0x20f4, BIT(24), 0x0),
	RFK_WM(0x20f8, 0x80000000, 0x1),
	RFK_WM(0x20f0, 0xff0000, 0x1),
	RFK_WM(0x20f0, 0xf00, 0x2),
	RFK_WM(0x20f0, 0xf, 0x0),
	RFK_WM(0x20f0, 0xc0, 0x3),
};

static const struct rtwb_reg5_def rtw8852b_check_dadc_en_defs_a[] = {
	RFK_WM(0x032C, BIT(30), 0x0),
	RFK_WM(0x030C, 0x0f000000, 0xf),
	RFK_WM(0x030C, 0x0f000000, 0x3),
	RFK_WM(0x032C, BIT(16), 0x0),
	RFK_WM(0x12dc, BIT(0), 0x1),
	RFK_WM(0x12e8, BIT(2), 0x1),
	RFK_WRF(RF_PATH_A, 0x8f, BIT(13), 0x1),
};

static const struct rtwb_reg5_def rtw8852b_check_dadc_en_defs_b[] = {
	RFK_WM(0x032C, BIT(30), 0x0),
	RFK_WM(0x030C, 0x0f000000, 0xf),
	RFK_WM(0x030C, 0x0f000000, 0x3),
	RFK_WM(0x032C, BIT(16), 0x0),
	RFK_WM(0x32dc, BIT(0), 0x1),
	RFK_WM(0x32e8, BIT(2), 0x1),
	RFK_WRF(RF_PATH_B, 0x8f, BIT(13), 0x1),
};

static const struct rtwb_reg5_def rtw8852b_check_dadc_dis_defs_a[] = {
	RFK_WM(0x12dc, BIT(0), 0x0),
	RFK_WM(0x12e8, BIT(2), 0x0),
	RFK_WRF(RF_PATH_A, 0x8f, BIT(13), 0x0),
	RFK_WM(0x032C, BIT(16), 0x1),
};

static const struct rtwb_reg5_def rtw8852b_check_dadc_dis_defs_b[] = {
	RFK_WM(0x32dc, BIT(0), 0x0),
	RFK_WM(0x32e8, BIT(2), 0x0),
	RFK_WRF(RF_PATH_B, 0x8f, BIT(13), 0x0),
	RFK_WM(0x032C, BIT(16), 0x1),
};

static const struct rtwb_reg5_def rtw8852b_dack_s0_1_defs[] = {
	RFK_WM(0x12A0, BIT(15), 0x1),
	RFK_WM(0x12A0, 0x00007000, 0x3),
	RFK_WM(0x12B8, BIT(30), 0x1),
	RFK_WM(0x030C, BIT(28), 0x1),
	RFK_WM(0x032C, 0x80000000, 0x0),
	RFK_WM(0xC0D8, BIT(16), 0x1),
	RFK_WM(0xc0dc, 0x0c000000, 0x3),
	RFK_WM(0xC004, BIT(30), 0x0),
	RFK_WM(0xc024, BIT(30), 0x0),
	RFK_WM(0xC004, 0x3ff00000, 0x30),
	RFK_WM(0xC004, 0xc0000000, 0x0),
	RFK_WM(0xC004, BIT(17), 0x1),
	RFK_WM(0xc024, BIT(17), 0x1),
	RFK_WM(0xc00c, BIT(2), 0x0),
	RFK_WM(0xc02c, BIT(2), 0x0),
	RFK_WM(0xC004, BIT(0), 0x1),
	RFK_WM(0xc024, BIT(0), 0x1),
	RFK_DELAY(1),
};

static const struct rtwb_reg5_def rtw8852b_dack_s0_2_defs[] = {
	RFK_WM(0xc0dc, 0x0c000000, 0x0),
	RFK_WM(0xc00c, BIT(2), 0x1),
	RFK_WM(0xc02c, BIT(2), 0x1),
};

static const struct rtwb_reg5_def rtw8852b_dack_s0_3_defs[] = {
	RFK_WM(0xC004, BIT(0), 0x0),
	RFK_WM(0xc024, BIT(0), 0x0),
	RFK_WM(0xC0D8, BIT(16), 0x0),
	RFK_WM(0x12A0, BIT(15), 0x0),
	RFK_WM(0x12A0, 0x00007000, 0x7),
};

static const struct rtwb_reg5_def rtw8852b_dack_s1_1_defs[] = {
	RFK_WM(0x32a0, BIT(15), 0x1),
	RFK_WM(0x32a0, 0x7000, 0x3),
	RFK_WM(0x32B8, BIT(30), 0x1),
	RFK_WM(0x030C, BIT(28), 0x1),
	RFK_WM(0x032C, 0x80000000, 0x0),
	RFK_WM(0xC1D8, BIT(16), 0x1),
	RFK_WM(0xc1dc, 0x0c000000, 0x3),
	RFK_WM(0xc104, BIT(30), 0x0),
	RFK_WM(0xc124, BIT(30), 0x0),
	RFK_WM(0xc104, 0x3ff00000, 0x30),
	RFK_WM(0xc104, 0xc0000000, 0x0),
	RFK_WM(0xc104, BIT(17), 0x1),
	RFK_WM(0xc124, BIT(17), 0x1),
	RFK_WM(0xc10c, BIT(2), 0x0),
	RFK_WM(0xc12c, BIT(2), 0x0),
	RFK_WM(0xc104, BIT(0), 0x1),
	RFK_WM(0xc124, BIT(0), 0x1),
	RFK_DELAY(1),
};

static const struct rtwb_reg5_def rtw8852b_dack_s1_2_defs[] = {
	RFK_WM(0xc1dc, 0x0c000000, 0x0),
	RFK_WM(0xc10c, BIT(2), 0x1),
	RFK_WM(0xc12c, BIT(2), 0x1),
	RFK_DELAY(1),
};

static const struct rtwb_reg5_def rtw8852b_dack_s1_3_defs[] = {
	RFK_WM(0xc104, BIT(0), 0x0),
	RFK_WM(0xc124, BIT(0), 0x0),
	RFK_WM(0xC1D8, BIT(16), 0x0),
	RFK_WM(0x32a0, BIT(15), 0x0),
	RFK_WM(0x32a0, 0x7000, 0x7),
};

static const uint32_t rtw8852b_backup_bb_regs[BACKUP_BB_REGS_NR] = {
	0x2344, 0x5800, 0x7800
};
static const uint32_t rtw8852b_backup_rf_regs[BACKUP_RF_REGS_NR] = {
	0xde, 0xdf, 0x8b, 0x90, 0x97, 0x85, 0x1e, 0x0, 0x2, 0x5, 0x10005
};

/* rtw89_rfk_parser */
void
rtwb_rfk_parse(struct rtwb_softc *sc, const struct rtwb_reg5_def *p,
    size_t n)
{
	const struct rtwb_reg5_def *end = p + n;

	for (; p < end; p++) {
		switch (p->flag) {
		case RTW89_RFK_F_WRF:
			rtwb_phy_write_rf_v1(sc, p->path, p->addr, p->mask,
			    p->data);
			break;
		case RTW89_RFK_F_WM:
			rtwb_phy_write32_mask(sc, p->addr, p->mask, p->data);
			break;
		case RTW89_RFK_F_WS:
			rtwb_phy_write32_set(sc, p->addr, p->mask);
			break;
		case RTW89_RFK_F_WC:
			rtwb_phy_write32_clr(sc, p->addr, p->mask);
			break;
		case RTW89_RFK_F_DELAY:
			delay(p->data);
			break;
		}
	}
}

/* _rfk_backup_bb_reg */
void
rtwb_rfk_backup_bb_reg(struct rtwb_softc *sc, uint32_t *val)
{
	int i;

	for (i = 0; i < BACKUP_BB_REGS_NR; i++)
		val[i] = rtwb_phy_read32_mask(sc, rtw8852b_backup_bb_regs[i],
		    MASKDWORD);
}

/* _rfk_backup_rf_reg */
void
rtwb_rfk_backup_rf_reg(struct rtwb_softc *sc, uint32_t *val, int path)
{
	int i;

	for (i = 0; i < BACKUP_RF_REGS_NR; i++)
		val[i] = rtwb_phy_read_rf_v1(sc, path,
		    rtw8852b_backup_rf_regs[i], RFREG_MASK);
}

/* _rfk_restore_bb_reg */
void
rtwb_rfk_restore_bb_reg(struct rtwb_softc *sc, const uint32_t *val)
{
	int i;

	for (i = 0; i < BACKUP_BB_REGS_NR; i++)
		rtwb_phy_write32_mask(sc, rtw8852b_backup_bb_regs[i],
		    MASKDWORD, val[i]);
}

/* _rfk_restore_rf_reg */
void
rtwb_rfk_restore_rf_reg(struct rtwb_softc *sc, const uint32_t *val,
    int path)
{
	int i;

	for (i = 0; i < BACKUP_RF_REGS_NR; i++)
		rtwb_phy_write_rf_v1(sc, path, rtw8852b_backup_rf_regs[i],
		    RFREG_MASK, val[i]);
}

/* _rfk_rf_direct_cntrl */
void
rtwb_rfk_rf_direct_cntrl(struct rtwb_softc *sc, int path, int is_bybb)
{
	rtwb_phy_write_rf_v1(sc, path, RR_RSV1, RR_RSV1_RST, is_bybb ? 1 : 0);
}

/* _rfk_drf_direct_cntrl */
void
rtwb_rfk_drf_direct_cntrl(struct rtwb_softc *sc, int path, int is_bybb)
{
	rtwb_phy_write_rf_v1(sc, path, RR_BBDC, RR_BBDC_SEL, is_bybb ? 1 : 0);
}

/* _kpath: DBCC is never enabled, so calibrate both paths. */
uint8_t
rtwb_rfk_kpath(struct rtwb_softc *sc)
{
	return RF_AB;
}

/* FIELD_GET_SIGNED of the 12-bit field at `shift' in `v'. */
static int32_t
rtwb_rfk_get_s12(uint32_t v, int shift)
{
	return (int32_t)(((v >> shift) & 0xfff) << 20) >> 20;
}

/* _set_dpd_backoff */
static void
rtwb_rfk_set_dpd_backoff(struct rtwb_softc *sc, int phy)
{
	struct rtwb_rfk *rfk = &sc->sc_rfk;
	uint8_t tx_scale, ofdm_bkof, path, kpath;

	kpath = rtwb_rfk_kpath(sc);

	ofdm_bkof = rtwb_phy_read32_mask(sc, R_DPD_BF + (phy << 13),
	    B_DPD_BF_OFDM);
	tx_scale = rtwb_phy_read32_mask(sc, R_DPD_BF + (phy << 13),
	    B_DPD_BF_SCA);

	if (ofdm_bkof + tx_scale >= 44) {
		/* move dpd backoff to bb, and set dpd backoff to 0 */
		rfk->dpk.dpk_gs[phy] = 0x7f;
		for (path = 0; path < RF_PATH_NUM_8852B; path++) {
			if (!(kpath & BIT(path)))
				continue;
			rtwb_phy_write32_mask(sc, R_DPD_CH0A + (path << 8),
			    B_DPD_CFG, 0x7f7f7f);
		}
	} else
		rfk->dpk.dpk_gs[phy] = 0x5b;
}

/* _rck */
static void
rtwb_rfk_rck(struct rtwb_softc *sc, int path)
{
	uint32_t rf_reg5, rck_val, val;
	int elapsed;

	rf_reg5 = rtwb_phy_read_rf_v1(sc, path, RR_RSV1, RFREG_MASK);

	rtwb_phy_write_rf_v1(sc, path, RR_RSV1, RR_RSV1_RST, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_MOD, RR_MOD_MASK, RR_MOD_V_RX);

	val = rtwb_phy_read_rf_v1(sc, path, RR_MOD, RFREG_MASK);
	DPRINTF(("%s: [RCK] S%d RF0x00 = 0x%05x\n", DEVNAME(sc), path, val));

	/* RCK trigger */
	rtwb_phy_write_rf_v1(sc, path, RR_RCKC, RFREG_MASK, 0x00240);

	/* read_poll_timeout_atomic(rtw89_read_rf, ..., 2, 30, ...) */
	for (elapsed = 0;
	    rtwb_phy_read_rf_v1(sc, path, RR_RCKS, BIT(3)) == 0;
	    elapsed += 2) {
		if (elapsed >= 30) {
			DPRINTF(("%s: [RCK] S%d timeout\n", DEVNAME(sc),
			    path));
			break;
		}
		delay(2);
	}

	rck_val = rtwb_phy_read_rf_v1(sc, path, RR_RCKC, RR_RCKC_CA);

	rtwb_phy_write_rf_v1(sc, path, RR_RCKC, RFREG_MASK, rck_val);
	rtwb_phy_write_rf_v1(sc, path, RR_RSV1, RFREG_MASK, rf_reg5);

	val = rtwb_phy_read_rf_v1(sc, path, RR_RCKC, RFREG_MASK);
	DPRINTF(("%s: [RCK] S%d rck_val 0x%x, RF 0x1b = 0x%x\n",
	    DEVNAME(sc), path, rck_val, val));
}

/* _afe_init */
static void
rtwb_rfk_afe_init(struct rtwb_softc *sc)
{
	rtwb_write32(sc, R_AX_PHYREG_SET, 0xf);

	rtwb_rfk_parser(sc, rtw8852b_afe_init_defs);
}

/* _drck */
static void
rtwb_rfk_drck(struct rtwb_softc *sc)
{
	uint32_t rck_d, val;

	rtwb_phy_write32_mask(sc, R_DRCK_V1, B_DRCK_V1_KICK, 0x1);

	if (rtwb_poll32(sc, R_DRCK_RS + RTWB_PHY_CR_BASE, B_DRCK_RS_DONE,
	    B_DRCK_RS_DONE, 1, 10000, NULL))
		DPRINTF(("%s: [DACK] DRCK timeout\n", DEVNAME(sc)));

	rtwb_phy_write32_mask(sc, R_DRCK_V1, B_DRCK_V1_KICK, 0x0);
	rtwb_phy_write32_mask(sc, R_DRCK_FH, B_DRCK_LAT, 0x1);
	delay(1);
	rtwb_phy_write32_mask(sc, R_DRCK_FH, B_DRCK_LAT, 0x0);
	rck_d = rtwb_phy_read32_mask(sc, R_DRCK_RS, B_DRCK_RS_LPS);
	rtwb_phy_write32_mask(sc, R_DRCK_V1, B_DRCK_V1_SEL, 0x0);
	rtwb_phy_write32_mask(sc, R_DRCK_V1, B_DRCK_V1_CV, rck_d);

	val = rtwb_phy_read32_mask(sc, R_DRCK_V1, MASKDWORD);
	DPRINTF(("%s: [DACK] 0xc0cc = 0x%x\n", DEVNAME(sc), val));
}

/* _addck_backup */
static void
rtwb_rfk_addck_backup(struct rtwb_softc *sc)
{
	struct rtwb_dack_info *dack = &sc->sc_rfk.dack;

	rtwb_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0, 0x0);
	dack->addck_d[0][0] = rtwb_phy_read32_mask(sc, R_ADDCKR0,
	    B_ADDCKR0_A0);
	dack->addck_d[0][1] = rtwb_phy_read32_mask(sc, R_ADDCKR0,
	    B_ADDCKR0_A1);

	rtwb_phy_write32_mask(sc, R_ADDCK1, B_ADDCK1, 0x0);
	dack->addck_d[1][0] = rtwb_phy_read32_mask(sc, R_ADDCKR1,
	    B_ADDCKR1_A0);
	dack->addck_d[1][1] = rtwb_phy_read32_mask(sc, R_ADDCKR1,
	    B_ADDCKR1_A1);
}

/* _addck_reload */
static void
rtwb_rfk_addck_reload(struct rtwb_softc *sc)
{
	struct rtwb_dack_info *dack = &sc->sc_rfk.dack;

	/* S0 */
	rtwb_phy_write32_mask(sc, R_ADDCK0D, B_ADDCK0D_VAL,
	    dack->addck_d[0][0]);
	rtwb_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0_VAL,
	    dack->addck_d[0][1] >> 6);
	rtwb_phy_write32_mask(sc, R_ADDCK0D, B_ADDCK0D_VAL2,
	    dack->addck_d[0][1] & 0x3f);
	rtwb_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0_MAN, 0x3);

	/* S1 */
	rtwb_phy_write32_mask(sc, R_ADDCK1D, B_ADDCK1D_VAL,
	    dack->addck_d[1][0]);
	rtwb_phy_write32_mask(sc, R_ADDCK1, B_ADDCK0_VAL,
	    dack->addck_d[1][1] >> 6);
	rtwb_phy_write32_mask(sc, R_ADDCK1D, B_ADDCK1D_VAL2,
	    dack->addck_d[1][1] & 0x3f);
	rtwb_phy_write32_mask(sc, R_ADDCK1, B_ADDCK1_MAN, 0x3);
}

/* _dack_backup_s0 */
static void
rtwb_rfk_dack_backup_s0(struct rtwb_softc *sc)
{
	struct rtwb_dack_info *dack = &sc->sc_rfk.dack;
	int i;

	rtwb_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x1);

	for (i = 0; i < RTW89_DACK_MSBK_NR; i++) {
		rtwb_phy_write32_mask(sc, R_DCOF0, B_DCOF0_V, i);
		dack->msbk_d[0][0][i] = rtwb_phy_read32_mask(sc, R_DACK_S0P2,
		    B_DACK_S0M0);
		rtwb_phy_write32_mask(sc, R_DCOF8, B_DCOF8_V, i);
		dack->msbk_d[0][1][i] = rtwb_phy_read32_mask(sc, R_DACK_S0P3,
		    B_DACK_S0M1);
	}

	dack->biask_d[0][0] = rtwb_phy_read32_mask(sc, R_DACK_BIAS00,
	    B_DACK_BIAS00);
	dack->biask_d[0][1] = rtwb_phy_read32_mask(sc, R_DACK_BIAS01,
	    B_DACK_BIAS01);

	dack->dadck_d[0][0] = rtwb_phy_read32_mask(sc, R_DACK_DADCK00,
	    B_DACK_DADCK00);
	dack->dadck_d[0][1] = rtwb_phy_read32_mask(sc, R_DACK_DADCK01,
	    B_DACK_DADCK01);
}

/* _dack_backup_s1 */
static void
rtwb_rfk_dack_backup_s1(struct rtwb_softc *sc)
{
	struct rtwb_dack_info *dack = &sc->sc_rfk.dack;
	int i;

	rtwb_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x1);

	for (i = 0; i < RTW89_DACK_MSBK_NR; i++) {
		rtwb_phy_write32_mask(sc, R_DACK10, B_DACK10, i);
		dack->msbk_d[1][0][i] = rtwb_phy_read32_mask(sc, R_DACK10S,
		    B_DACK10S);
		rtwb_phy_write32_mask(sc, R_DACK11, B_DACK11, i);
		dack->msbk_d[1][1][i] = rtwb_phy_read32_mask(sc, R_DACK11S,
		    B_DACK11S);
	}

	dack->biask_d[1][0] = rtwb_phy_read32_mask(sc, R_DACK_BIAS10,
	    B_DACK_BIAS10);
	dack->biask_d[1][1] = rtwb_phy_read32_mask(sc, R_DACK_BIAS11,
	    B_DACK_BIAS11);

	dack->dadck_d[1][0] = rtwb_phy_read32_mask(sc, R_DACK_DADCK10,
	    B_DACK_DADCK10);
	dack->dadck_d[1][1] = rtwb_phy_read32_mask(sc, R_DACK_DADCK11,
	    B_DACK_DADCK11);
}

/* _check_addc: average the ADC DC offset (debug output only). */
static void
rtwb_rfk_check_addc(struct rtwb_softc *sc, int path)
{
	int32_t dc_re = 0, dc_im = 0;
	uint32_t tmp;
	int i;

	if (path == RF_PATH_A)
		rtwb_rfk_parser(sc, rtw8852b_check_addc_defs_a);
	else
		rtwb_rfk_parser(sc, rtw8852b_check_addc_defs_b);

	for (i = 0; i < ADDC_T_AVG; i++) {
		tmp = rtwb_phy_read32_mask(sc, R_DBG32_D, MASKDWORD);
		dc_re += rtwb_rfk_get_s12(tmp, 12);
		dc_im += rtwb_rfk_get_s12(tmp, 0);
	}

	dc_re /= ADDC_T_AVG;
	dc_im /= ADDC_T_AVG;
	DPRINTF(("%s: [DACK] S%d, dc_re = 0x%x, dc_im = 0x%x\n",
	    DEVNAME(sc), path, dc_re, dc_im));
}

/* _addck */
static void
rtwb_rfk_addck(struct rtwb_softc *sc)
{
	struct rtwb_dack_info *dack = &sc->sc_rfk.dack;

	/* S0 */
	rtwb_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0_MAN, 0x0);
	rtwb_phy_write32_mask(sc, R_PATH1_SAMPL_DLY_T_V1, 0x30, 0x0);
	rtwb_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x1);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_ADCCLK, 0x0);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_FLTRST, 0x0);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_FLTRST, 0x1);
	rtwb_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0xf);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_EN, 0x0);
	rtwb_phy_write32_mask(sc, R_PATH0_SAMPL_DLY_T_V1, BIT(1), 0x1);
	rtwb_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0x3);

	rtwb_rfk_check_addc(sc, RF_PATH_A);

	rtwb_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0_TRG, 0x1);
	rtwb_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0_TRG, 0x0);
	delay(1);
	rtwb_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0, 0x1);

	if (rtwb_poll32(sc, R_ADDCKR0 + RTWB_PHY_CR_BASE, BIT(0), BIT(0),
	    1, 10000, NULL)) {
		DPRINTF(("%s: [DACK] S0 ADDCK timeout\n", DEVNAME(sc)));
		dack->addck_timeout[0] = 1;
	}

	rtwb_rfk_check_addc(sc, RF_PATH_A);

	rtwb_phy_write32_mask(sc, R_PATH0_SAMPL_DLY_T_V1, BIT(1), 0x0);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_EN, 0x1);
	rtwb_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0xc);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_ADCCLK, 0x1);
	rtwb_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x0);

	/* S1 */
	rtwb_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x1);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_ADCCLK, 0x0);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_FLTRST, 0x0);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_FLTRST, 0x1);
	rtwb_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0xf);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_EN, 0x0);
	rtwb_phy_write32_mask(sc, R_PATH1_SAMPL_DLY_T_V1, BIT(1), 0x1);
	rtwb_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0x3);

	rtwb_rfk_check_addc(sc, RF_PATH_B);

	rtwb_phy_write32_mask(sc, R_ADDCK1, B_ADDCK1_TRG, 0x1);
	rtwb_phy_write32_mask(sc, R_ADDCK1, B_ADDCK1_TRG, 0x0);
	delay(1);
	rtwb_phy_write32_mask(sc, R_ADDCK1, B_ADDCK1, 0x1);

	if (rtwb_poll32(sc, R_ADDCKR1 + RTWB_PHY_CR_BASE, BIT(0), BIT(0),
	    1, 10000, NULL)) {
		DPRINTF(("%s: [DACK] S1 ADDCK timeout\n", DEVNAME(sc)));
		dack->addck_timeout[1] = 1;
	}

	rtwb_rfk_check_addc(sc, RF_PATH_B);

	rtwb_phy_write32_mask(sc, R_PATH1_SAMPL_DLY_T_V1, BIT(1), 0x0);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_EN, 0x1);
	rtwb_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0xc);
	rtwb_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_ADCCLK, 0x1);
	rtwb_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x0);
}

/* _check_dadc */
static void
rtwb_rfk_check_dadc(struct rtwb_softc *sc, int path)
{
	if (path == RF_PATH_A)
		rtwb_rfk_parser(sc, rtw8852b_check_dadc_en_defs_a);
	else
		rtwb_rfk_parser(sc, rtw8852b_check_dadc_en_defs_b);

	rtwb_rfk_check_addc(sc, path);

	if (path == RF_PATH_A)
		rtwb_rfk_parser(sc, rtw8852b_check_dadc_dis_defs_a);
	else
		rtwb_rfk_parser(sc, rtw8852b_check_dadc_dis_defs_b);
}

/* _dack_s0_check_done */
static int
rtwb_rfk_dack_s0_check_done(struct rtwb_softc *sc, int part1)
{
	if (part1) {
		if (rtwb_phy_read32_mask(sc, R_DACK_S0P0, B_DACK_S0P0_OK) == 0 ||
		    rtwb_phy_read32_mask(sc, R_DACK_S0P1, B_DACK_S0P1_OK) == 0)
			return 0;
	} else {
		if (rtwb_phy_read32_mask(sc, R_DACK_S0P2, B_DACK_S0P2_OK) == 0 ||
		    rtwb_phy_read32_mask(sc, R_DACK_S0P3, B_DACK_S0P3_OK) == 0)
			return 0;
	}
	return 1;
}

/* _dack_s1_check_done */
static int
rtwb_rfk_dack_s1_check_done(struct rtwb_softc *sc, int part1)
{
	if (part1) {
		if (rtwb_phy_read32_mask(sc, R_DACK_S1P0, B_DACK_S1P0_OK) == 0 &&
		    rtwb_phy_read32_mask(sc, R_DACK_S1P1, B_DACK_S1P1_OK) == 0)
			return 0;
	} else {
		if (rtwb_phy_read32_mask(sc, R_DACK10S, B_DACK_S1P2_OK) == 0 &&
		    rtwb_phy_read32_mask(sc, R_DACK11S, B_DACK_S1P3_OK) == 0)
			return 0;
	}
	return 1;
}

/*
 * read_poll_timeout_atomic(_dack_sN_check_done, done, done, 1, 10000, ...)
 */
static int
rtwb_rfk_dack_wait(struct rtwb_softc *sc,
    int (*check_done)(struct rtwb_softc *, int), int part1)
{
	int elapsed;

	for (elapsed = 0; !check_done(sc, part1); elapsed++) {
		if (elapsed >= 10000)
			return ETIMEDOUT;
		delay(1);
	}
	return 0;
}

/* _dack_s0 */
static void
rtwb_rfk_dack_s0(struct rtwb_softc *sc)
{
	struct rtwb_dack_info *dack = &sc->sc_rfk.dack;

	rtwb_rfk_parser(sc, rtw8852b_dack_s0_1_defs);

	if (rtwb_rfk_dack_wait(sc, rtwb_rfk_dack_s0_check_done, 1)) {
		DPRINTF(("%s: [DACK] S0 MSBK timeout\n", DEVNAME(sc)));
		dack->msbk_timeout[0] = 1;
	}

	rtwb_rfk_parser(sc, rtw8852b_dack_s0_2_defs);

	if (rtwb_rfk_dack_wait(sc, rtwb_rfk_dack_s0_check_done, 0)) {
		DPRINTF(("%s: [DACK] S0 DADCK timeout\n", DEVNAME(sc)));
		dack->dadck_timeout[0] = 1;
	}

	rtwb_rfk_parser(sc, rtw8852b_dack_s0_3_defs);

	rtwb_rfk_dack_backup_s0(sc);
	rtwb_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x0);
}

/* _dack_s1 */
static void
rtwb_rfk_dack_s1(struct rtwb_softc *sc)
{
	struct rtwb_dack_info *dack = &sc->sc_rfk.dack;

	rtwb_rfk_parser(sc, rtw8852b_dack_s1_1_defs);

	if (rtwb_rfk_dack_wait(sc, rtwb_rfk_dack_s1_check_done, 1)) {
		DPRINTF(("%s: [DACK] S1 MSBK timeout\n", DEVNAME(sc)));
		dack->msbk_timeout[1] = 1;
	}

	rtwb_rfk_parser(sc, rtw8852b_dack_s1_2_defs);

	if (rtwb_rfk_dack_wait(sc, rtwb_rfk_dack_s1_check_done, 0)) {
		DPRINTF(("%s: [DACK] S1 DADCK timeout\n", DEVNAME(sc)));
		dack->dadck_timeout[1] = 1;
	}

	rtwb_rfk_parser(sc, rtw8852b_dack_s1_3_defs);

	rtwb_rfk_check_dadc(sc, RF_PATH_B);
	rtwb_rfk_dack_backup_s1(sc);
	rtwb_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x0);
}

/* _dac_cal (force = false; _dack_dump only logs) */
static void
rtwb_rfk_dac_cal(struct rtwb_softc *sc)
{
	struct rtwb_dack_info *dack = &sc->sc_rfk.dack;
	uint32_t rf0_0, rf1_0;

	dack->dack_done = 0;

	rf0_0 = rtwb_phy_read_rf_v1(sc, RF_PATH_A, RR_MOD, RFREG_MASK);
	rf1_0 = rtwb_phy_read_rf_v1(sc, RF_PATH_B, RR_MOD, RFREG_MASK);
	rtwb_rfk_afe_init(sc);
	rtwb_rfk_drck(sc);

	rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_RSV1, RR_RSV1_RST, 0x0);
	rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_RSV1, RR_RSV1_RST, 0x0);
	rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_MOD, RFREG_MASK, 0x337e1);
	rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_MOD, RFREG_MASK, 0x337e1);
	rtwb_rfk_addck(sc);
	rtwb_rfk_addck_backup(sc);
	rtwb_rfk_addck_reload(sc);

	rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_MODOPT, RFREG_MASK, 0x0);
	rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_MODOPT, RFREG_MASK, 0x0);
	rtwb_rfk_dack_s0(sc);
	rtwb_rfk_dack_s1(sc);
	DPRINTF(("%s: [DACK] S0 ADC_DCK ic 0x%x qc 0x%x, "
	    "S1 ADC_DCK ic 0x%x qc 0x%x\n", DEVNAME(sc),
	    dack->addck_d[0][0], dack->addck_d[0][1],
	    dack->addck_d[1][0], dack->addck_d[1][1]));
	dack->dack_done = 1;

	rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_MOD, RFREG_MASK, rf0_0);
	rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_MOD, RFREG_MASK, rf1_0);
	rtwb_phy_write_rf_v1(sc, RF_PATH_A, RR_RSV1, RR_RSV1_RST, 0x1);
	rtwb_phy_write_rf_v1(sc, RF_PATH_B, RR_RSV1, RR_RSV1_RST, 0x1);
	dack->dack_cnt++;
}

/* _wait_rx_mode */
void
rtwb_rfk_wait_rx_mode(struct rtwb_softc *sc, uint8_t kpath)
{
	int path, elapsed;

	for (path = 0; path < RF_PATH_MAX; path++) {
		if (!(kpath & BIT(path)))
			continue;

		/* read_poll_timeout_atomic(..., rf_mode != 2, 2, 5000, ...) */
		for (elapsed = 0; rtwb_phy_read_rf_v1(sc, path, RR_MOD,
		    RR_MOD_MASK) == 2; elapsed += 2) {
			if (elapsed >= 5000) {
				DPRINTF(("%s: [RFK] S%d not in RX mode\n",
				    DEVNAME(sc), path));
				break;
			}
			delay(2);
		}
	}
}

/* _tmac_tx_pause */
void
rtwb_rfk_tmac_tx_pause(struct rtwb_softc *sc, int pause)
{
	if (!pause)
		return;

	rtwb_rfk_wait_rx_mode(sc, rtwb_rfk_kpath(sc));
}

/* _set_rx_dck */
void
rtwb_rfk_set_rx_dck(struct rtwb_softc *sc, int path)
{
	rtwb_phy_write_rf_v1(sc, path, RR_DCK1, RR_DCK1_CLR, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_DCK, RR_DCK_LV, 0x0);
	rtwb_phy_write_rf_v1(sc, path, RR_DCK, RR_DCK_LV, 0x1);
	delay(1000);
}

/* _rx_dck */
static void
rtwb_rfk_rx_dck_paths(struct rtwb_softc *sc)
{
	uint32_t rf_reg5;
	uint8_t dck_tune;
	int path;

	for (path = 0; path < RF_PATH_NUM_8852B; path++) {
		rf_reg5 = rtwb_phy_read_rf_v1(sc, path, RR_RSV1, RFREG_MASK);
		dck_tune = rtwb_phy_read_rf_v1(sc, path, RR_DCK, RR_DCK_FINE);

		if (sc->sc_rfk.is_tssi_mode[path])
			rtwb_phy_write32_mask(sc, R_P0_TSSI_TRK + (path << 13),
			    B_P0_TSSI_TRK_EN, 0x1);

		rtwb_phy_write_rf_v1(sc, path, RR_RSV1, RR_RSV1_RST, 0x0);
		rtwb_phy_write_rf_v1(sc, path, RR_DCK, RR_DCK_FINE, 0x0);
		rtwb_phy_write_rf_v1(sc, path, RR_MOD, RR_MOD_MASK,
		    RR_MOD_V_RX);
		rtwb_rfk_set_rx_dck(sc, path);
		rtwb_phy_write_rf_v1(sc, path, RR_DCK, RR_DCK_FINE, dck_tune);
		rtwb_phy_write_rf_v1(sc, path, RR_RSV1, RFREG_MASK, rf_reg5);

		if (sc->sc_rfk.is_tssi_mode[path])
			rtwb_phy_write32_mask(sc, R_P0_TSSI_TRK + (path << 13),
			    B_P0_TSSI_TRK_EN, 0x0);
	}
}

/* rtw8852b_dpk_init */
static void
rtwb_rfk_dpk_init(struct rtwb_softc *sc)
{
	rtwb_rfk_set_dpd_backoff(sc, RTW89_PHY_0);
}

/* rtw8852b_rck */
static void
rtwb_rfk_rck_all(struct rtwb_softc *sc)
{
	int path;

	for (path = 0; path < RF_PATH_NUM_8852B; path++)
		rtwb_rfk_rck(sc, path);
}

/* rtw8852b_dack (RTW89_CHANCTX_0) */
static void
rtwb_rfk_dack(struct rtwb_softc *sc)
{
	uint8_t phy_map = rtwb_coex_phymap(sc, RTW89_PHY_0, 0);

	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_DACK, BTC_WRFK_START);
	rtwb_rfk_dac_cal(sc);
	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_DACK, BTC_WRFK_STOP);
}

/* rtw8852b_rx_dck (RTW89_PHY_0, RTW89_CHANCTX_0) */
static void
rtwb_rfk_rx_dck(struct rtwb_softc *sc)
{
	uint8_t phy_map = rtwb_coex_phymap(sc, RTW89_PHY_0, 0);
	uint32_t tx_en;

	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_RXDCK, BTC_WRFK_START);
	rtwb_mac_stop_sch_tx(sc, &tx_en);
	rtwb_rfk_wait_rx_mode(sc, rtwb_rfk_kpath(sc));

	rtwb_rfk_rx_dck_paths(sc);

	rtwb_mac_resume_sch_tx(sc, tx_en);
	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_RXDCK, BTC_WRFK_STOP);
}

/* rtw8852b_rfk_init */
void
rtwb_rfk_init(struct rtwb_softc *sc)
{
	sc->sc_rfk.is_tssi_mode[RF_PATH_A] = 0;
	sc->sc_rfk.is_tssi_mode[RF_PATH_B] = 0;
	memset(&sc->sc_rfk.mcc, 0, sizeof(sc->sc_rfk.mcc));

	rtwb_rfk_dpk_init(sc);
	rtwb_rfk_rck_all(sc);
	rtwb_rfk_dack(sc);
	rtwb_rfk_rx_dck(sc);
}

/*
 * rtw8852b_mcc_get_ch_info: pick the RFK record slot for the current
 * channel (rtw89_rfk_chan_lookup). The slot already holding this channel
 * and band is reused. Otherwise rtw89 takes the first slot whose channel
 * no active entity uses; the only entity channel is the current one, so
 * that is slot 0.
 */
static void
rtwb_rfk_mcc_get_ch_info(struct rtwb_softc *sc)
{
	struct rtwb_rfk_mcc_info *mcc = &sc->sc_rfk.mcc;
	const struct rtwb_chan *chan = &sc->sc_chan;
	uint8_t idx;

	for (idx = 0; idx < nitems(mcc->ch); idx++) {
		if (mcc->ch[idx] != 0 && mcc->ch[idx] == chan->channel &&
		    mcc->band[idx] == chan->band_type)
			break;
	}
	if (idx == nitems(mcc->ch))
		idx = 0;

	mcc->ch[idx] = chan->channel;
	mcc->band[idx] = chan->band_type;
	mcc->table_idx = idx;
}

/*
 * rtw89_chip_rfk_channel and rtw8852b_rfk_channel for the current channel.
 * rtw89_core_rfk_record also reads back the synthesizer settings around
 * the calibrations for debugfs; those reads are not done here.
 */
void
rtwb_rfk_channel(struct rtwb_softc *sc)
{
	rtwb_rfk_mcc_get_ch_info(sc);
	rtwb_coex_ntfy_conn_rfk(sc, 1);

	rtwb_rfk_rx_dck(sc);
	rtwb_rfk_iqk(sc);
	rtwb_coex_ntfy_preserve_bt_time(sc, 30);
	rtwb_rfk_tssi(sc);
	rtwb_coex_ntfy_preserve_bt_time(sc, 30);
	rtwb_rfk_dpk(sc);

	rtwb_coex_ntfy_conn_rfk(sc, 0);
	rtwb_fw_h2c_rf_ntfy_mcc(sc);
}

/* rtw8852b_rfk_band_changed */
void
rtwb_rfk_band_changed(struct rtwb_softc *sc)
{
	rtwb_rfk_tssi_scan(sc);
}
