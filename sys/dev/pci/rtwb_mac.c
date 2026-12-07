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
