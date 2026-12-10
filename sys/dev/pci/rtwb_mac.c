/*	$OpenBSD$	*/

/*
 * Copyright (c) 2026 The rtwb authors
 * Copyright (c) 2019-2022 Realtek Corporation
 *
 * MAC layer of the RTL8852BE driver: chip identification, power sequencing.
 * Ported from Linux rtw89 (mac.c, rtw8852b.c), BSD-3-Clause; see
 * if_rtwbreg.h for the full license text.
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

/*
 * Poll until (reg & mask) == want. Mirrors Linux read_poll_timeout():
 * check, then wait `interval' microseconds, up to `timeout' microseconds.
 * The last value read is stored in *last if it is not NULL.
 */
int
rtwb_poll32(struct rtwb_softc *sc, uint32_t reg, uint32_t mask, uint32_t want,
    int interval, int timeout, uint32_t *last)
{
	uint32_t v;
	int elapsed;

	for (elapsed = 0; ; elapsed += interval) {
		v = rtwb_read32(sc, reg);
		if (last != NULL)
			*last = v;
		if ((v & mask) == want)
			return 0;
		if (elapsed >= timeout)
			break;
		delay(interval);
	}
	return ETIMEDOUT;
}

/*
 * Access to the crystal/analog block through the XTAL serial interface.
 * (rtw89_mac_{write,read}_xtal_si_ax)
 */
int
rtwb_write_xtal_si(struct rtwb_softc *sc, uint8_t offset, uint8_t val,
    uint8_t mask)
{
	uint32_t v;

	v = FIELD_PREP(B_AX_WL_XTAL_SI_ADDR_MASK, offset) |
	    FIELD_PREP(B_AX_WL_XTAL_SI_DATA_MASK, val) |
	    FIELD_PREP(B_AX_WL_XTAL_SI_BITMASK_MASK, mask) |
	    FIELD_PREP(B_AX_WL_XTAL_SI_MODE_MASK, XTAL_SI_NORMAL_WRITE) |
	    B_AX_WL_XTAL_SI_CMD_POLL;
	rtwb_write32(sc, R_AX_WLAN_XTAL_SI_CTRL, v);

	if (rtwb_poll32(sc, R_AX_WLAN_XTAL_SI_CTRL, B_AX_WL_XTAL_SI_CMD_POLL,
	    0, 50, 50000, NULL)) {
		printf("%s: xtal si not ready (W): offset %x val %x mask %x\n",
		    DEVNAME(sc), offset, val, mask);
		return ETIMEDOUT;
	}
	return 0;
}

int
rtwb_read_xtal_si(struct rtwb_softc *sc, uint8_t offset, uint8_t *val)
{
	uint32_t v;

	v = FIELD_PREP(B_AX_WL_XTAL_SI_ADDR_MASK, offset) |
	    FIELD_PREP(B_AX_WL_XTAL_SI_MODE_MASK, XTAL_SI_NORMAL_READ) |
	    B_AX_WL_XTAL_SI_CMD_POLL;
	rtwb_write32(sc, R_AX_WLAN_XTAL_SI_CTRL, v);

	if (rtwb_poll32(sc, R_AX_WLAN_XTAL_SI_CTRL, B_AX_WL_XTAL_SI_CMD_POLL,
	    0, 50, 50000, &v)) {
		printf("%s: xtal si not ready (R): offset %x\n",
		    DEVNAME(sc), offset);
		return ETIMEDOUT;
	}
	*val = FIELD_GET(B_AX_WL_XTAL_SI_DATA_MASK, v);
	return 0;
}

/* rtw89_read_chip_ver */
void
rtwb_read_chip_ver(struct rtwb_softc *sc)
{
	uint8_t val;

	sc->sc_cv = rtwb_read32_mask(sc, R_AX_SYS_CFG1, B_AX_CHIP_VER_MASK);
	if (rtwb_read_xtal_si(sc, XTAL_SI_CV, &val) == 0)
		sc->sc_acv = FIELD_GET(XTAL_SI_ACV_MASK, val);
}

/* Bluetooth coexistence scoreboard (rtw89_mac_update_scoreboard). */
static void
rtwb_mac_update_scoreboard(struct rtwb_softc *sc, uint8_t val)
{
	rtwb_write8(sc, R_AX_SCOREBOARD + 3, val);
}

/* rtw8852b_pwr_sps_ana */
static void
rtwb_pwr_sps_ana(struct rtwb_softc *sc)
{
	if (sc->sc_efuse.rfe_type == 0x5)
		rtwb_write16(sc, R_AX_SPS_ANA_ON_CTRL2, RTL8852B_RFE_05_SPS_ANA);
}

/* rtw8852b_pwr_sps_dig_off */
static void
rtwb_pwr_sps_dig_off(struct rtwb_softc *sc)
{
	if (sc->sc_efuse.rfe_type == 0x5) {
		rtwb_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0,
		    B_AX_C1_L1_MASK, 0x1);
		rtwb_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0,
		    B_AX_C2_L1_MASK, 0x1);
		rtwb_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0,
		    B_AX_C3_L1_MASK, 0x2);
		rtwb_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0,
		    B_AX_R1_L1_MASK, 0x1);
	} else {
		rtwb_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0,
		    B_AX_C1_L1_MASK, 0x1);
		rtwb_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0,
		    B_AX_C3_L1_MASK, 0x3);
	}
}

/* A sequence of XTAL SI writes; stops at the first failure. */
struct rtwb_xtal_si_op {
	uint8_t	offset;
	uint8_t	val;
	uint8_t	mask;
};

static int
rtwb_xtal_si_seq(struct rtwb_softc *sc, const struct rtwb_xtal_si_op *ops,
    size_t n)
{
	size_t i;
	int error;

	for (i = 0; i < n; i++) {
		error = rtwb_write_xtal_si(sc, ops[i].offset, ops[i].val,
		    ops[i].mask);
		if (error)
			return error;
	}
	return 0;
}

static const struct rtwb_xtal_si_op rtwb_pwr_on_xtal_seq[] = {
	{ XTAL_SI_ANAPAR_WL, XTAL_SI_SHDN_WL, XTAL_SI_SHDN_WL },
	{ XTAL_SI_ANAPAR_WL, XTAL_SI_OFF_WEI, XTAL_SI_OFF_WEI },
	{ XTAL_SI_ANAPAR_WL, XTAL_SI_OFF_EI, XTAL_SI_OFF_EI },
	{ XTAL_SI_ANAPAR_WL, 0, XTAL_SI_RFC2RF },
	{ XTAL_SI_ANAPAR_WL, XTAL_SI_PON_WEI, XTAL_SI_PON_WEI },
	{ XTAL_SI_ANAPAR_WL, XTAL_SI_PON_EI, XTAL_SI_PON_EI },
	{ XTAL_SI_ANAPAR_WL, 0, XTAL_SI_SRAM2RFC },
	{ XTAL_SI_SRAM_CTRL, 0, XTAL_SI_SRAM_DIS },
	{ XTAL_SI_XTAL_XMD_2, 0, XTAL_SI_LDO_LPS },
	{ XTAL_SI_XTAL_XMD_4, 0, XTAL_SI_LPS_CAP },
};

/* rtw8852b_pwr_on_func */
static int
rtwb_pwr_on_func(struct rtwb_softc *sc)
{
	int error;

	rtwb_pwr_sps_ana(sc);

	rtwb_write32_clr(sc, R_AX_SYS_PW_CTRL,
	    B_AX_AFSM_WLSUS_EN | B_AX_AFSM_PCIE_SUS_EN);
	rtwb_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_DIS_WLBT_PDNSUSEN_SOPC);
	rtwb_write32_set(sc, R_AX_WLLPS_CTRL, B_AX_DIS_WLBT_LPSEN_LOPC);
	rtwb_write32_clr(sc, R_AX_SYS_PW_CTRL, B_AX_APDM_HPDN);
	rtwb_write32_clr(sc, R_AX_SYS_PW_CTRL, B_AX_APFM_SWLPS);

	error = rtwb_poll32(sc, R_AX_SYS_PW_CTRL, B_AX_RDY_SYSPWR,
	    B_AX_RDY_SYSPWR, 1000, 20000, NULL);
	if (error)
		return error;

	rtwb_write32_set(sc, R_AX_AFE_LDO_CTRL, B_AX_AON_OFF_PC_EN);
	error = rtwb_poll32(sc, R_AX_AFE_LDO_CTRL, B_AX_AON_OFF_PC_EN,
	    B_AX_AON_OFF_PC_EN, 1000, 20000, NULL);
	if (error)
		return error;

	rtwb_pwr_sps_dig_off(sc);
	rtwb_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_EN_WLON);
	rtwb_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_APFN_ONMAC);

	error = rtwb_poll32(sc, R_AX_SYS_PW_CTRL, B_AX_APFN_ONMAC, 0,
	    1000, 20000, NULL);
	if (error)
		return error;

	rtwb_write8_set(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
	rtwb_write8_clr(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
	rtwb_write8_set(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
	rtwb_write8_clr(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);

	rtwb_write8_set(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
	rtwb_write32_clr(sc, R_AX_SYS_SDIO_CTRL, B_AX_PCIE_CALIB_EN_V1);

	rtwb_write32_set(sc, R_AX_SYS_ADIE_PAD_PWR_CTRL,
	    B_AX_SYM_PADPDN_WL_PTA_1P3);

	error = rtwb_write_xtal_si(sc, XTAL_SI_ANAPAR_WL,
	    XTAL_SI_GND_SHDN_WL, XTAL_SI_GND_SHDN_WL);
	if (error)
		return error;

	rtwb_write32_set(sc, R_AX_SYS_ADIE_PAD_PWR_CTRL,
	    B_AX_SYM_PADPDN_WL_RFC_1P3);

	error = rtwb_xtal_si_seq(sc, rtwb_pwr_on_xtal_seq,
	    nitems(rtwb_pwr_on_xtal_seq));
	if (error)
		return error;

	rtwb_write32_set(sc, R_AX_PMC_DBG_CTRL2, B_AX_SYSON_DIS_PMCR_AX_WRMSK);
	rtwb_write32_set(sc, R_AX_SYS_ISO_CTRL, B_AX_ISO_EB2CORE);
	rtwb_write32_clr(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B15);

	delay(1000);

	rtwb_write32_clr(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B14);
	rtwb_write32_clr(sc, R_AX_PMC_DBG_CTRL2, B_AX_SYSON_DIS_PMCR_AX_WRMSK);

	/*
	 * Core voltage adjustment. Exactly as rtw89: only once the efuse
	 * has been read, and only if it carries no power calibration.
	 */
	if (sc->sc_efuse.valid && !sc->sc_efuse.power_k_valid) {
		rtwb_write32_mask(sc, R_AX_SPS_DIG_ON_CTRL0,
		    B_AX_VOL_L1_MASK, 0x9);
		rtwb_write32_mask(sc, R_AX_SPS_DIG_ON_CTRL0,
		    B_AX_VREFPFM_L_MASK, 0xA);

		if (sc->sc_cv == RTWB_CHIP_CBV) {
			rtwb_write32_set(sc, R_AX_PMC_DBG_CTRL2,
			    B_AX_SYSON_DIS_PMCR_AX_WRMSK);
			rtwb_write16_mask(sc, R_AX_HCI_LDO_CTRL,
			    B_AX_R_AX_VADJ_MASK, 0xA);
			rtwb_write32_clr(sc, R_AX_PMC_DBG_CTRL2,
			    B_AX_SYSON_DIS_PMCR_AX_WRMSK);
		}
	}

	rtwb_write32_set(sc, R_AX_DMAC_FUNC_EN,
	    B_AX_MAC_FUNC_EN | B_AX_DMAC_FUNC_EN | B_AX_MPDU_PROC_EN |
	    B_AX_WD_RLS_EN | B_AX_DLE_WDE_EN | B_AX_TXPKT_CTRL_EN |
	    B_AX_STA_SCH_EN | B_AX_DLE_PLE_EN | B_AX_PKT_BUF_EN |
	    B_AX_DMAC_TBL_EN | B_AX_PKT_IN_EN | B_AX_DLE_CPUIO_EN |
	    B_AX_DISPATCHER_EN | B_AX_BBRPT_EN | B_AX_MAC_SEC_EN |
	    B_AX_DMACREG_GCKEN);
	rtwb_write32_set(sc, R_AX_CMAC_FUNC_EN,
	    B_AX_CMAC_EN | B_AX_CMAC_TXEN | B_AX_CMAC_RXEN |
	    B_AX_FORCE_CMACREG_GCKEN | B_AX_PHYINTF_EN | B_AX_CMAC_DMA_EN |
	    B_AX_PTCLTOP_EN | B_AX_SCHEDULER_EN | B_AX_TMAC_EN |
	    B_AX_RMAC_EN);

	rtwb_write32_mask(sc, R_AX_EECS_EESK_FUNC_SEL,
	    B_AX_PINMUX_EESK_FUNC_SEL_MASK, PINMUX_EESK_FUNC_SEL_BT_LOG);

	return 0;
}

static const struct rtwb_xtal_si_op rtwb_pwr_off_xtal_seq[] = {
	{ XTAL_SI_ANAPAR_WL, XTAL_SI_RFC2RF, XTAL_SI_RFC2RF },
	{ XTAL_SI_ANAPAR_WL, 0, XTAL_SI_OFF_EI },
	{ XTAL_SI_ANAPAR_WL, 0, XTAL_SI_OFF_WEI },
	{ XTAL_SI_WL_RFC_S0, 0, XTAL_SI_RF00 },
	{ XTAL_SI_WL_RFC_S1, 0, XTAL_SI_RF10 },
	{ XTAL_SI_ANAPAR_WL, XTAL_SI_SRAM2RFC, XTAL_SI_SRAM2RFC },
	{ XTAL_SI_ANAPAR_WL, 0, XTAL_SI_PON_EI },
	{ XTAL_SI_ANAPAR_WL, 0, XTAL_SI_PON_WEI },
};

/* rtw8852b_pwr_off_func */
static int
rtwb_pwr_off_func(struct rtwb_softc *sc)
{
	int error;

	rtwb_pwr_sps_ana(sc);

	error = rtwb_xtal_si_seq(sc, rtwb_pwr_off_xtal_seq,
	    nitems(rtwb_pwr_off_xtal_seq));
	if (error)
		return error;

	rtwb_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_EN_WLON);
	rtwb_write32_clr(sc, R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
	rtwb_write8_clr(sc, R_AX_SYS_FUNC_EN,
	    B_AX_FEN_BB_GLB_RSTN | B_AX_FEN_BBRSTB);
	rtwb_write32_clr(sc, R_AX_SYS_ADIE_PAD_PWR_CTRL,
	    B_AX_SYM_PADPDN_WL_RFC_1P3);

	error = rtwb_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, 0, XTAL_SI_SHDN_WL);
	if (error)
		return error;

	rtwb_write32_clr(sc, R_AX_SYS_ADIE_PAD_PWR_CTRL,
	    B_AX_SYM_PADPDN_WL_PTA_1P3);

	error = rtwb_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, 0,
	    XTAL_SI_GND_SHDN_WL);
	if (error)
		return error;

	rtwb_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_APFM_OFFMAC);

	error = rtwb_poll32(sc, R_AX_SYS_PW_CTRL, B_AX_APFM_OFFMAC, 0,
	    1000, 20000, NULL);
	if (error)
		return error;

	rtwb_write32(sc, R_AX_WLLPS_CTRL, SW_LPS_OPTION);
	rtwb_write32_set(sc, R_AX_SYS_SWR_CTRL1, B_AX_SYM_CTRL_SPS_PWMFREQ);
	rtwb_write32_mask(sc, R_AX_SPS_DIG_ON_CTRL0, B_AX_REG_ZCDC_H_MASK, 0x3);
	rtwb_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_APFM_SWLPS);

	return 0;
}

/* rtw89_mac_power_switch, on = true */
static int
rtwb_mac_power_on(struct rtwb_softc *sc)
{
	int error;

	/* rtw89_mac_reset_pwr_state_ax */
	if (rtwb_read32_mask(sc, R_AX_IC_PWR_STATE, B_AX_WLMAC_PWR_STE_MASK) ==
	    MAC_AX_MAC_ON) {
		printf("%s: MAC has already powered on\n", DEVNAME(sc));
		return EBUSY;
	}

	error = rtwb_pwr_on_func(sc);
	if (error)
		return error;

	if (!(sc->sc_flags & RTWB_F_PROBE_DONE))
		rtwb_efuse_read_fw_secure(sc);

	sc->sc_flags |= RTWB_F_POWERON;
	rtwb_mac_update_scoreboard(sc, MAC_AX_NOTIFY_TP_MAJOR);
	return 0;
}

/* rtw89_mac_power_switch, on = false */
static int
rtwb_mac_power_off(struct rtwb_softc *sc)
{
	int error;

	if (sc->sc_flags & RTWB_F_FW_RDY)
		rtwb_leave_ps_mode(sc);

	error = rtwb_pwr_off_func(sc);
	if (error)
		return error;

	sc->sc_flags &= ~(RTWB_F_POWERON | RTWB_F_FW_RDY);
	rtwb_mac_update_scoreboard(sc, MAC_AX_NOTIFY_PWR_MAJOR);
	sc->sc_entity_active = 0;
	return 0;
}

/* rtw89_mac_pwr_on: one retry after a power cycle, as in rtw89. */
int
rtwb_mac_pwr_on(struct rtwb_softc *sc)
{
	int error;

	error = rtwb_mac_power_on(sc);
	if (error) {
		rtwb_mac_power_off(sc);
		error = rtwb_mac_power_on(sc);
	}
	return error;
}

void
rtwb_mac_pwr_off(struct rtwb_softc *sc)
{
	if (rtwb_mac_power_off(sc))
		printf("%s: power off failed\n", DEVNAME(sc));
}

/*
 * Data Link Engine: on-chip packet buffer split into WDE (WD pages) and
 * PLE (payload) regions, with per-client quotas. Sizes come from
 * rtw8852b_dle_mem_pcie / rtw89_mac_size.
 */
struct rtwb_dle_size {
	uint16_t	pge_size;
	uint16_t	lnk_pge_num;
	uint16_t	unlnk_pge_num;
};

struct rtwb_wde_quota {
	uint16_t	hif, wcpu, pkt_in, cpu_io;
};

struct rtwb_ple_quota {
	uint16_t	cma0_tx, cma1_tx, c2h, h2c, wcpu, mpdu_proc, cma0_dma,
			cma1_dma, bb_rpt, wd_rel, cpu_io;
};

struct rtwb_dle_mem {
	int				mode;	/* enum rtw89_qta_mode */
	const struct rtwb_dle_size	*wde_size, *ple_size;
	const struct rtwb_wde_quota	*wde_min, *wde_max;
	const struct rtwb_ple_quota	*ple_min, *ple_max;
};

#define RTWB_WDE_PG_64		64
#define RTWB_PLE_PG_128		128
#define RTWB_FIFO_SIZE		196608		/* rtw8852b fifo_size */
#define RTWB_DLE_SCC_RSVD_SIZE	98304		/* rtw8852b dle_scc_rsvd_size */

/* rtw89_mac_size: wde_size9, ple_size8, wde_qt4, ple_qt13 */
static const struct rtwb_dle_size rtwb_wde_size9 = { RTWB_WDE_PG_64, 0, 1024 };
static const struct rtwb_dle_size rtwb_ple_size8 = { RTWB_PLE_PG_128, 64, 960 };
static const struct rtwb_wde_quota rtwb_wde_qt4 = { 0, 0, 0, 0 };
static const struct rtwb_ple_quota rtwb_ple_qt13 =
    { 0, 0, 16, 48, 0, 0, 0, 0, 0, 0, 0 };

/* rtw89_mac_size: wde_size7, ple_size6, wde_qt7, ple_qt18, ple_qt58 */
static const struct rtwb_dle_size rtwb_wde_size7 = { RTWB_WDE_PG_64, 510, 2 };
static const struct rtwb_dle_size rtwb_ple_size6 = { RTWB_PLE_PG_128, 496, 16 };
static const struct rtwb_wde_quota rtwb_wde_qt7 = { 446, 48, 0, 16 };
static const struct rtwb_ple_quota rtwb_ple_qt18 =
    { 147, 0, 16, 20, 17, 13, 89, 0, 32, 14, 8 };
static const struct rtwb_ple_quota rtwb_ple_qt58 =
    { 147, 0, 16, 20, 157, 13, 229, 0, 172, 14, 24 };

/* rtw8852b_dle_mem_pcie[RTW89_QTA_DLFW]: firmware download layout. */
static const struct rtwb_dle_mem rtwb_dle_mem_dlfw = {
	RTW89_QTA_DLFW, &rtwb_wde_size9, &rtwb_ple_size8,
	&rtwb_wde_qt4, &rtwb_wde_qt4, &rtwb_ple_qt13, &rtwb_ple_qt13,
};

/* rtw8852b_dle_mem_pcie[RTW89_QTA_SCC]: normal operation, one band. */
static const struct rtwb_dle_mem rtwb_dle_mem_scc = {
	RTW89_QTA_SCC, &rtwb_wde_size7, &rtwb_ple_size6,
	&rtwb_wde_qt7, &rtwb_wde_qt7, &rtwb_ple_qt18, &rtwb_ple_qt58,
};

static uint32_t
rtwb_dle_used_size(const struct rtwb_dle_mem *cfg)
{
	return cfg->wde_size->pge_size *
	    (cfg->wde_size->lnk_pge_num + cfg->wde_size->unlnk_pge_num) +
	    cfg->ple_size->pge_size *
	    (cfg->ple_size->lnk_pge_num + cfg->ple_size->unlnk_pge_num);
}

/* dle_expected_used_size: PCIe SCC leaves part of the FIFO reserved. */
static uint32_t
rtwb_dle_expected_used_size(const struct rtwb_dle_mem *cfg)
{
	if (cfg->mode == RTW89_QTA_SCC)
		return RTWB_FIFO_SIZE - RTWB_DLE_SCC_RSVD_SIZE;
	return RTWB_FIFO_SIZE;
}

/* rtw89_mac_check_mac_en_ax(RTW89_DMAC_SEL) */
static int
rtwb_mac_check_dmac_en(struct rtwb_softc *sc)
{
	uint32_t v = rtwb_read32(sc, R_AX_DMAC_FUNC_EN);
	uint32_t want = B_AX_MAC_FUNC_EN | B_AX_DMAC_FUNC_EN;

	if (v == RTW89_R32_EA || v == RTW89_R32_DEAD || (v & want) != want)
		return EIO;
	return 0;
}

/* dle_mix_cfg_ax: page sizes, boundaries and free page counts. */
static void
rtwb_dle_mix_cfg(struct rtwb_softc *sc, const struct rtwb_dle_mem *cfg)
{
	const struct rtwb_dle_size *wde = cfg->wde_size, *ple = cfg->ple_size;
	uint32_t v, bound;

	v = rtwb_read32(sc, R_AX_WDE_PKTBUF_CFG);
	v &= ~(B_AX_WDE_PAGE_SEL_MASK | B_AX_WDE_START_BOUND_MASK |
	    B_AX_WDE_FREE_PAGE_NUM_MASK);
	v |= FIELD_PREP(B_AX_WDE_PAGE_SEL_MASK, S_AX_WDE_PAGE_SEL_64) |
	    FIELD_PREP(B_AX_WDE_START_BOUND_MASK, 0) |
	    FIELD_PREP(B_AX_WDE_FREE_PAGE_NUM_MASK, wde->lnk_pge_num);
	rtwb_write32(sc, R_AX_WDE_PKTBUF_CFG, v);

	bound = (wde->lnk_pge_num + wde->unlnk_pge_num) * wde->pge_size /
	    DLE_BOUND_UNIT;
	v = rtwb_read32(sc, R_AX_PLE_PKTBUF_CFG);
	v &= ~(B_AX_PLE_PAGE_SEL_MASK | B_AX_PLE_START_BOUND_MASK |
	    B_AX_PLE_FREE_PAGE_NUM_MASK);
	v |= FIELD_PREP(B_AX_PLE_PAGE_SEL_MASK, S_AX_PLE_PAGE_SEL_128) |
	    FIELD_PREP(B_AX_PLE_START_BOUND_MASK, bound) |
	    FIELD_PREP(B_AX_PLE_FREE_PAGE_NUM_MASK, ple->lnk_pge_num);
	rtwb_write32(sc, R_AX_PLE_PKTBUF_CFG, v);
}

#define RTWB_WDE_QTA(min, max) \
	(FIELD_PREP(B_AX_WDE_MIN_SIZE_MASK, (min)) | \
	 FIELD_PREP(B_AX_WDE_MAX_SIZE_MASK, (max)))
#define RTWB_PLE_QTA(min, max) \
	(FIELD_PREP(B_AX_PLE_MIN_SIZE_MASK, (min)) | \
	 FIELD_PREP(B_AX_PLE_MAX_SIZE_MASK, (max)))

/* wde_quota_cfg_ax + ple_quota_cfg_ax */
static void
rtwb_dle_quota_cfg(struct rtwb_softc *sc, const struct rtwb_dle_mem *cfg,
    uint16_t wde_min_qt_wcpu)
{
	const struct rtwb_wde_quota *wn = cfg->wde_min, *wx = cfg->wde_max;
	const struct rtwb_ple_quota *pn = cfg->ple_min, *px = cfg->ple_max;

	rtwb_write32(sc, R_AX_WDE_QTA0_CFG, RTWB_WDE_QTA(wn->hif, wx->hif));
	rtwb_write32(sc, R_AX_WDE_QTA1_CFG,
	    RTWB_WDE_QTA(wde_min_qt_wcpu, wx->wcpu));
	rtwb_write32(sc, R_AX_WDE_QTA3_CFG,
	    RTWB_WDE_QTA(wn->pkt_in, wx->pkt_in));
	rtwb_write32(sc, R_AX_WDE_QTA4_CFG,
	    RTWB_WDE_QTA(wn->cpu_io, wx->cpu_io));

	rtwb_write32(sc, R_AX_PLE_QTA0_CFG,
	    RTWB_PLE_QTA(pn->cma0_tx, px->cma0_tx));
	rtwb_write32(sc, R_AX_PLE_QTA1_CFG,
	    RTWB_PLE_QTA(pn->cma1_tx, px->cma1_tx));
	rtwb_write32(sc, R_AX_PLE_QTA2_CFG, RTWB_PLE_QTA(pn->c2h, px->c2h));
	rtwb_write32(sc, R_AX_PLE_QTA3_CFG, RTWB_PLE_QTA(pn->h2c, px->h2c));
	rtwb_write32(sc, R_AX_PLE_QTA4_CFG, RTWB_PLE_QTA(pn->wcpu, px->wcpu));
	rtwb_write32(sc, R_AX_PLE_QTA5_CFG,
	    RTWB_PLE_QTA(pn->mpdu_proc, px->mpdu_proc));
	rtwb_write32(sc, R_AX_PLE_QTA6_CFG,
	    RTWB_PLE_QTA(pn->cma0_dma, px->cma0_dma));
	rtwb_write32(sc, R_AX_PLE_QTA7_CFG,
	    RTWB_PLE_QTA(pn->cma1_dma, px->cma1_dma));
	rtwb_write32(sc, R_AX_PLE_QTA8_CFG,
	    RTWB_PLE_QTA(pn->bb_rpt, px->bb_rpt));
	rtwb_write32(sc, R_AX_PLE_QTA9_CFG,
	    RTWB_PLE_QTA(pn->wd_rel, px->wd_rel));
	rtwb_write32(sc, R_AX_PLE_QTA10_CFG,
	    RTWB_PLE_QTA(pn->cpu_io, px->cpu_io));
}

#undef RTWB_WDE_QTA
#undef RTWB_PLE_QTA

/*
 * rtw89_mac_dle_init. For the download layout, the WCPU's minimum WDE
 * quota comes from the layout used after download (ext_cfg).
 */
static int
rtwb_mac_dle_init(struct rtwb_softc *sc, const struct rtwb_dle_mem *cfg,
    const struct rtwb_dle_mem *ext_cfg)
{
	uint16_t wde_min_qt_wcpu;
	int error;

	if ((error = rtwb_mac_check_dmac_en(sc)) != 0)
		return error;
	wde_min_qt_wcpu = ext_cfg != NULL ? ext_cfg->wde_min->wcpu :
	    cfg->wde_min->wcpu;
	if (rtwb_dle_used_size(cfg) != rtwb_dle_expected_used_size(cfg))
		return EINVAL;

	/* dle_func_en_ax(false), dle_clk_en_ax(true) */
	rtwb_write32_clr(sc, R_AX_DMAC_FUNC_EN,
	    B_AX_DLE_WDE_EN | B_AX_DLE_PLE_EN);
	rtwb_write32_set(sc, R_AX_DMAC_CLK_EN,
	    B_AX_DLE_WDE_CLK_EN | B_AX_DLE_PLE_CLK_EN);

	rtwb_dle_mix_cfg(sc, cfg);
	rtwb_dle_quota_cfg(sc, cfg, wde_min_qt_wcpu);

	rtwb_write32_set(sc, R_AX_DMAC_FUNC_EN,
	    B_AX_DLE_WDE_EN | B_AX_DLE_PLE_EN);

	/* chk_dle_rdy_ax */
	if (rtwb_poll32(sc, R_AX_WDE_INI_STATUS, WDE_MGN_INI_RDY,
	    WDE_MGN_INI_RDY, 1, 2000, NULL)) {
		printf("%s: WDE not ready\n", DEVNAME(sc));
		return ETIMEDOUT;
	}
	if (rtwb_poll32(sc, R_AX_PLE_INI_STATUS, PLE_MGN_INI_RDY,
	    PLE_MGN_INI_RDY, 1, 2000, NULL)) {
		printf("%s: PLE not ready\n", DEVNAME(sc));
		return ETIMEDOUT;
	}
	return 0;
}

/*
 * Host flow control: per-channel page quotas for the host TX DMA
 * channels (rtw8852b_hfc_param_ini_pcie).
 */
struct rtwb_hfc_ch_cfg {
	uint16_t	min, max;
	uint8_t		grp;
};

struct rtwb_hfc_pub_cfg {
	uint16_t	grp0, grp1, pub_max, wp_thrd;
};

struct rtwb_hfc_prec_cfg {
	uint16_t	ch011_prec, h2c_prec, wp_ch07_prec, wp_ch811_prec;
	uint8_t		ch011_full_cond, h2c_full_cond, wp_ch07_full_cond,
			wp_ch811_full_cond;
};

/* rtw8852b_hfc_chcfg_pcie, indexed by enum rtw89_dma_ch */
static const struct rtwb_hfc_ch_cfg rtwb_hfc_chcfg_pcie[RTW89_DMA_CH_NUM] = {
	{ 5, 341, 0 },		/* ACH 0 */
	{ 5, 341, 0 },		/* ACH 1 */
	{ 4, 342, 0 },		/* ACH 2 */
	{ 4, 342, 0 },		/* ACH 3 */
	{ 0, 0, 0 },		/* ACH 4 */
	{ 0, 0, 0 },		/* ACH 5 */
	{ 0, 0, 0 },		/* ACH 6 */
	{ 0, 0, 0 },		/* ACH 7 */
	{ 4, 342, 0 },		/* B0MGQ */
	{ 4, 342, 0 },		/* B0HIQ */
	{ 0, 0, 0 },		/* B1MGQ */
	{ 0, 0, 0 },		/* B1HIQ */
	{ 40, 0, 0 },		/* FWCMDQ */
};

/* rtw8852b_hfc_pubcfg_pcie */
static const struct rtwb_hfc_pub_cfg rtwb_hfc_pubcfg_pcie = { 446, 0, 446, 0 };

/* rtw89_mac_size.hfc_preccfg_pcie */
static const struct rtwb_hfc_prec_cfg rtwb_hfc_preccfg_pcie =
    { 2, 40, 0, 0, 1, 0, 0, 0 };

/* rtw8852b_chip_info.dma_ch_mask: DMA channels the chip does not have. */
#define RTWB_DMA_CH_MASK \
	(BIT(RTW89_DMA_ACH4) | BIT(RTW89_DMA_ACH5) | BIT(RTW89_DMA_ACH6) | \
	 BIT(RTW89_DMA_ACH7) | BIT(RTW89_DMA_B1MG) | BIT(RTW89_DMA_B1HI))

/* hfc_func_en_ax: host flow control on/off, globally and for CH12. */
static void
rtwb_hfc_func_en(struct rtwb_softc *sc, int en, int h2c_en)
{
	uint32_t v;

	v = rtwb_read32(sc, R_AX_HCI_FC_CTRL);
	v = en ? (v | B_AX_HCI_FC_EN) : (v & ~B_AX_HCI_FC_EN);
	v = h2c_en ? (v | B_AX_HCI_FC_CH12_EN) : (v & ~B_AX_HCI_FC_CH12_EN);
	rtwb_write32(sc, R_AX_HCI_FC_CTRL, v);
}

/* hfc_h2c_cfg_ax */
static void
rtwb_hfc_h2c_cfg(struct rtwb_softc *sc, const struct rtwb_hfc_prec_cfg *prec)
{
	rtwb_write32(sc, R_AX_CH_PAGE_CTRL,
	    FIELD_PREP(B_AX_PREC_PAGE_CH12_MASK, prec->h2c_prec));
	rtwb_write32_mask(sc, R_AX_HCI_FC_CTRL,
	    B_AX_HCI_FC_CH12_FULL_COND_MASK, prec->h2c_full_cond);
}

/* hfc_mix_cfg_ax */
static void
rtwb_hfc_mix_cfg(struct rtwb_softc *sc, const struct rtwb_hfc_pub_cfg *pub,
    const struct rtwb_hfc_prec_cfg *prec)
{
	uint32_t v;

	rtwb_write32(sc, R_AX_CH_PAGE_CTRL,
	    FIELD_PREP(B_AX_PREC_PAGE_CH011_MASK, prec->ch011_prec) |
	    FIELD_PREP(B_AX_PREC_PAGE_CH12_MASK, prec->h2c_prec));
	rtwb_write32(sc, R_AX_PUB_PAGE_CTRL2,
	    FIELD_PREP(B_AX_PUBPG_ALL_MASK, pub->pub_max));
	rtwb_write32(sc, R_AX_WP_PAGE_CTRL1,
	    FIELD_PREP(B_AX_PREC_PAGE_WP_CH07_MASK, prec->wp_ch07_prec) |
	    FIELD_PREP(B_AX_PREC_PAGE_WP_CH811_MASK, prec->wp_ch811_prec));

	v = rtwb_read32(sc, R_AX_HCI_FC_CTRL);
	v &= ~(B_AX_HCI_FC_MODE_MASK | B_AX_HCI_FC_WD_FULL_COND_MASK |
	    B_AX_HCI_FC_CH12_FULL_COND_MASK |
	    B_AX_HCI_FC_WP_CH07_FULL_COND_MASK |
	    B_AX_HCI_FC_WP_CH811_FULL_COND_MASK);
	v |= FIELD_PREP(B_AX_HCI_FC_MODE_MASK, RTW89_HCIFC_POH) |
	    FIELD_PREP(B_AX_HCI_FC_WD_FULL_COND_MASK, prec->ch011_full_cond) |
	    FIELD_PREP(B_AX_HCI_FC_CH12_FULL_COND_MASK, prec->h2c_full_cond) |
	    FIELD_PREP(B_AX_HCI_FC_WP_CH07_FULL_COND_MASK,
	    prec->wp_ch07_full_cond) |
	    FIELD_PREP(B_AX_HCI_FC_WP_CH811_FULL_COND_MASK,
	    prec->wp_ch811_full_cond);
	rtwb_write32(sc, R_AX_HCI_FC_CTRL, v);
}

/*
 * hfc_upd_mix_info: with flow control on, the public pages in use plus
 * those available must add up to the public page total.
 * (hfc_get_mix_info_ax reads more registers into rtw89's bookkeeping;
 * only the ones hfc_pub_info_chk looks at are read here.)
 */
static int
rtwb_hfc_upd_mix_info(struct rtwb_softc *sc)
{
	uint32_t info1, pub_aval, pub_max;
	int error;

	if ((error = rtwb_mac_check_dmac_en(sc)) != 0)
		return error;

	info1 = rtwb_read32(sc, R_AX_PUB_PAGE_INFO1);
	pub_aval = rtwb_read32_mask(sc, R_AX_PUB_PAGE_INFO2,
	    B_AX_PUB_AVAL_PG_MASK);
	if ((rtwb_read32(sc, R_AX_HCI_FC_CTRL) & B_AX_HCI_FC_EN) == 0)
		return 0;
	pub_max = rtwb_read32_mask(sc, R_AX_PUB_PAGE_CTRL2,
	    B_AX_PUBPG_ALL_MASK);
	if (FIELD_GET(B_AX_G0_USE_PG_MASK, info1) +
	    FIELD_GET(B_AX_G1_USE_PG_MASK, info1) + pub_aval != pub_max)
		return EIO;
	return 0;
}

/*
 * rtw89_mac_hfc_init(rtwdev, reset = true, en, h2c_en). With only h2c_en
 * (firmware download), just the firmware command channel is flow
 * controlled; otherwise all host channels get their page quotas.
 */
static int
rtwb_mac_hfc_init(struct rtwb_softc *sc, int en, int h2c_en)
{
	const struct rtwb_hfc_ch_cfg *ch_cfg = rtwb_hfc_chcfg_pcie;
	const struct rtwb_hfc_pub_cfg *pub = &rtwb_hfc_pubcfg_pcie;
	const struct rtwb_hfc_prec_cfg *prec = &rtwb_hfc_preccfg_pcie;
	uint32_t v;
	int ch, error;

	if ((error = rtwb_mac_check_dmac_en(sc)) != 0)
		return error;

	rtwb_hfc_func_en(sc, 0, 0);

	if (!en && h2c_en) {
		rtwb_hfc_h2c_cfg(sc, prec);
		rtwb_hfc_func_en(sc, en, h2c_en);
		return 0;
	}

	/* hfc_ch_ctrl */
	for (ch = RTW89_DMA_ACH0; ch < RTW89_DMA_H2C; ch++) {
		if (RTWB_DMA_CH_MASK & BIT(ch))
			continue;
		/* hfc_ch_cfg_chk */
		if ((ch_cfg[ch].min && ch_cfg[ch].min < prec->ch011_prec) ||
		    ch_cfg[ch].max > pub->pub_max)
			return EINVAL;
		v = FIELD_PREP(B_AX_MIN_PG_MASK, ch_cfg[ch].min) |
		    FIELD_PREP(B_AX_MAX_PG_MASK, ch_cfg[ch].max) |
		    (ch_cfg[ch].grp ? B_AX_GRP : 0);
		rtwb_write32(sc, R_AX_ACH0_PAGE_CTRL + ch * 4, v);
	}

	/* hfc_pub_ctrl */
	if (pub->grp0 + pub->grp1 != pub->pub_max)	/* hfc_pub_cfg_chk */
		return EIO;
	rtwb_write32(sc, R_AX_PUB_PAGE_CTRL1,
	    FIELD_PREP(B_AX_PUBPG_G0_MASK, pub->grp0) |
	    FIELD_PREP(B_AX_PUBPG_G1_MASK, pub->grp1));
	rtwb_write32(sc, R_AX_WP_PAGE_CTRL2,
	    FIELD_PREP(B_AX_WP_THRD_MASK, pub->wp_thrd));

	rtwb_hfc_mix_cfg(sc, pub, prec);
	if (en || h2c_en) {
		rtwb_hfc_func_en(sc, en, h2c_en);
		delay(10);
	}
	/*
	 * hfc_upd_ch_info only reads the per-channel page counters into
	 * rtw89's bookkeeping; nothing here uses them.
	 */
	return rtwb_hfc_upd_mix_info(sc);
}

/* rtw89_mac_dmac_pre_init */
static int
rtwb_mac_dmac_pre_init(struct rtwb_softc *sc)
{
	int error;

	/* rtw89_mac_hci_func_en_ax */
	rtwb_write32(sc, R_AX_DMAC_FUNC_EN, B_AX_MAC_FUNC_EN |
	    B_AX_DMAC_FUNC_EN | B_AX_DISPATCHER_EN | B_AX_PKT_BUF_EN);
	/* rtw89_mac_dmac_func_pre_en_ax */
	rtwb_write32(sc, R_AX_DMAC_CLK_EN, B_AX_DISPATCHER_CLK_EN);

	error = rtwb_mac_dle_init(sc, &rtwb_dle_mem_dlfw, &rtwb_dle_mem_scc);
	if (error) {
		printf("%s: DLE pre-init failed (%d): WDE 0x%08x PLE 0x%08x\n",
		    DEVNAME(sc), error, rtwb_read32(sc, R_AX_WDE_INI_STATUS),
		    rtwb_read32(sc, R_AX_PLE_INI_STATUS));
		return error;
	}
	error = rtwb_mac_hfc_init(sc, 0, 1);
	if (error) {
		printf("%s: HCI flow control pre-init failed (%d)\n",
		    DEVNAME(sc), error);
		return error;
	}
	return 0;
}

/* rtw89_mac_disable_cpu_ax */
void
rtwb_mac_disable_cpu(struct rtwb_softc *sc)
{
	sc->sc_flags &= ~RTWB_F_FW_RDY;

	rtwb_write32_clr(sc, R_AX_PLATFORM_ENABLE, B_AX_WCPU_EN);
	rtwb_write32_clr(sc, R_AX_WCPU_FW_CTRL, B_AX_WCPU_FWDL_EN |
	    B_AX_H2C_PATH_RDY | B_AX_FWDL_PATH_RDY);
	rtwb_write32_clr(sc, R_AX_SYS_CLK_CTRL, B_AX_CPU_CLK_EN);

	/* rtw89_disable_fw_watchdog, 885xB variant */
	rtwb_write32_clr(sc, R_AX_PLATFORM_ENABLE, B_AX_APB_WRAP_EN);
	rtwb_write32_set(sc, R_AX_PLATFORM_ENABLE, B_AX_APB_WRAP_EN);

	rtwb_write32_clr(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
	rtwb_write32_set(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
}

/*
 * rtw89_mac_enable_cpu_ax. With dlfw set the WCPU starts in its boot ROM
 * and waits for the firmware over the H2C path.
 */
int
rtwb_mac_enable_cpu(struct rtwb_softc *sc, uint8_t boot_reason, int dlfw)
{
	uint32_t v;

	if (rtwb_read32(sc, R_AX_PLATFORM_ENABLE) & B_AX_WCPU_EN)
		return EBUSY;

	rtwb_write32(sc, R_AX_UDM1, 0);
	rtwb_write32(sc, R_AX_UDM2, 0);
	rtwb_write32(sc, R_AX_HALT_H2C_CTRL, 0);
	rtwb_write32(sc, R_AX_HALT_C2H_CTRL, 0);
	rtwb_write32(sc, R_AX_HALT_H2C, 0);
	rtwb_write32(sc, R_AX_HALT_C2H, 0);

	rtwb_write32_set(sc, R_AX_SYS_CLK_CTRL, B_AX_CPU_CLK_EN);

	v = rtwb_read32(sc, R_AX_WCPU_FW_CTRL);
	v &= ~(B_AX_WCPU_FWDL_EN | B_AX_H2C_PATH_RDY | B_AX_FWDL_PATH_RDY |
	    B_AX_WCPU_FWDL_STS_MASK);
	v |= FIELD_PREP(B_AX_WCPU_FWDL_STS_MASK, RTW89_FWDL_INITIAL_STATE);
	if (dlfw)
		v |= B_AX_WCPU_FWDL_EN;
	rtwb_write32(sc, R_AX_WCPU_FW_CTRL, v);

	rtwb_write32_mask(sc, R_AX_SEC_CTRL, B_AX_SEC_IDMEM_SIZE_CONFIG_MASK,
	    0x2);
	rtwb_write16_mask(sc, R_AX_BOOT_REASON, B_AX_BOOT_REASON_MASK,
	    boot_reason);
	rtwb_write32_set(sc, R_AX_PLATFORM_ENABLE, B_AX_WCPU_EN);

	/* Booting without download is only used for WoWLAN; not supported. */
	KASSERT(dlfw);
	return 0;
}

/* rtw89_fwdl_check_path_ready_ax: h2c != 0 waits for the H2C path. */
int
rtwb_mac_fwdl_check_path_ready(struct rtwb_softc *sc, int h2c)
{
	uint32_t bit = h2c ? B_AX_H2C_PATH_RDY : B_AX_FWDL_PATH_RDY;

	return rtwb_poll32(sc, R_AX_WCPU_FW_CTRL, bit, bit, 1, FWDL_WAIT_CNT,
	    NULL);
}

/*
 * rtw89_mac_partial_init: enough of the MAC and host interface to
 * download and start the firmware.
 */
int
rtwb_mac_partial_init(struct rtwb_softc *sc)
{
	int error;

	/* rtw89_mac_ctrl_hci_dma_trx(rtwdev, true) */
	rtwb_write32_set(sc, R_AX_HCI_FUNC_EN,
	    B_AX_HCI_TXDMA_EN | B_AX_HCI_RXDMA_EN);

	if ((error = rtwb_mac_dmac_pre_init(sc)) != 0)
		return error;
	if ((error = rtwb_pci_mac_pre_init(sc)) != 0)
		return error;
	return rtwb_fw_download(sc);
}

/* rtw8852bx_mac_enable_bb_rf (__rtw8852bx_mac_enable_bb_rf, 8852B) */
static int
rtwb_mac_enable_bb_rf(struct rtwb_softc *sc)
{
	int error;

	rtwb_write8_set(sc, R_AX_SYS_FUNC_EN,
	    B_AX_FEN_BBRSTB | B_AX_FEN_BB_GLB_RSTN);
	rtwb_write32_mask(sc, R_AX_SPS_DIG_ON_CTRL0, B_AX_REG_ZCDC_H_MASK, 0x1);
	rtwb_write32_set(sc, R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
	rtwb_write32_clr(sc, R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
	rtwb_write32_set(sc, R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);

	error = rtwb_write_xtal_si(sc, XTAL_SI_WL_RFC_S0, 0xC7, FULL_BIT_MASK);
	if (error)
		return error;
	error = rtwb_write_xtal_si(sc, XTAL_SI_WL_RFC_S1, 0xC7, FULL_BIT_MASK);
	if (error)
		return error;

	rtwb_write8(sc, R_AX_PHYREG_SET, PHYREG_SET_XYN_CYCLE);
	return 0;
}

/* rtw8852bx_mac_disable_bb_rf (__rtw8852bx_mac_disable_bb_rf) */
static int
rtwb_mac_disable_bb_rf(struct rtwb_softc *sc)
{
	uint8_t wl_rfc_s0, wl_rfc_s1;
	int error;

	rtwb_write32_clr(sc, R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
	rtwb_write8_clr(sc, R_AX_SYS_FUNC_EN,
	    B_AX_FEN_BBRSTB | B_AX_FEN_BB_GLB_RSTN);

	if ((error = rtwb_read_xtal_si(sc, XTAL_SI_WL_RFC_S0, &wl_rfc_s0)) != 0)
		return error;
	wl_rfc_s0 &= ~XTAL_SI_RF00S_EN;
	error = rtwb_write_xtal_si(sc, XTAL_SI_WL_RFC_S0, wl_rfc_s0,
	    FULL_BIT_MASK);
	if (error)
		return error;

	if ((error = rtwb_read_xtal_si(sc, XTAL_SI_WL_RFC_S1, &wl_rfc_s1)) != 0)
		return error;
	wl_rfc_s1 &= ~XTAL_SI_RF10S_EN;
	return rtwb_write_xtal_si(sc, XTAL_SI_WL_RFC_S1, wl_rfc_s1,
	    FULL_BIT_MASK);
}

/* rtw89_chip_reset_bb_rf: pre-config BB/RF, BB reset/RFC reset. */
int
rtwb_mac_reset_bb_rf(struct rtwb_softc *sc)
{
	int error;

	if ((error = rtwb_mac_disable_bb_rf(sc)) != 0)
		return error;
	return rtwb_mac_enable_bb_rf(sc);
}

/* sys_init_ax: dmac_func_en_ax, cmac_func_en_ax(MAC_0), chip_func_en_ax */
static void
rtwb_mac_sys_init(struct rtwb_softc *sc)
{
	rtwb_write32(sc, R_AX_DMAC_FUNC_EN,
	    B_AX_MAC_FUNC_EN | B_AX_DMAC_FUNC_EN | B_AX_MAC_SEC_EN |
	    B_AX_DISPATCHER_EN | B_AX_DLE_CPUIO_EN | B_AX_PKT_IN_EN |
	    B_AX_DMAC_TBL_EN | B_AX_PKT_BUF_EN | B_AX_STA_SCH_EN |
	    B_AX_TXPKT_CTRL_EN | B_AX_WD_RLS_EN | B_AX_MPDU_PROC_EN |
	    B_AX_DMAC_CRPRT);
	rtwb_write32(sc, R_AX_DMAC_CLK_EN,
	    B_AX_MAC_SEC_CLK_EN | B_AX_DISPATCHER_CLK_EN |
	    B_AX_DLE_CPUIO_CLK_EN | B_AX_PKT_IN_CLK_EN | B_AX_STA_SCH_CLK_EN |
	    B_AX_TXPKT_CTRL_CLK_EN | B_AX_WD_RLS_CLK_EN | B_AX_BBRPT_CLK_EN);

	rtwb_write32_set(sc, R_AX_CK_EN,
	    B_AX_CMAC_CKEN | B_AX_PHYINTF_CKEN | B_AX_CMAC_DMA_CKEN |
	    B_AX_PTCLTOP_CKEN | B_AX_SCHEDULER_CKEN | B_AX_TMAC_CKEN |
	    B_AX_RMAC_CKEN);
	rtwb_write32_set(sc, R_AX_CMAC_FUNC_EN,
	    B_AX_CMAC_EN | B_AX_CMAC_TXEN | B_AX_CMAC_RXEN | B_AX_PHYINTF_EN |
	    B_AX_CMAC_DMA_EN | B_AX_PTCLTOP_EN | B_AX_SCHEDULER_EN |
	    B_AX_TMAC_EN | B_AX_RMAC_EN | B_AX_CMAC_CRPRT);

	rtwb_write32_set(sc, R_AX_SPS_DIG_ON_CTRL0, B_AX_OCP_L1_MASK);
}

/* sta_sch_init_ax (_patch_ss2f_path does not apply to 885xB) */
static int
rtwb_mac_sta_sch_init(struct rtwb_softc *sc)
{
	int error;

	if ((error = rtwb_mac_check_dmac_en(sc)) != 0)
		return error;

	rtwb_write8(sc, R_AX_SS_CTRL, rtwb_read8(sc, R_AX_SS_CTRL) | B_AX_SS_EN);
	if (rtwb_poll32(sc, R_AX_SS_CTRL, B_AX_SS_INIT_DONE_1,
	    B_AX_SS_INIT_DONE_1, 1, TRXCFG_WAIT_CNT, NULL)) {
		printf("%s: STA scheduler init timeout\n", DEVNAME(sc));
		return ETIMEDOUT;
	}
	rtwb_write32_set(sc, R_AX_SS_CTRL, B_AX_SS_WARM_INIT_FLG);
	rtwb_write32_clr(sc, R_AX_SS_CTRL, B_AX_SS_NONEMPTY_SS2FINFO_EN);
	return 0;
}

/* mpdu_proc_init_ax */
static int
rtwb_mac_mpdu_proc_init(struct rtwb_softc *sc)
{
	int error;

	if ((error = rtwb_mac_check_dmac_en(sc)) != 0)
		return error;

	rtwb_write32(sc, R_AX_ACTION_FWD0, TRXCFG_MPDU_PROC_ACT_FRWD);
	rtwb_write32(sc, R_AX_TF_FWD, TRXCFG_MPDU_PROC_TF_FRWD);
	rtwb_write32_set(sc, R_AX_MPDU_PROC, B_AX_APPEND_FCS | B_AX_A_ICV_ERR);
	rtwb_write32(sc, R_AX_CUT_AMSDU_CTRL, TRXCFG_MPDU_PROC_CUT_CTRL);
	return 0;
}

/* sec_eng_init_ax */
static int
rtwb_mac_sec_eng_init(struct rtwb_softc *sc)
{
	uint32_t v;
	int error;

	if ((error = rtwb_mac_check_dmac_en(sc)) != 0)
		return error;

	v = rtwb_read32(sc, R_AX_SEC_ENG_CTRL);
	v |= B_AX_CLK_EN_CGCMP | B_AX_CLK_EN_WAPI | B_AX_CLK_EN_WEP_TKIP;
	v |= B_AX_SEC_TX_ENC | B_AX_SEC_RX_DEC;
	v |= B_AX_MC_DEC | B_AX_BC_DEC;
	v &= ~B_AX_TX_PARTIAL_MODE;
	rtwb_write32(sc, R_AX_SEC_ENG_CTRL, v);

	rtwb_write32(sc, R_AX_SEC_MPDU_PROC, rtwb_read32(sc, R_AX_SEC_MPDU_PROC) |
	    B_AX_APPEND_ICV | B_AX_APPEND_MIC);
	return 0;
}

/*
 * dmac_init_ax, SCC layout. rtw89_mac_preload_init returns early for
 * 885xB chips.
 */
static int
rtwb_mac_dmac_init(struct rtwb_softc *sc)
{
	int error;

	if ((error = rtwb_mac_dle_init(sc, &rtwb_dle_mem_scc, NULL)) != 0) {
		printf("%s: DLE init failed (%d): WDE 0x%08x PLE 0x%08x\n",
		    DEVNAME(sc), error, rtwb_read32(sc, R_AX_WDE_INI_STATUS),
		    rtwb_read32(sc, R_AX_PLE_INI_STATUS));
		return error;
	}
	if ((error = rtwb_mac_hfc_init(sc, 1, 1)) != 0) {
		printf("%s: HCI flow control init failed (%d)\n", DEVNAME(sc),
		    error);
		return error;
	}
	if ((error = rtwb_mac_sta_sch_init(sc)) != 0)
		return error;
	if ((error = rtwb_mac_mpdu_proc_init(sc)) != 0)
		return error;
	return rtwb_mac_sec_eng_init(sc);
}

/* rtw89_mac_check_mac_en_ax(MAC_0, RTW89_CMAC_SEL) */
int
rtwb_mac_check_cmac_en(struct rtwb_softc *sc)
{
	uint32_t v = rtwb_read32(sc, R_AX_CMAC_FUNC_EN);

	if (v == RTW89_R32_EA || v == RTW89_R32_DEAD || !(v & B_AX_CMAC_EN))
		return EIO;
	return 0;
}

/* rtw89_hw_sch_tx_en_h2c (band 0) */
static int
rtwb_hw_sch_tx_en_h2c(struct rtwb_softc *sc, uint16_t tx_en, uint16_t mask)
{
	uint32_t h2c[4] = { 0 }, c2h[4];
	uint8_t func;
	int error;

	/* struct rtw89_h2creg_sch_tx_en: two words, header included. */
	h2c[0] = FIELD_PREP(RTW89_H2CREG_SCH_TX_EN_W0_EN, tx_en);
	h2c[1] = FIELD_PREP(RTW89_H2CREG_SCH_TX_EN_W1_MASK, mask) |
	    FIELD_PREP(RTW89_H2CREG_SCH_TX_EN_W1_BAND, 0);
	error = rtwb_fw_msg_reg(sc, RTW89_FWCMD_H2CREG_FUNC_SCH_TX_EN,
	    2 * sizeof(uint32_t) - RTW89_H2CREG_HDR_LEN, h2c, &func, c2h);
	if (error)
		return error;
	if (func != RTW89_FWCMD_C2HREG_FUNC_TX_PAUSE_RPT)
		return EINVAL;
	return 0;
}

/* rtw89_set_hw_sch_tx_en (MAC_0) */
static int
rtwb_set_hw_sch_tx_en(struct rtwb_softc *sc, uint16_t tx_en,
    uint16_t tx_en_mask)
{
	uint16_t val;
	int error;

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		return error;

	if (sc->sc_flags & RTWB_F_FW_RDY)
		return rtwb_hw_sch_tx_en_h2c(sc, tx_en, tx_en_mask);

	val = rtwb_read16(sc, R_AX_CTN_TXEN);
	val = (val & ~tx_en_mask) | (tx_en & tx_en_mask);
	rtwb_write16(sc, R_AX_CTN_TXEN, val);
	return 0;
}

/*
 * rtw89_mac_stop_sch_tx (MAC_0, RTW89_SCH_TX_SEL_ALL, the only selector
 * used so far): stop the TX scheduler, returning the previous enables.
 */
int
rtwb_mac_stop_sch_tx(struct rtwb_softc *sc, uint32_t *tx_en)
{
	*tx_en = rtwb_read16(sc, R_AX_CTN_TXEN);

	return rtwb_set_hw_sch_tx_en(sc, 0, B_AX_CTN_TXEN_ALL_MASK);
}

/* rtw89_mac_resume_sch_tx (MAC_0) */
int
rtwb_mac_resume_sch_tx(struct rtwb_softc *sc, uint32_t tx_en)
{
	return rtwb_set_hw_sch_tx_en(sc, tx_en, B_AX_CTN_TXEN_ALL_MASK);
}

/* scheduler_init_ax */
static void
rtwb_mac_scheduler_init(struct rtwb_softc *sc)
{
	rtwb_write32_mask(sc, R_AX_PREBKF_CFG_1, B_AX_SIFS_MACTXEN_T1_MASK,
	    SIFS_MACTXEN_T1);
	rtwb_write32_set(sc, R_AX_SCH_EXT_CTRL, B_AX_PORT_RST_TSF_ADV);
	rtwb_write32_clr(sc, R_AX_CCA_CFG_0, B_AX_BTCCA_EN);
	rtwb_write32_mask(sc, R_AX_PREBKF_CFG_0, B_AX_PREBKF_TIME_MASK,
	    SCH_PREBKF_24US);
}

/* addr_cam_init_ax */
static int
rtwb_mac_addr_cam_init(struct rtwb_softc *sc)
{
	uint32_t v;
	int i;

	v = rtwb_read32(sc, R_AX_ADDR_CAM_CTRL);
	v |= FIELD_PREP(B_AX_ADDR_CAM_RANGE_MASK, 0x7f) | B_AX_ADDR_CAM_CLR |
	    B_AX_ADDR_CAM_EN;
	rtwb_write32(sc, R_AX_ADDR_CAM_CTRL, v);

	for (i = 0; rtwb_read16(sc, R_AX_ADDR_CAM_CTRL) & B_AX_ADDR_CAM_CLR;
	    i++) {
		if (i >= TRXCFG_WAIT_CNT) {
			printf("%s: address CAM reset timeout\n", DEVNAME(sc));
			return ETIMEDOUT;
		}
		delay(1);
	}
	return 0;
}

/* rx_fltr_init_ax, with rtw89's default filter (hal.rx_fltr) */
static void
rtwb_mac_rx_fltr_init(struct rtwb_softc *sc)
{
	/* rtw89_mac_typ_fltr_opt_ax(RTW89_FWD_TO_HOST): MGNT, CTRL, DATA */
	rtwb_write32(sc, R_AX_MGNT_FLTR, RX_FLTR_FRAME_TO_HOST);
	rtwb_write32(sc, R_AX_CTRL_FLTR, RX_FLTR_FRAME_TO_HOST);
	rtwb_write32(sc, R_AX_DATA_FLTR, RX_FLTR_FRAME_TO_HOST);

	rtwb_write32(sc, R_AX_RX_FLTR_OPT, DEFAULT_AX_RX_FLTR);
	rtwb_write16(sc, R_AX_PLCP_HDR_FLTR,
	    B_AX_CCK_CRC_CHK | B_AX_CCK_SIG_CHK | B_AX_LSIG_PARITY_CHK_EN |
	    B_AX_SIGA_CRC_CHK | B_AX_VHT_SU_SIGB_CRC_CHK |
	    B_AX_VHT_MU_SIGB_CRC_CHK | B_AX_HE_SIGB_CRC_CHK);
}

/* cca_ctrl_init_ax, with _patch_dis_resp_chk for 8852B */
static void
rtwb_mac_cca_ctrl_init(struct rtwb_softc *sc)
{
	uint32_t v;

	v = rtwb_read32(sc, R_AX_CCA_CONTROL);
	v |= B_AX_TB_CHK_BASIC_NAV | B_AX_TB_CHK_BTCCA | B_AX_TB_CHK_EDCCA |
	    B_AX_TB_CHK_CCA_P20 | B_AX_SIFS_CHK_BTCCA | B_AX_SIFS_CHK_CCA_P20 |
	    B_AX_CTN_CHK_INTRA_NAV | B_AX_CTN_CHK_BASIC_NAV |
	    B_AX_CTN_CHK_BTCCA | B_AX_CTN_CHK_EDCCA | B_AX_CTN_CHK_CCA_S80 |
	    B_AX_CTN_CHK_CCA_S40 | B_AX_CTN_CHK_CCA_S20 | B_AX_CTN_CHK_CCA_P20;
	v &= ~(B_AX_TB_CHK_TX_NAV | B_AX_TB_CHK_CCA_S80 | B_AX_TB_CHK_CCA_S40 |
	    B_AX_TB_CHK_CCA_S20 | B_AX_SIFS_CHK_CCA_S80 |
	    B_AX_SIFS_CHK_CCA_S40 | B_AX_SIFS_CHK_CCA_S20 |
	    B_AX_CTN_CHK_TXNAV | B_AX_SIFS_CHK_EDCCA);
	rtwb_write32(sc, R_AX_CCA_CONTROL, v);

	rtwb_write32(sc, R_AX_RSP_CHK_SIG, rtwb_read32(sc, R_AX_RSP_CHK_SIG) &
	    ~(B_AX_RSP_CHK_TXNAV | B_AX_RSP_CHK_INTRA_NAV |
	    B_AX_RSP_CHK_BASIC_NAV));
	rtwb_write32(sc, R_AX_TRXPTCL_RESP_0,
	    rtwb_read32(sc, R_AX_TRXPTCL_RESP_0) &
	    ~(B_AX_RSP_CHK_SEC_CCA_80 | B_AX_RSP_CHK_SEC_CCA_40 |
	    B_AX_RSP_CHK_SEC_CCA_20 | B_AX_RSP_CHK_BTCCA |
	    B_AX_RSP_CHK_EDCCA | B_AX_RSP_CHK_CCA));
}

/* nav_ctrl_init_ax */
static void
rtwb_mac_nav_ctrl_init(struct rtwb_softc *sc)
{
	rtwb_write32_set(sc, R_AX_WMAC_NAV_CTL, B_AX_WMAC_PLCP_UP_NAV_EN |
	    B_AX_WMAC_TF_UP_NAV_EN | B_AX_WMAC_NAV_UPPER_EN);
	rtwb_write32_mask(sc, R_AX_WMAC_NAV_CTL, B_AX_WMAC_NAV_UPPER_MASK,
	    NAV_25MS);
}

/* spatial_reuse_init_ax */
static void
rtwb_mac_spatial_reuse_init(struct rtwb_softc *sc)
{
	rtwb_write8_clr(sc, R_AX_RX_SR_CTRL, B_AX_SR_EN);
	rtwb_write8_set(sc, R_AX_BSSID_SRC_CTRL, B_AX_PLCP_SRC_EN);
}

/* tmac_init_ax */
static void
rtwb_mac_tmac_init(struct rtwb_softc *sc)
{
	rtwb_write32_clr(sc, R_AX_MAC_LOOPBACK, B_AX_MACLBK_EN);
	rtwb_write32_mask(sc, R_AX_TCR0, B_AX_TCR_UDF_THSD_MASK, TCR_UDF_THSD);
	rtwb_write32_mask(sc, R_AX_TXD_FIFO_CTRL,
	    B_AX_TXDFIFO_HIGH_MCS_THRE_MASK, TXDFIFO_HIGH_MCS_THRE);
	rtwb_write32_mask(sc, R_AX_TXD_FIFO_CTRL,
	    B_AX_TXDFIFO_LOW_MCS_THRE_MASK, TXDFIFO_LOW_MCS_THRE);
}

/* trxptcl_init_ax, with rtw8852b_rrsr_cfgs */
static void
rtwb_mac_trxptcl_init(struct rtwb_softc *sc)
{
	uint32_t v;

	v = rtwb_read32(sc, R_AX_TRXPTCL_RESP_0);
	v &= ~(B_AX_WMAC_SPEC_SIFS_CCK_MASK | B_AX_WMAC_SPEC_SIFS_OFDM_MASK);
	v |= FIELD_PREP(B_AX_WMAC_SPEC_SIFS_CCK_MASK, WMAC_SPEC_SIFS_CCK) |
	    FIELD_PREP(B_AX_WMAC_SPEC_SIFS_OFDM_MASK, WMAC_SPEC_SIFS_OFDM_52B);
	rtwb_write32(sc, R_AX_TRXPTCL_RESP_0, v);

	rtwb_write32_set(sc, R_AX_RXTRIG_TEST_USER_2, B_AX_RXTRIG_FCSCHK_EN);

	rtwb_write32_mask(sc, R_AX_TRXPTCL_RRSR_CTL_0,
	    B_AX_WMAC_RESP_REF_RATE_SEL, 0);
	rtwb_write32_mask(sc, R_AX_TRXPTCL_RRSR_CTL_0,
	    B_AX_WMAC_RESP_RSC_MASK, 2);
}

/* rmac_init_ax, MAC_0 */
#define RTWB_RMAC_CCA_TO	32	/* TRXCFG_RMAC_CCA_TO */
#define RTWB_RMAC_DATA_TO	15	/* TRXCFG_RMAC_DATA_TO */
#define RTWB_RX_MAX_LEN_UNIT	512	/* RX_MAX_LEN_UNIT */
#define RTWB_PLD_RLS_MAX_PG	127	/* PLD_RLS_MAX_PG */
#define RTWB_RX_SPEC_MAX_LEN	(11454 + RTWB_RX_MAX_LEN_UNIT)

static void
rtwb_mac_rmac_init(struct rtwb_softc *sc)
{
	const struct rtwb_dle_mem *cfg = &rtwb_dle_mem_scc;
	uint32_t rx_qta, rx_max_len;
	uint16_t v;

	/* rst_bacam: rtw89 only warns if the reset does not complete. */
	rtwb_write32_mask(sc, R_AX_RESPBA_CAM_CTRL, B_AX_BACAM_RST_MASK,
	    S_AX_BACAM_RST_ALL);
	if (rtwb_poll32(sc, R_AX_RESPBA_CAM_CTRL, B_AX_BACAM_RST_MASK, 0,
	    1, 1000, NULL))
		printf("%s: failed to reset BA CAM\n", DEVNAME(sc));

	rtwb_write8_set(sc, R_AX_RESPBA_CAM_CTRL, B_AX_SSN_SEL);

	v = rtwb_read16(sc, R_AX_DLK_PROTECT_CTL);
	v &= ~(B_AX_RX_DLK_DATA_TIME_MASK | B_AX_RX_DLK_CCA_TIME_MASK);
	v |= FIELD_PREP(B_AX_RX_DLK_DATA_TIME_MASK, RTWB_RMAC_DATA_TO) |
	    FIELD_PREP(B_AX_RX_DLK_CCA_TIME_MASK, RTWB_RMAC_CCA_TO);
	rtwb_write16(sc, R_AX_DLK_PROTECT_CTL, v);

	rtwb_write8_mask(sc, R_AX_RCR, B_AX_CH_EN_MASK, 0x1);

	/* dle_info c0_rx_qta and ple_pg_size of the SCC layout */
	rx_qta = MIN(cfg->ple_min->cma0_dma, RTWB_PLD_RLS_MAX_PG);
	rx_max_len = MIN(rx_qta * cfg->ple_size->pge_size,
	    RTWB_RX_SPEC_MAX_LEN) / RTWB_RX_MAX_LEN_UNIT;
	rtwb_write32_mask(sc, R_AX_RX_FLTR_OPT, B_AX_RX_MPDU_MAX_LEN_MASK,
	    rx_max_len);

	rtwb_write8_clr(sc, R_AX_PLCP_HDR_FLTR, B_AX_VHT_SU_SIGB_CRC_CHK);
}

/* cmac_com_init_ax */
static void
rtwb_mac_cmac_com_init(struct rtwb_softc *sc)
{
	uint32_t v;

	v = rtwb_read32(sc, R_AX_TX_SUB_CARRIER_VALUE);
	v &= ~(B_AX_TXSC_20M_MASK | B_AX_TXSC_40M_MASK | B_AX_TXSC_80M_MASK);
	rtwb_write32(sc, R_AX_TX_SUB_CARRIER_VALUE, v);

	rtwb_write32_mask(sc, R_AX_PTCL_RRSR1, B_AX_RRSR_RATE_EN_MASK,
	    RRSR_OFDM_CCK_EN);
}

/* ptcl_init_ax, PCIe, MAC_0 */
static void
rtwb_mac_ptcl_init(struct rtwb_softc *sc)
{
	uint32_t v;

	v = rtwb_read32(sc, R_AX_SIFS_SETTING);
	v &= ~(B_AX_HW_CTS2SELF_PKT_LEN_TH_MASK |
	    B_AX_HW_CTS2SELF_PKT_LEN_TH_TWW_MASK);
	v |= FIELD_PREP(B_AX_HW_CTS2SELF_PKT_LEN_TH_MASK, S_AX_CTS2S_TH_1K) |
	    FIELD_PREP(B_AX_HW_CTS2SELF_PKT_LEN_TH_TWW_MASK,
	    S_AX_CTS2S_TH_SEC_256B) | B_AX_HW_CTS2SELF_EN;
	rtwb_write32(sc, R_AX_SIFS_SETTING, v);

	v = rtwb_read32(sc, R_AX_PTCL_FSM_MON);
	v &= ~(B_AX_PTCL_TX_ARB_TO_THR_MASK | B_AX_PTCL_TX_ARB_TO_MODE);
	v |= FIELD_PREP(B_AX_PTCL_TX_ARB_TO_THR_MASK, S_AX_PTCL_TO_2MS);
	rtwb_write32(sc, R_AX_PTCL_FSM_MON, v);

	rtwb_write8_set(sc, R_AX_PTCL_COMMON_SETTING_0,
	    B_AX_CMAC_TX_MODE_0 | B_AX_CMAC_TX_MODE_1);
	rtwb_write8_clr(sc, R_AX_PTCL_COMMON_SETTING_0,
	    B_AX_PTCL_TRIGGER_SS_EN_0 | B_AX_PTCL_TRIGGER_SS_EN_1 |
	    B_AX_PTCL_TRIGGER_SS_EN_UL);
	rtwb_write8_mask(sc, R_AX_PTCLRPT_FULL_HDL, B_AX_SPE_RPT_PATH_MASK,
	    FWD_TO_WLCPU);

	rtwb_write32_mask(sc, R_AX_AGG_LEN_VHT_0, B_AX_AMPDU_MAX_LEN_VHT_MASK,
	    0x3FF80);
}

/*
 * cmac_init_ax(MAC_0). Every step starts with the CMAC enable check, as
 * in rtw89.
 */
static int
rtwb_mac_cmac_init(struct rtwb_softc *sc)
{
	int error;

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		goto fail;
	rtwb_mac_scheduler_init(sc);

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		goto fail;
	if ((error = rtwb_mac_addr_cam_init(sc)) != 0)
		return error;

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		goto fail;
	rtwb_mac_rx_fltr_init(sc);

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		goto fail;
	rtwb_mac_cca_ctrl_init(sc);

	rtwb_mac_nav_ctrl_init(sc);	/* no enable check in rtw89 */

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		goto fail;
	rtwb_mac_spatial_reuse_init(sc);

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		goto fail;
	rtwb_mac_tmac_init(sc);

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		goto fail;
	rtwb_mac_trxptcl_init(sc);

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		goto fail;
	rtwb_mac_rmac_init(sc);

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		goto fail;
	rtwb_mac_cmac_com_init(sc);

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		goto fail;
	rtwb_mac_ptcl_init(sc);

	/* cmac_dma_init_ax (885xB only) */
	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		goto fail;
	rtwb_write8_clr(sc, R_AX_RXDMA_CTRL_0, RX_FULL_MODE);
	return 0;

fail:
	printf("%s: CMAC0 not enabled\n", DEVNAME(sc));
	return error;
}

/*
 * enable_imr_ax(MAC_0, RTW89_DMAC_SEL) with rtw8852b_imr_info. Some of
 * the 8852B's set/clear masks are 0; rtw89 still does the read-modify-
 * write, and so do we.
 */
static void
rtwb_mac_dmac_imr_enable(struct rtwb_softc *sc)
{
	/* rtw89_wdrls_imr_enable */
	rtwb_write32_clr(sc, R_AX_WDRLS_ERR_IMR, B_AX_WDRLS_IMR_EN_CLR);
	rtwb_write32_set(sc, R_AX_WDRLS_ERR_IMR, B_AX_WDRLS_IMR_SET);

	/* rtw89_wsec_imr_enable */
	rtwb_write32_set(sc, R_AX_SEC_DEBUG, B_AX_IMR_ERROR);

	/* rtw89_mpdu_trx_imr_enable */
	rtwb_write32_clr(sc, R_AX_MPDU_TX_ERR_IMR,
	    B_AX_TX_GET_ERRPKTID_INT_EN | B_AX_TX_NXT_ERRPKTID_INT_EN |
	    B_AX_TX_MPDU_SIZE_ZERO_INT_EN | B_AX_TX_OFFSET_ERR_INT_EN |
	    B_AX_TX_HDR3_SIZE_ERR_INT_EN);
	rtwb_write32_set(sc, R_AX_MPDU_TX_ERR_IMR, 0);	/* mpdu_tx_imr_set */
	rtwb_write32_clr(sc, R_AX_MPDU_RX_ERR_IMR,
	    B_AX_GETPKTID_ERR_INT_EN | B_AX_MHDRLEN_ERR_INT_EN |
	    B_AX_RPT_ERR_INT_EN);
	rtwb_write32_set(sc, R_AX_MPDU_RX_ERR_IMR, 0);	/* mpdu_rx_imr_set */

	/* rtw89_sta_sch_imr_enable */
	rtwb_write32_clr(sc, R_AX_STA_SCHEDULER_ERR_IMR,
	    B_AX_SEARCH_HANG_TIMEOUT_INT_EN | B_AX_RPT_HANG_TIMEOUT_INT_EN |
	    B_AX_PLE_B_PKTID_ERR_INT_EN);
	rtwb_write32_set(sc, R_AX_STA_SCHEDULER_ERR_IMR,
	    B_AX_STA_SCHEDULER_IMR_SET);

	/* rtw89_txpktctl_imr_enable */
	rtwb_write32_clr(sc, R_AX_TXPKTCTL_ERR_IMR_ISR,
	    B_AX_TXPKTCTL_IMR_B0_CLR);
	rtwb_write32_set(sc, R_AX_TXPKTCTL_ERR_IMR_ISR,
	    B_AX_TXPKTCTL_IMR_B0_SET);
	rtwb_write32_clr(sc, R_AX_TXPKTCTL_ERR_IMR_ISR_B1,
	    B_AX_TXPKTCTL_IMR_B1_CLR);
	rtwb_write32_set(sc, R_AX_TXPKTCTL_ERR_IMR_ISR_B1,
	    B_AX_TXPKTCTL_IMR_B1_SET);

	/* rtw89_wde_imr_enable, rtw89_ple_imr_enable */
	rtwb_write32_clr(sc, R_AX_WDE_ERR_IMR, B_AX_WDE_IMR_CLR);
	rtwb_write32_set(sc, R_AX_WDE_ERR_IMR, B_AX_WDE_IMR_SET);
	rtwb_write32_clr(sc, R_AX_PLE_ERR_IMR, B_AX_PLE_IMR_CLR);
	rtwb_write32_set(sc, R_AX_PLE_ERR_IMR, B_AX_PLE_IMR_SET);

	/* rtw89_pktin_imr_enable */
	rtwb_write32_set(sc, R_AX_PKTIN_ERR_IMR, B_AX_PKTIN_GETPKTID_ERR_INT_EN);

	/* rtw89_dispatcher_imr_enable */
	rtwb_write32_clr(sc, R_AX_HOST_DISPATCHER_ERR_IMR,
	    B_AX_HOST_DISP_IMR_CLR);
	rtwb_write32_set(sc, R_AX_HOST_DISPATCHER_ERR_IMR,
	    B_AX_HOST_DISP_IMR_SET);
	rtwb_write32_clr(sc, R_AX_CPU_DISPATCHER_ERR_IMR,
	    B_AX_CPU_DISP_IMR_CLR);
	rtwb_write32_set(sc, R_AX_CPU_DISPATCHER_ERR_IMR,
	    B_AX_CPU_DISP_IMR_SET);
	rtwb_write32_clr(sc, R_AX_OTHER_DISPATCHER_ERR_IMR,
	    B_AX_OTHER_DISP_IMR_CLR);
	rtwb_write32_set(sc, R_AX_OTHER_DISPATCHER_ERR_IMR, 0);

	/* rtw89_cpuio_imr_enable */
	rtwb_write32_clr(sc, R_AX_CPUIO_ERR_IMR, B_AX_CPUIO_IMR_CLR);
	rtwb_write32_set(sc, R_AX_CPUIO_ERR_IMR, B_AX_CPUIO_IMR_SET);

	/* rtw89_bbrpt_imr_enable */
	rtwb_write32_set(sc, R_AX_BBRPT_COM_ERR_IMR_ISR,
	    B_AX_BBRPT_COM_NULL_PLPKTID_ERR_INT_EN);
	rtwb_write32_clr(sc, R_AX_BBRPT_CHINFO_ERR_IMR_ISR,
	    B_AX_BBRPT_CHINFO_IMR_CLR);
	rtwb_write32_set(sc, R_AX_BBRPT_CHINFO_ERR_IMR_ISR, 0);
	rtwb_write32_set(sc, R_AX_BBRPT_DFS_ERR_IMR_ISR,
	    B_AX_BBRPT_DFS_TO_ERR_INT_EN);
	rtwb_write32_set(sc, R_AX_LA_ERRFLAG, B_AX_LA_IMR_DATA_LOSS_ERR);
}

/* enable_imr_ax(MAC_0, RTW89_CMAC_SEL) with rtw8852b_imr_info */
static void
rtwb_mac_cmac_imr_enable(struct rtwb_softc *sc)
{
	/* rtw89_scheduler_imr_enable */
	rtwb_write32_clr(sc, R_AX_SCHEDULE_ERR_IMR,
	    B_AX_SORT_NON_IDLE_ERR_INT_EN | B_AX_FSM_TIMEOUT_ERR_INT_EN);
	rtwb_write32_set(sc, R_AX_SCHEDULE_ERR_IMR, B_AX_FSM_TIMEOUT_ERR_INT_EN);

	/* rtw89_ptcl_imr_enable */
	rtwb_write32_clr(sc, R_AX_PTCL_IMR0, B_AX_PTCL_IMR_CLR_ALL);
	rtwb_write32_set(sc, R_AX_PTCL_IMR0, B_AX_PTCL_IMR_SET);

	/* rtw89_cdma_imr_enable */
	rtwb_write32_clr(sc, R_AX_DLE_CTRL, B_AX_DLE_IMR_CLR);
	rtwb_write32_set(sc, R_AX_DLE_CTRL, B_AX_DLE_IMR_SET);

	/* rtw89_phy_intf_imr_enable */
	rtwb_write32_clr(sc, R_AX_PHYINFO_ERR_IMR, 0);
	rtwb_write32_set(sc, R_AX_PHYINFO_ERR_IMR, 0);

	/* rtw89_rmac_imr_enable */
	rtwb_write32_clr(sc, R_AX_RMAC_ERR_ISR, B_AX_RMAC_IMR_CLR);
	rtwb_write32_set(sc, R_AX_RMAC_ERR_ISR, B_AX_RMAC_IMR_SET);

	/* rtw89_tmac_imr_enable */
	rtwb_write32_clr(sc, R_AX_TMAC_ERR_IMR_ISR, B_AX_TMAC_IMR_CLR);
	rtwb_write32_set(sc, R_AX_TMAC_ERR_IMR_ISR, B_AX_TMAC_IMR_SET);
}

/*
 * trx_init_ax. The SCC layout has no CMAC1 RX quota, so DBCC stays off
 * (rtw89_mac_is_qta_dbcc).
 */
static int
rtwb_mac_trx_init(struct rtwb_softc *sc)
{
	int error;

	if ((error = rtwb_mac_dmac_init(sc)) != 0)
		return error;
	if ((error = rtwb_mac_cmac_init(sc)) != 0)
		return error;

	if ((error = rtwb_mac_check_dmac_en(sc)) != 0) {
		printf("%s: DMAC not ready for IMR\n", DEVNAME(sc));
		return error;
	}
	rtwb_mac_dmac_imr_enable(sc);
	if ((error = rtwb_mac_check_cmac_en(sc)) != 0) {
		printf("%s: CMAC0 not ready for IMR\n", DEVNAME(sc));
		return error;
	}
	rtwb_mac_cmac_imr_enable(sc);

	/* err_imr_ctrl_ax(rtwdev, true); no CMAC1 on 885xB */
	rtwb_write32(sc, R_AX_DMAC_ERR_IMR, DMAC_ERR_IMR_EN);
	rtwb_write32(sc, R_AX_CMAC_ERR_IMR, CMAC0_ERR_IMR_EN);

	/* set_host_rpr_ax, PCIe */
	rtwb_write32_mask(sc, R_AX_WDRLS_CFG, B_AX_WDRLS_MODE_MASK,
	    RTW89_RPR_MODE_POH);
	rtwb_write32_set(sc, R_AX_RLSRPT0_CFG0, B_AX_RLSRPT0_FLTR_MAP_MASK);
	rtwb_write32_mask(sc, R_AX_RLSRPT0_CFG1, B_AX_RLSRPT0_AGGNUM_MASK, 30);
	rtwb_write32_mask(sc, R_AX_RLSRPT0_CFG1, B_AX_RLSRPT0_TO_MASK, 255);
	return 0;
}

/*
 * rtw89_mac_preinit + rtw89_mac_init: power on, download the firmware and
 * bring the MAC up for normal operation. On failure the chip is powered
 * off again.
 *
 * rtw89_mac_feat_init is a no-op (bacam_ver is RTW89_BACAM_V0), and the
 * early H2C list rtw89_fw_send_all_early_h2c sends is only filled from
 * debugfs.
 */
int
rtwb_mac_init(struct rtwb_softc *sc)
{
	int error;

	/* rtw89_mac_preinit; mac_func_en is NULL on AX. */
	if ((error = rtwb_mac_pwr_on(sc)) != 0)
		return error;

	if ((error = rtwb_mac_partial_init(sc)) != 0)
		goto fail;
	if ((error = rtwb_mac_enable_bb_rf(sc)) != 0)
		goto fail;
	rtwb_mac_sys_init(sc);
	if ((error = rtwb_mac_trx_init(sc)) != 0)
		goto fail;
	if ((error = rtwb_pci_mac_post_init(sc)) != 0)
		goto fail;

	/* rtw89 ignores the result of this one. */
	rtwb_fw_h2c_set_ofld_cfg(sc);
	return 0;

fail:
	rtwb_mac_pwr_off(sc);
	return error;
}

/*
 * rtw89_mac_get_txpwr_cr_ax for PHY_0: TX power registers must lie in the
 * CMAC range. The queue layout is always SCC on AX (rtw89_core_init), so
 * CMAC1 registers are unavailable.
 */
static int
rtwb_mac_get_txpwr_cr(struct rtwb_softc *sc, uint32_t reg_base,
    uint32_t *cr)
{
	if (reg_base < R_AX_PWR_RATE_CTRL || reg_base > CMAC1_END_ADDR_AX ||
	    reg_base >= CMAC1_START_ADDR_AX) {
		printf("%s: TX power register 0x%x out of range\n",
		    DEVNAME(sc), reg_base);
		return EINVAL;
	}
	*cr = reg_base;
	return 0;
}

/* rtw89_mac_txpwr_write32(rtwdev, RTW89_PHY_0, ...) */
int
rtwb_mac_txpwr_write32(struct rtwb_softc *sc, uint32_t reg_base,
    uint32_t val)
{
	uint32_t cr;
	int error;

	if ((error = rtwb_mac_get_txpwr_cr(sc, reg_base, &cr)) != 0)
		return error;
	rtwb_write32(sc, cr, val);
	return 0;
}

/* rtw89_mac_txpwr_write32_mask(rtwdev, RTW89_PHY_0, ...) */
int
rtwb_mac_txpwr_write32_mask(struct rtwb_softc *sc, uint32_t reg_base,
    uint32_t mask, uint32_t val)
{
	uint32_t cr;
	int error;

	if ((error = rtwb_mac_get_txpwr_cr(sc, reg_base, &cr)) != 0)
		return error;
	rtwb_write32_mask(sc, cr, mask, val);
	return 0;
}

/*
 * rtw89_mac_cfg_ppdu_status_bands -> rtw89_mac_cfg_ppdu_status_ax (MAC_0;
 * DBCC is never enabled). Their siblings rtw89_mac_set_edcca_mode_bands
 * and rtw89_mac_cfg_phy_rpt_bands do nothing on AX chips (no
 * set_edcca_mode / cfg_phy_rpt hooks in rtw89_mac_gen_ax).
 */
int
rtwb_mac_cfg_ppdu_status(struct rtwb_softc *sc, int enable)
{
	int error;

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		return error;

	if (!enable) {
		rtwb_write32_clr(sc, R_AX_PPDU_STAT, B_AX_PPDU_STAT_RPT_EN);
		return 0;
	}

	rtwb_write32(sc, R_AX_PPDU_STAT, B_AX_PPDU_STAT_RPT_EN |
	    B_AX_APP_MAC_INFO_RPT | B_AX_APP_PLCP_HDR_RPT |
	    B_AX_PPDU_STAT_RPT_CRC32);
	rtwb_write32_mask(sc, R_AX_HW_RPT_FWD, B_AX_FWD_PPDU_STAT_MASK,
	    RTW89_PRPT_DEST_HOST);
	return 0;
}

/*
 * rtw89_mac_update_rts_threshold (MAC_0). rtw89 takes the threshold from
 * wiphy->rts_threshold, which is (u32)-1 ("off") unless userspace sets
 * one; nothing sets one here, so the defaults apply.
 */
void
rtwb_mac_update_rts_threshold(struct rtwb_softc *sc)
{
#define MAC_AX_TIME_TH_SH	5
#define MAC_AX_LEN_TH_SH	4
#define MAC_AX_TIME_TH_MAX	255
#define MAC_AX_LEN_TH_MAX	255
#define MAC_AX_TIME_TH_DEF	88
#define MAC_AX_LEN_TH_DEF	4080
	uint32_t time_th = MAC_AX_TIME_TH_DEF;
	uint32_t len_th = MAC_AX_LEN_TH_DEF;

	time_th = MIN(time_th >> MAC_AX_TIME_TH_SH, MAC_AX_TIME_TH_MAX);
	len_th = MIN(len_th >> MAC_AX_LEN_TH_SH, MAC_AX_LEN_TH_MAX);

	rtwb_write16_mask(sc, R_AX_AGG_LEN_HT_0, B_AX_RTS_TXTIME_TH_MASK,
	    time_th);
	rtwb_write16_mask(sc, R_AX_AGG_LEN_HT_0, B_AX_RTS_LEN_TH_MASK, len_th);
#undef MAC_AX_TIME_TH_SH
#undef MAC_AX_LEN_TH_SH
#undef MAC_AX_TIME_TH_MAX
#undef MAC_AX_LEN_TH_MAX
#undef MAC_AX_TIME_TH_DEF
#undef MAC_AX_LEN_TH_DEF
}

/*
 * rtw89_mac_flush_txq(drop = true): wait for the TX queues of the data
 * link engine to drain (dle_is_txq_empty). With drop set, rtw89 only
 * reports a timeout while associated or scanning.
 */
void
rtwb_mac_flush_txq(struct rtwb_softc *sc)
{
	const uint32_t msk = B_AX_WDE_EMPTY_QUE_CMAC0_ALL_AC |
	    B_AX_WDE_EMPTY_QUE_CMAC0_MBH | B_AX_WDE_EMPTY_QUE_CMAC1_MBH |
	    B_AX_WDE_EMPTY_QUE_CMAC0_WMM0 | B_AX_WDE_EMPTY_QUE_CMAC0_WMM1 |
	    B_AX_WDE_EMPTY_QUE_OTHERS | B_AX_PLE_EMPTY_QUE_DMAC_MPDU_TX |
	    B_AX_PLE_EMPTY_QTA_DMAC_H2C | B_AX_PLE_EMPTY_QUE_DMAC_SEC_TX |
	    B_AX_WDE_EMPTY_QUE_DMAC_PKTIN | B_AX_WDE_EMPTY_QTA_DMAC_HIF |
	    B_AX_WDE_EMPTY_QTA_DMAC_WLAN_CPU | B_AX_WDE_EMPTY_QTA_DMAC_PKTIN |
	    B_AX_WDE_EMPTY_QTA_DMAC_CPUIO | B_AX_PLE_EMPTY_QTA_DMAC_B0_TXPL |
	    B_AX_PLE_EMPTY_QTA_DMAC_B1_TXPL | B_AX_PLE_EMPTY_QTA_DMAC_MPDU_TX |
	    B_AX_PLE_EMPTY_QTA_DMAC_CPUIO | B_AX_WDE_EMPTY_QTA_DMAC_DATA_CPU |
	    B_AX_PLE_EMPTY_QTA_DMAC_WLAN_CPU;

	if (!(sc->sc_flags & RTWB_F_POWERON))
		return;
	rtwb_poll32(sc, R_AX_DLE_EMPTY0, msk, msk, 10000, 200000, NULL);
}

/*
 * Interface (vif) setup: rtw89_mac_add_vif/rtw89_mac_remove_vif. rtwb has
 * one vif, on port 0 of MAC 0, so the port registers are at their base
 * addresses plus port * 0x40 (rtw89_mac_reg_by_port).
 */
#define BCN_INTERVAL		100
#define BCN_ERLY_DEF		160
#define BCN_SETUP_DEF		2
#define BCN_HOLD_DEF		200
#define BCN_MASK_DEF		0
#define TBTT_ERLY_DEF		5
#define TBTT_AGG_DEF		1
#define BCN_ERLY_SET_DLY	(10 * 2)

static uint32_t
rtwb_port_reg(struct rtwb_softc *sc, uint32_t base)
{
	return base + sc->sc_vif.port * 0x40;
}

/*
 * rtw89_mac_port_cfg_func_sw. The 8852A and AP-mode steps do not apply.
 * Without a BSS the beacon interval is 0 and this sleeps 1 ms.
 */
static void
rtwb_mac_port_cfg_func_sw(struct rtwb_softc *sc)
{
	uint32_t port_cfg = rtwb_port_reg(sc, R_AX_PORT_CFG_P0);

	if (!(rtwb_read32(sc, port_cfg) & B_AX_PORT_FUNC_EN))
		return;

	tsleep_nsec(&nowake, 0, "rtwbport",
	    MSEC_TO_NSEC(sc->sc_vif.beacon_int + 1));
	rtwb_write32_clr(sc, port_cfg, B_AX_PORT_FUNC_EN | B_AX_BRK_SETUP);
	rtwb_write32_set(sc, port_cfg, B_AX_TSFTR_RST);
	rtwb_write32(sc, rtwb_port_reg(sc, R_AX_BCN_CNT_TMR_P0), 0);
}

/* rtw89_mac_port_cfg_rx_sync */
void
rtwb_mac_port_cfg_rx_sync(struct rtwb_softc *sc, int en)
{
	uint32_t port_cfg = rtwb_port_reg(sc, R_AX_PORT_CFG_P0);

	if (en)
		rtwb_write32_set(sc, port_cfg, B_AX_TSF_UDT_EN);
	else
		rtwb_write32_clr(sc, port_cfg, B_AX_TSF_UDT_EN);
}

/*
 * rtw89_mac_port_update for a station vif, unassociated (NO_LINK) or
 * associated (INFRA). The BSS is not a nontransmitted BSSID.
 */
void
rtwb_mac_port_update(struct rtwb_softc *sc)
{
	static const uint32_t hiq_win[RTW89_PORT_NUM] = {
		R_AX_P0MB_HGQ_WINDOW_CFG_0, R_AX_PORT_HGQ_WINDOW_CFG,
		R_AX_PORT_HGQ_WINDOW_CFG + 1, R_AX_PORT_HGQ_WINDOW_CFG + 2,
		R_AX_PORT_HGQ_WINDOW_CFG + 3,
	};
	static const uint32_t bss_color_masks[RTW89_PORT_NUM] = {
		B_AX_BSS_COLOB_AX_PORT_0_MASK, B_AX_BSS_COLOB_AX_PORT_1_MASK,
		B_AX_BSS_COLOB_AX_PORT_2_MASK, B_AX_BSS_COLOB_AX_PORT_3_MASK,
		B_AX_BSS_COLOB_AX_PORT_4_MASK,
	};
	const struct rtwb_vif *vif = &sc->sc_vif;
	uint32_t port_cfg = rtwb_port_reg(sc, R_AX_PORT_CFG_P0);
	uint32_t val;

	rtwb_mac_port_cfg_func_sw(sc);
	/* tx_rpt, rx_rpt */
	rtwb_write32_clr(sc, port_cfg, B_AX_TXBCN_RPT_EN);
	rtwb_write32_clr(sc, port_cfg, B_AX_RXBCN_RPT_EN);
	/* net_type */
	rtwb_write32_mask(sc, port_cfg, B_AX_NET_TYPE_MASK, vif->net_type);
	/* bcn_prct */
	if (vif->net_type != RTW89_NET_TYPE_NO_LINK)
		rtwb_write32_set(sc, port_cfg,
		    B_AX_TBTT_PROHIB_EN | B_AX_BRK_SETUP);
	else
		rtwb_write32_clr(sc, port_cfg,
		    B_AX_TBTT_PROHIB_EN | B_AX_BRK_SETUP);
	/* rx_sw, rx_sync_by_nettype: infra and ad-hoc only */
	if (vif->net_type == RTW89_NET_TYPE_INFRA ||
	    vif->net_type == RTW89_NET_TYPE_AD_HOC) {
		rtwb_write32_set(sc, port_cfg, B_AX_RX_BSSID_FIT_EN);
		rtwb_write32_set(sc, port_cfg, B_AX_TSF_UDT_EN);
	} else {
		rtwb_write32_clr(sc, port_cfg, B_AX_RX_BSSID_FIT_EN);
		rtwb_write32_clr(sc, port_cfg, B_AX_TSF_UDT_EN);
	}
	/* tx_sw_by_nettype: AP and ad-hoc only */
	if (vif->net_type == RTW89_NET_TYPE_AP_MODE ||
	    vif->net_type == RTW89_NET_TYPE_AD_HOC)
		rtwb_write32_set(sc, port_cfg, B_AX_BCNTX_EN);
	else
		rtwb_write32_clr(sc, port_cfg, B_AX_BCNTX_EN);
	/* bcn_intv */
	rtwb_write32_mask(sc, rtwb_port_reg(sc, R_AX_BCN_SPACE_CFG_P0),
	    B_AX_BCN_SPACE_MASK, vif->beacon_int ? vif->beacon_int :
	    BCN_INTERVAL);
	/* hiq_win */
	rtwb_write8(sc, hiq_win[vif->port],
	    vif->net_type == RTW89_NET_TYPE_AP_MODE ? 16 : 0);
	/* hiq_dtim */
	rtwb_write8_set(sc, R_AX_MD_TSFT_STMP_CTL,
	    B_AX_UPD_HGQMD | B_AX_UPD_TIMIE);
	rtwb_write16_mask(sc, rtwb_port_reg(sc, R_AX_DTIM_CTRL_P0),
	    B_AX_DTIM_NUM_MASK, vif->dtim_period);
	/* hiq_drop */
	val = rtwb_read32(sc, R_AX_MBSSID_DROP_0);
	val &= ~FIELD_PREP(B_AX_PORT_DROP_4_0_MASK, BIT(vif->port));
	if (vif->port == 0)
		val &= ~BIT(0);
	rtwb_write32(sc, R_AX_MBSSID_DROP_0, val);
	/* bcn_setup_time, bcn_hold_time, bcn_mask_area */
	rtwb_write32_mask(sc, rtwb_port_reg(sc, R_AX_TBTT_PROHIB_P0),
	    B_AX_TBTT_SETUP_MASK, BCN_SETUP_DEF);
	rtwb_write32_mask(sc, rtwb_port_reg(sc, R_AX_TBTT_PROHIB_P0),
	    B_AX_TBTT_HOLD_MASK, BCN_HOLD_DEF);
	rtwb_write32_mask(sc, rtwb_port_reg(sc, R_AX_BCN_AREA_P0),
	    B_AX_BCN_MSK_AREA_MASK, BCN_MASK_DEF);
	/* tbtt_early, tbtt_agg */
	rtwb_write16_mask(sc, rtwb_port_reg(sc, R_AX_TBTTERLYINT_CFG_P0),
	    B_AX_TBTTERLY_MASK, TBTT_ERLY_DEF);
	rtwb_write16_mask(sc, rtwb_port_reg(sc, R_AX_TBTT_AGG_P0),
	    B_AX_TBTT_AGG_NUM_MASK, TBTT_AGG_DEF);
	/* bss_color */
	rtwb_write32_mask(sc, vif->port >= 4 ? R_AX_PTCL_BSS_COLOR_0 + 4 :
	    R_AX_PTCL_BSS_COLOR_0, bss_color_masks[vif->port], vif->bss_color);
	/* mbssid */
	if (vif->net_type != RTW89_NET_TYPE_AP_MODE && vif->port == 0)
		rtwb_write32_clr(sc, R_AX_MBSSID_CTRL, B_AX_P0MB_ALL_MASK);
	/* func_en */
	rtwb_write32_set(sc, port_cfg, B_AX_PORT_FUNC_EN);
	/* rtw89_mac_port_tsf_resync_all only acts on AP vifs. */
	delay(BCN_ERLY_SET_DLY);
	/* bcn_early */
	rtwb_write32_mask(sc, rtwb_port_reg(sc, R_AX_BCNERLYINT_CFG_P0),
	    B_AX_BCNERLY_MASK, BCN_ERLY_DEF);
	/* bcn_psr_rpt: not a nontransmitted BSSID */
	rtwb_write32_mask(sc, R_AX_BCN_PSR_RPT_P0 + vif->port * 4,
	    B_AX_BCAID_P0_MASK, 0);
}

/* rtw89_mac_dmac_tbl_init */
static void
rtwb_mac_dmac_tbl_init(struct rtwb_softc *sc, uint8_t macid)
{
	int i;

	if (sc->sc_fw_sec.secure_boot)
		return;

	for (i = 0; i < 4; i++) {
		rtwb_write32(sc, R_AX_FILTER_MODEL_ADDR,
		    DMAC_TBL_BASE_ADDR + (macid << 4) + (i << 2));
		rtwb_write32(sc, R_AX_INDIR_ACCESS_ENTRY, 0);
	}
}

/* rtw89_mac_cmac_tbl_init */
static void
rtwb_mac_cmac_tbl_init(struct rtwb_softc *sc, uint8_t macid)
{
	if (sc->sc_fw_sec.secure_boot)
		return;

	rtwb_write32(sc, R_AX_FILTER_MODEL_ADDR,
	    CMAC_TBL_BASE_ADDR + macid * CCTL_INFO_SIZE);
	rtwb_write32(sc, R_AX_INDIR_ACCESS_ENTRY, 0x4);
	rtwb_write32(sc, R_AX_INDIR_ACCESS_ENTRY + 4, 0x400A0004);
	rtwb_write32(sc, R_AX_INDIR_ACCESS_ENTRY + 8, 0);
	rtwb_write32(sc, R_AX_INDIR_ACCESS_ENTRY + 12, 0);
	rtwb_write32(sc, R_AX_INDIR_ACCESS_ENTRY + 16, 0);
	rtwb_write32(sc, R_AX_INDIR_ACCESS_ENTRY + 20, 0xE43000B);
	rtwb_write32(sc, R_AX_INDIR_ACCESS_ENTRY + 24, 0);
	rtwb_write32(sc, R_AX_INDIR_ACCESS_ENTRY + 28, 0xB8109);
}

/* rtw89_mac_set_macid_pause */
static int
rtwb_mac_set_macid_pause(struct rtwb_softc *sc, uint8_t macid, int pause)
{
	int error;

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		return error;
	rtwb_fw_h2c_macid_pause(sc, FIELD_GET(GENMASK(4, 0), macid),
	    macid >> 5, pause);
	return 0;
}

/*
 * rtw89_cam_init: a BSSID CAM entry and an address CAM entry for the vif.
 * rtw89 takes the first free entry of each; with one vif that is entry 0.
 */
static void
rtwb_cam_init(struct rtwb_softc *sc)
{
	struct rtwb_vif *vif = &sc->sc_vif;
	struct rtwb_bssid_cam_entry *bssid_cam = &vif->bssid_cam;
	struct rtwb_addr_cam_entry *addr_cam = &vif->addr_cam;

	/* rtw89_cam_init_bssid_cam */
	bssid_cam->bssid_cam_idx = 0;
	bssid_cam->phy_idx = vif->phy_idx;
	bssid_cam->len = BSSID_CAM_ENT_SIZE;
	bssid_cam->offset = 0;
	bssid_cam->valid = 1;
	IEEE80211_ADDR_COPY(bssid_cam->bssid, vif->bssid);

	/* rtw89_cam_init_addr_cam, without keys */
	addr_cam->addr_cam_idx = 0;
	addr_cam->len = ADDR_CAM_ENT_SIZE;
	addr_cam->offset = 0;
	addr_cam->valid = 1;
	addr_cam->sec_ent_mode = RTW89_ADDR_CAM_SEC_NORMAL;
	addr_cam->bssid_cam_idx = bssid_cam->bssid_cam_idx;
}

/*
 * The vif of rtw89_ops_add_interface: MAC ID and port allocation
 * (rtw89_acquire_mac_id, the first free of each), rtw89_vif_type_mapping
 * for an unassociated station or a monitor, and rtw89_mac_vif_init. The
 * address is the interface's; the BSSID stays zero without a BSS.
 */
int
rtwb_mac_add_vif(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct rtwb_vif *vif = &sc->sc_vif;
	int error;

	memset(vif, 0, sizeof(*vif));
	vif->mac_id = 0;
	vif->port = 0;
	vif->mac_idx = RTW89_MAC_0;
	vif->phy_idx = RTW89_PHY_0;
	if (ic->ic_opmode == IEEE80211_M_MONITOR) {
		vif->wifi_role = RTW89_WIFI_ROLE_MONITOR;
	} else {
		vif->wifi_role = RTW89_WIFI_ROLE_STATION;
		vif->net_type = RTW89_NET_TYPE_NO_LINK;
		vif->self_role = RTW89_SELF_ROLE_CLIENT;
	}
	IEEE80211_ADDR_COPY(vif->mac_addr, ic->ic_myaddr);

	/* rtw89_mac_vif_init */
	rtwb_mac_port_update(sc);
	rtwb_mac_dmac_tbl_init(sc, vif->mac_id);
	rtwb_mac_cmac_tbl_init(sc, vif->mac_id);
	if ((error = rtwb_mac_set_macid_pause(sc, vif->mac_id, 0)) != 0)
		return error;
	if ((error = rtwb_fw_h2c_role_maintain(sc, RTW89_ROLE_CREATE)) != 0)
		return error;
	if ((error = rtwb_fw_h2c_join_info(sc, 1)) != 0)
		return error;
	rtwb_cam_init(sc);
	if ((error = rtwb_fw_h2c_cam(sc)) != 0)
		return error;
	/* rtw89_chip_h2c_default_dmac_tbl is NULL for the 8852B. */
	return rtwb_fw_h2c_default_cmac_tbl(sc);
}

/* rtw89_mac_vif_deinit, with rtw89_cam_deinit */
int
rtwb_mac_remove_vif(struct rtwb_softc *sc)
{
	struct rtwb_vif *vif = &sc->sc_vif;
	int error;

	if ((error = rtwb_fw_h2c_role_maintain(sc, RTW89_ROLE_REMOVE)) != 0)
		return error;
	vif->addr_cam.valid = 0;
	vif->bssid_cam.valid = 0;
	return rtwb_fw_h2c_cam(sc);
}

/*
 * rtw89_vif_type_mapping for the station vif: an HE BSS sends trigger
 * frames (rtwb_sta_set_caps has the AP's HE).
 */
void
rtwb_mac_vif_type_mapping(struct rtwb_softc *sc, int assoc)
{
	struct rtwb_vif *vif = &sc->sc_vif;

	vif->wifi_role = RTW89_WIFI_ROLE_STATION;
	vif->net_type = assoc ? RTW89_NET_TYPE_INFRA : RTW89_NET_TYPE_NO_LINK;
	vif->trigger = assoc && sc->sc_sta.he;
	vif->self_role = RTW89_SELF_ROLE_CLIENT;
	vif->addr_cam.sec_ent_mode = RTW89_ADDR_CAM_SEC_NORMAL;
}

/* Beamformee support (rtw89 mac.c, AX). */

/* rtw89_mac_bfee_standby_timer */
static void
rtwb_mac_bfee_standby_timer(struct rtwb_softc *sc, int keep)
{
	sc->sc_bfee_timer_keep = keep;
	rtwb_write32_mask(sc, R_AX_BFMEE_RESP_OPTION,
	    B_AX_BFMEE_BFRP_RX_STANDBY_TIMER_MASK,
	    keep ? BFRP_RX_STANDBY_TIMER_KEEP : BFRP_RX_STANDBY_TIMER_RELEASE);
}

/* rtw89_mac_bfee_ctrl */
static void
rtwb_mac_bfee_ctrl(struct rtwb_softc *sc, int en)
{
	const uint32_t mask = B_AX_BFMEE_HT_NDPA_EN | B_AX_BFMEE_VHT_NDPA_EN |
	    B_AX_BFMEE_HE_NDPA_EN;

	sc->sc_bfee_en = en;
	if (en)
		rtwb_write32_set(sc, R_AX_BFMEE_RESP_OPTION, mask);
	else
		rtwb_write32_clr(sc, R_AX_BFMEE_RESP_OPTION, mask);
}

/* rtw89_mac_init_bfee_ax */
static int
rtwb_mac_init_bfee(struct rtwb_softc *sc)
{
	int error;

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		return error;

	/* STA mode set tx gid to 0 (default) */
	rtwb_write32_set(sc, R_AX_BFMER_CTRL_0, B_AX_BFMER_NDP_BFEN);
	rtwb_write32(sc, R_AX_TRXPTCL_RESP_CSI_RRSC, CSI_RRSC_BMAP);
	rtwb_write32(sc, R_AX_BFMEE_RESP_OPTION,
	    FIELD_PREP(B_AX_BFMEE_NDP_RX_STANDBY_TIMER_MASK,
	    NDP_RX_STANDBY_TIMER));
	rtwb_mac_bfee_standby_timer(sc, 1);
	rtwb_mac_bfee_ctrl(sc, 1);
	rtwb_write32_set(sc, R_AX_TRXPTCL_RESP_CSI_CTRL_0,
	    B_AX_BFMEE_BFPARAM_SEL | B_AX_BFMEE_USE_NSTS |
	    B_AX_BFMEE_CSI_GID_SEL | B_AX_BFMEE_CSI_FORCE_RETE_EN);
	rtwb_write32(sc, R_AX_TRXPTCL_RESP_CSI_RATE,
	    FIELD_PREP(B_AX_BFMEE_HT_CSI_RATE_MASK, CSI_INIT_RATE_HT) |
	    FIELD_PREP(B_AX_BFMEE_VHT_CSI_RATE_MASK, CSI_INIT_RATE_VHT) |
	    FIELD_PREP(B_AX_BFMEE_HE_CSI_RATE_MASK, CSI_INIT_RATE_HE));
	rtwb_write32_set(sc, R_AX_CSIRPT_OPTION,
	    B_AX_CSIPRT_VHTSU_AID_EN | B_AX_CSIPRT_HESU_AID_EN);
	return 0;
}

/* rtw89_mac_set_csi_para_reg_ax */
static int
rtwb_mac_set_csi_para_reg(struct rtwb_softc *sc)
{
	const struct rtwb_sta *sta = &sc->sc_sta;
	uint8_t nc = 1, nr = 3, ng = 0, cb = 1, cs = 1, ldpc_en = 1;
	uint8_t stbc_en = 1, sound_dim = 3, t;
	uint16_t val;
	int error;

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		return error;

	if (sta->he && ((sta->he_phy_cap[3] & RTWB_HE_PHY3_SU_BEAMFORMER) ||
	    (sta->he_phy_cap[4] & RTWB_HE_PHY4_MU_BEAMFORMER))) {
		ldpc_en &= !!(sta->he_phy_cap[1] &
		    RTWB_HE_PHY1_LDPC_CODING_IN_PAYLOAD);
		stbc_en &= !!(sta->he_phy_cap[2] &
		    RTWB_HE_PHY2_STBC_RX_UNDER_80MHZ);
		t = sta->he_phy_cap[5] &
		    RTWB_HE_PHY5_BFEE_NUM_SND_DIM_UNDER_80MHZ;
		sound_dim = MIN(sound_dim, t);
	}
	if (sta->vht_cap & (IEEE80211_VHTCAP_MU_BEAMFORMER |
	    IEEE80211_VHTCAP_SU_BEAMFORMER)) {
		ldpc_en &= !!(sta->vht_cap & IEEE80211_VHTCAP_RX_LDPC);
		stbc_en &= !!(sta->vht_cap & IEEE80211_VHTCAP_RX_STBC_SS_MASK);
		/* IEEE80211_VHT_CAP_SOUNDING_DIMENSIONS_MASK */
		t = (sta->vht_cap & IEEE80211_VHTCAP_NUM_STS_MASK) >>
		    IEEE80211_VHTCAP_NUM_STS_SHIFT;
		sound_dim = MIN(sound_dim, t);
	}
	nc = MIN(nc, sound_dim);
	nr = MIN(nr, sound_dim);

	rtwb_write32_set(sc, R_AX_TRXPTCL_RESP_CSI_CTRL_0,
	    B_AX_BFMEE_BFPARAM_SEL);

	val = FIELD_PREP(B_AX_BFMEE_CSIINFO0_NC_MASK, nc) |
	    FIELD_PREP(B_AX_BFMEE_CSIINFO0_NR_MASK, nr) |
	    FIELD_PREP(B_AX_BFMEE_CSIINFO0_NG_MASK, ng) |
	    FIELD_PREP(B_AX_BFMEE_CSIINFO0_CB_MASK, cb) |
	    FIELD_PREP(B_AX_BFMEE_CSIINFO0_CS_MASK, cs) |
	    FIELD_PREP(B_AX_BFMEE_CSIINFO0_LDPC_EN, ldpc_en) |
	    FIELD_PREP(B_AX_BFMEE_CSIINFO0_STBC_EN, stbc_en);
	rtwb_write16(sc, sc->sc_vif.port == 0 ? R_AX_TRXPTCL_RESP_CSI_CTRL_0 :
	    R_AX_TRXPTCL_RESP_CSI_CTRL_1, val);
	return 0;
}

/* rtw89_mac_csi_rrsc_ax */
static int
rtwb_mac_csi_rrsc(struct rtwb_softc *sc)
{
	const struct rtwb_sta *sta = &sc->sc_sta;
	uint32_t rrsc = BIT(RTW89_MAC_BF_RRSC_6M) | BIT(RTW89_MAC_BF_RRSC_24M);
	int error;

	if ((error = rtwb_mac_check_cmac_en(sc)) != 0)
		return error;

	if (sta->he)
		rrsc |= BIT(RTW89_MAC_BF_RRSC_HE_MSC0) |
		    BIT(RTW89_MAC_BF_RRSC_HE_MSC3) |
		    BIT(RTW89_MAC_BF_RRSC_HE_MSC5);
	if (sta->vht)
		rrsc |= BIT(RTW89_MAC_BF_RRSC_VHT_MSC0) |
		    BIT(RTW89_MAC_BF_RRSC_VHT_MSC3) |
		    BIT(RTW89_MAC_BF_RRSC_VHT_MSC5);
	if (sta->ht)
		rrsc |= BIT(RTW89_MAC_BF_RRSC_HT_MSC0) |
		    BIT(RTW89_MAC_BF_RRSC_HT_MSC3) |
		    BIT(RTW89_MAC_BF_RRSC_HT_MSC5);

	rtwb_write32_set(sc, R_AX_TRXPTCL_RESP_CSI_CTRL_0,
	    B_AX_BFMEE_BFPARAM_SEL);
	rtwb_write32_clr(sc, R_AX_TRXPTCL_RESP_CSI_CTRL_0,
	    B_AX_BFMEE_CSI_FORCE_RETE_EN);
	rtwb_write32(sc, R_AX_TRXPTCL_RESP_CSI_RRSC, rrsc);
	return 0;
}

/* rtw89_mac_bf_assoc_ax */
void
rtwb_mac_bf_assoc(struct rtwb_softc *sc)
{
	if (!rtwb_sta_has_beamformer_cap(&sc->sc_sta))
		return;
	rtwb_mac_init_bfee(sc);
	rtwb_mac_set_csi_para_reg(sc);
	rtwb_mac_csi_rrsc(sc);
}

/* rtw89_mac_bf_disassoc */
void
rtwb_mac_bf_disassoc(struct rtwb_softc *sc)
{
	rtwb_mac_bfee_ctrl(sc, 0);
}

/*
 * rtw89_mac_bf_monitor_calc: monitor beamforming while a beamformer
 * (the AP) is associated; `disconnect' leaves the AP out.
 */
void
rtwb_mac_bf_monitor_calc(struct rtwb_softc *sc, int disconnect)
{
	/* ieee80211_iterate_stations_atomic: the AP, from sta_add on */
	sc->sc_bfee_mon = !disconnect && sc->sc_sta.added &&
	    rtwb_sta_has_beamformer_cap(&sc->sc_sta);
}

/*
 * rtw89_mac_bf_monitor_track (_rtw89_mac_bf_monitor_track): answer
 * sounding unless TX dominates, and keep the BFRP standby timer while
 * traffic is above LOW.
 */
void
rtwb_mac_bf_monitor_track(struct rtwb_softc *sc)
{
	const struct rtwb_traffic_stats *stats = &sc->sc_tfc;
	int en = stats->tx_tfc_lv <= stats->rx_tfc_lv;
	int keep_timer = 1;

	if (!sc->sc_bfee_mon)
		return;

	if (stats->tx_tfc_lv <= RTW89_TFC_LOW &&
	    stats->rx_tfc_lv <= RTW89_TFC_LOW)
		keep_timer = 0;

	if (keep_timer != sc->sc_bfee_timer_keep)
		rtwb_mac_bfee_standby_timer(sc, keep_timer);

	if (en == sc->sc_bfee_en)
		return;

	rtwb_mac_bfee_ctrl(sc, en);
}

/*
 * rtw89_mac_set_rx_fltr (MAC 0): B_AX_RX_FLTR_CFG_MASK is all but the
 * register's maximum MPDU length, which is kept.
 */
void
rtwb_mac_set_rx_fltr(struct rtwb_softc *sc, uint32_t rx_fltr)
{
	uint32_t val;

	val = rtwb_read32(sc, R_AX_RX_FLTR_OPT);
	val = (val & B_AX_RX_MPDU_MAX_LEN_MASK) |
	    (rx_fltr & ~B_AX_RX_MPDU_MAX_LEN_MASK);
	rtwb_write32(sc, R_AX_RX_FLTR_OPT, val);
}

/*
 * rtw89_ops_configure_filter (MAC 0, no DBCC) for rtwb's two cases.
 * In monitor mode net80211 wants every frame: mac80211 would ask for
 * FIF_OTHER_BSS and FIF_BCN_PRBRESP_PROMISC (but not FIF_FCSFAIL,
 * FIF_ALLMULTI or FIF_PROBE_REQ) with IEEE80211_CONF_MONITOR set.
 * rtw89_mac_set_rx_fltr keeps the register's maximum MPDU length.
 */
void
rtwb_mac_configure_filter(struct rtwb_softc *sc)
{
	if (sc->sc_conf_monitor) {
		/* FIF_OTHER_BSS, FIF_BCN_PRBRESP_PROMISC */
		sc->sc_rx_fltr &= ~(B_AX_A_A1_MATCH | B_AX_A_BCN_CHK_EN |
		    B_AX_A_BC);
		sc->sc_rx_fltr |= B_AX_SNIFFER_MODE;
	} else {
		sc->sc_rx_fltr |= B_AX_A_A1_MATCH | B_AX_A_BCN_CHK_EN |
		    B_AX_A_BC;
		sc->sc_rx_fltr &= ~B_AX_SNIFFER_MODE;
	}

	rtwb_mac_set_rx_fltr(sc, sc->sc_rx_fltr);
}
