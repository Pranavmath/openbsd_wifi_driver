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

#include <machine/bus.h>

#include <net/if.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>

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

	error = rtwb_pwr_off_func(sc);
	if (error)
		return error;

	sc->sc_flags &= ~RTWB_F_POWERON;
	rtwb_mac_update_scoreboard(sc, MAC_AX_NOTIFY_PWR_MAJOR);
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
	const struct rtwb_dle_size	*wde_size, *ple_size;
	const struct rtwb_wde_quota	*wde_min, *wde_max;
	const struct rtwb_ple_quota	*ple_min, *ple_max;
};

#define RTWB_WDE_PG_64		64
#define RTWB_PLE_PG_128		128
#define RTWB_FIFO_SIZE		196608		/* rtw8852b fifo_size */

/* rtw89_mac_size: wde_size9, ple_size8, wde_qt4, ple_qt13 */
static const struct rtwb_dle_size rtwb_wde_size9 = { RTWB_WDE_PG_64, 0, 1024 };
static const struct rtwb_dle_size rtwb_ple_size8 = { RTWB_PLE_PG_128, 64, 960 };
static const struct rtwb_wde_quota rtwb_wde_qt4 = { 0, 0, 0, 0 };
static const struct rtwb_ple_quota rtwb_ple_qt13 =
    { 0, 0, 16, 48, 0, 0, 0, 0, 0, 0, 0 };

/* rtw8852b_dle_mem_pcie[RTW89_QTA_DLFW]: firmware download layout. */
static const struct rtwb_dle_mem rtwb_dle_mem_dlfw = {
	&rtwb_wde_size9, &rtwb_ple_size8,
	&rtwb_wde_qt4, &rtwb_wde_qt4, &rtwb_ple_qt13, &rtwb_ple_qt13,
};

/*
 * WCPU quota taken from the mode used after download (SCC, wde_qt7), as
 * rtw89_mac_dle_init() does for RTW89_QTA_DLFW.
 */
#define RTWB_DLFW_EXT_WDE_MIN_QT_WCPU	48

static uint32_t
rtwb_dle_used_size(const struct rtwb_dle_mem *cfg)
{
	return cfg->wde_size->pge_size *
	    (cfg->wde_size->lnk_pge_num + cfg->wde_size->unlnk_pge_num) +
	    cfg->ple_size->pge_size *
	    (cfg->ple_size->lnk_pge_num + cfg->ple_size->unlnk_pge_num);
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

/* rtw89_mac_dle_init */
static int
rtwb_mac_dle_init(struct rtwb_softc *sc, const struct rtwb_dle_mem *cfg,
    uint16_t wde_min_qt_wcpu)
{
	int error;

	if ((error = rtwb_mac_check_dmac_en(sc)) != 0)
		return error;
	if (rtwb_dle_used_size(cfg) != RTWB_FIFO_SIZE)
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

/* rtw89_mac_size.hfc_preccfg_pcie: H2C pre-cost and full condition. */
#define RTWB_HFC_H2C_PREC		40
#define RTWB_HFC_H2C_FULL_COND		0

/*
 * rtw89_mac_hfc_init(rtwdev, reset = true, en = false, h2c_en = true):
 * only the firmware command channel is flow controlled during download.
 */
static int
rtwb_mac_hfc_init_h2c(struct rtwb_softc *sc)
{
	int error;

	if ((error = rtwb_mac_check_dmac_en(sc)) != 0)
		return error;

	rtwb_hfc_func_en(sc, 0, 0);
	/* hfc_h2c_cfg_ax */
	rtwb_write32(sc, R_AX_CH_PAGE_CTRL,
	    FIELD_PREP(B_AX_PREC_PAGE_CH12_MASK, RTWB_HFC_H2C_PREC));
	rtwb_write32_mask(sc, R_AX_HCI_FC_CTRL,
	    B_AX_HCI_FC_CH12_FULL_COND_MASK, RTWB_HFC_H2C_FULL_COND);
	rtwb_hfc_func_en(sc, 0, 1);
	return 0;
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

	error = rtwb_mac_dle_init(sc, &rtwb_dle_mem_dlfw,
	    RTWB_DLFW_EXT_WDE_MIN_QT_WCPU);
	if (error) {
		printf("%s: DLE pre-init failed (%d): WDE 0x%08x PLE 0x%08x\n",
		    DEVNAME(sc), error, rtwb_read32(sc, R_AX_WDE_INI_STATUS),
		    rtwb_read32(sc, R_AX_PLE_INI_STATUS));
		return error;
	}
	error = rtwb_mac_hfc_init_h2c(sc);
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
