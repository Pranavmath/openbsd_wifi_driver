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
 * Baseband dynamic mechanisms and their init (rtw89 phy.c
 * rtw89_phy_dm_init, rtw8852b_common.c).
 *
 * Only the 8852B paths are here: an AX chip with two RF paths, no DBCC
 * (so only PHY_0), no noise monitor (support_noise), no antenna
 * diversity (rf_path_num != 1), no IGI control (support_igi is 8852A
 * only), no BB wrapper or channel info blocks (AX phy_def hooks NULL).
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

/* DECLARE_EWMA(thermal, 4, 4) */
#define EWMA_THERMAL_PRECISION	4
#define EWMA_THERMAL_WEIGHT_RCP	2	/* ilog2(4) */

static void
rtwb_ewma_thermal_add(unsigned long *internal, unsigned long val)
{
	unsigned long v = *internal;

	*internal = v ? (((v << EWMA_THERMAL_WEIGHT_RCP) - v) +
	    (val << EWMA_THERMAL_PRECISION)) >> EWMA_THERMAL_WEIGHT_RCP :
	    (val << EWMA_THERMAL_PRECISION);
}

/* rtw8852bx_get_thermal (__rtw8852bx_get_thermal) */
static uint8_t
rtwb_dm_get_thermal(struct rtwb_softc *sc, int rf_path)
{
	if (sc->sc_rfk.is_tssi_mode[rf_path]) {
		uint32_t addr = 0x1c10 + (rf_path << 13);

		return rtwb_phy_read32_mask(sc, addr, 0x3F000000);
	}

	rtwb_phy_write_rf_v1(sc, rf_path, RR_TM, RR_TM_TRI, 0x1);
	rtwb_phy_write_rf_v1(sc, rf_path, RR_TM, RR_TM_TRI, 0x0);
	rtwb_phy_write_rf_v1(sc, rf_path, RR_TM, RR_TM_TRI, 0x1);

	delay(200);

	return rtwb_phy_read_rf_v1(sc, rf_path, RR_TM, RR_TM_VAL);
}

/* rtw89_phy_stat_thermal_update */
static void
rtwb_dm_stat_thermal_update(struct rtwb_softc *sc)
{
	struct rtwb_phy_stat *phystat = &sc->sc_phystat;
	uint8_t th, th_max = 0;
	int i;

	for (i = 0; i < RTWB_RF_PATH_NUM; i++) {
		th = rtwb_dm_get_thermal(sc, i);
		if (th)
			rtwb_ewma_thermal_add(&phystat->avg_thermal[i], th);

		th_max = MAX(th_max, th);
	}

	phystat->last_thermal_max = th_max;
}

/*
 * rtw89_phy_stat_init. The RX packet statistics, beacon RSSI and path
 * difference averages it also resets belong to the RX path and are not
 * kept yet; thermal protection (hal.thermal_prot_lv) is not ported.
 */
static void
rtwb_dm_stat_init(struct rtwb_softc *sc)
{
	struct rtwb_phy_stat *phystat = &sc->sc_phystat;
	int i;

	for (i = 0; i < RTWB_RF_PATH_NUM; i++)
		phystat->avg_thermal[i] = 0;	/* ewma_thermal_init */

	rtwb_dm_stat_thermal_update(sc);
}

/*
 * rtw89_phy_stat_rssi_update: the weakest station's RSSI for DIG, and a
 * coex update when the AP's RSSI has moved by more than 3 dB.
 */
static void
rtwb_dm_stat_rssi_update(struct rtwb_softc *sc)
{
	struct rtwb_phy_ch_info *ch_info = &sc->sc_ch_info;
	struct rtwb_sta *sta = &sc->sc_sta;
	unsigned long rssi_curr;
	int rssi_changed = 0;

	ch_info->rssi_min = UINT8_MAX;

	/* ieee80211_iterate_stations_atomic: the AP, from sta_add on */
	if (sta->added) {
		rssi_curr = sta->avg_rssi >> 10;	/* ewma_rssi_read */
		if (rssi_curr < ch_info->rssi_min) {
			ch_info->rssi_min = rssi_curr;
			ch_info->rssi_min_macid = sta->mac_id;
		}

		if (sta->prev_rssi == 0) {
			sta->prev_rssi = rssi_curr;
		} else if (abs((int)sta->prev_rssi - (int)rssi_curr) >
		    (3 << RSSI_FACTOR)) {
			sta->prev_rssi = rssi_curr;
			rssi_changed = 1;
		}
	}

	if (rssi_changed)
		rtwb_coex_ntfy_wl_sta(sc);
}

/*
 * rtw89_phy_stat_track. Thermal protection needs a platform quirk the
 * 8852BE does not have (hal.thermal_prot_th and thermal_prot_vmax stay
 * 0), the BB statistics are enabled through debugfs only, and
 * path_diff_update is NULL for this chip. The RX packet statistics are
 * not kept (see rtwb_dm_stat_init).
 */
void
rtwb_dm_stat_track(struct rtwb_softc *sc)
{
	rtwb_dm_stat_thermal_update(sc);
	rtwb_dm_stat_rssi_update(sc);
}

/* rtw8852bx_bb_macid_ctrl_init (PHY_0) */
static void
rtwb_dm_bb_macid_ctrl_init(struct rtwb_softc *sc)
{
	uint32_t addr;

	for (addr = R_AX_PWR_MACID_LMT_TABLE0;
	    addr <= R_AX_PWR_MACID_LMT_TABLE127; addr += 4)
		rtwb_mac_txpwr_write32(sc, addr, 0);
}

/* rtw8852bx_bb_sethw (__rtw8852bx_bb_sethw) */
static void
rtwb_dm_bb_sethw(struct rtwb_softc *sc)
{
	struct rtwb_phy_efuse_gain *gain = &sc->sc_efuse_gain;

	rtwb_phy_write32_clr(sc, R_P0_EN_SOUND_WO_NDP, B_P0_EN_SOUND_WO_NDP);
	rtwb_phy_write32_clr(sc, R_P1_EN_SOUND_WO_NDP, B_P1_EN_SOUND_WO_NDP);

	rtwb_dm_bb_macid_ctrl_init(sc);

	/* read these registers after loading BB parameters */
	gain->offset_base =
	    rtwb_phy_read32_mask(sc, R_P0_RPL1, B_P0_RPL1_BIAS_MASK);
	gain->rssi_base =
	    rtwb_phy_read32_mask(sc, R_P1_RPL1, B_P0_RPL1_BIAS_MASK);
}

/* rtw89_phy_ccx_top_setting_init (rtw89_ccx_regs_ax) */
static void
rtwb_dm_ccx_top_setting_init(struct rtwb_softc *sc)
{
	struct rtwb_env_monitor_info *env = &sc->sc_env_monitor;

	env->ccx_manual_ctrl = 0;
	env->ccx_ongoing = 0;
	env->ccx_rac_lv = RTW89_RAC_RELEASE;
	env->ccx_period = 0;
	env->ccx_unit_idx = RTW89_CCX_32_US;

	rtwb_phy_write32_mask(sc, R_CCX, B_CCX_EN_MSK, 1);
	rtwb_phy_write32_mask(sc, R_CCX, B_CCX_TRIG_OPT_MSK, 1);
	rtwb_phy_write32_mask(sc, R_CCX, B_MEASUREMENT_TRIG_MSK, 1);
	rtwb_phy_write32_mask(sc, R_CCX, B_CCX_EDCCA_OPT_MSK,
	    RTW89_CCX_EDCCA_BW20_0);
}

/* rtw89_phy_ccx_us_to_idx: ilog2(CCX_US_BASE_RATIO) is 2. */
static uint16_t
rtwb_dm_ccx_us_to_idx(struct rtwb_softc *sc, uint32_t time_us)
{
	return time_us >> (2 + sc->sc_env_monitor.ccx_unit_idx);
}

/*
 * rtw89_phy_ifs_clm_th_update_check. Only the fixed-threshold
 * applications exist here; RTW89_IFS_CLM_DBG_MANUAL is a debugfs knob.
 */
static int
rtwb_dm_ifs_clm_th_update_check(struct rtwb_softc *sc, uint8_t ifs_clm_app)
{
	struct rtwb_env_monitor_info *env = &sc->sc_env_monitor;
	uint16_t *ifs_th_l = env->ifs_clm_th_l;
	uint16_t *ifs_th_h = env->ifs_clm_th_h;
	uint32_t ifs_th0_us = 0, ifs_th_times = 0;
	uint32_t ifs_th_h_us[RTW89_IFS_CLM_NUM] = { 0 };
	int i;

	if (env->ifs_clm_app == ifs_clm_app)
		return 0;

	switch (ifs_clm_app) {
	case RTW89_IFS_CLM_INIT:
	case RTW89_IFS_CLM_BACKGROUND:
	case RTW89_IFS_CLM_ACS:
	case RTW89_IFS_CLM_DBG:
	case RTW89_IFS_CLM_DIG:
	case RTW89_IFS_CLM_TDMA_DIG:
		ifs_th0_us = IFS_CLM_TH0_UPPER;
		ifs_th_times = IFS_CLM_TH_MUL;
		break;
	default:
		break;
	}

	/*
	 * Set sampling threshold for 4 different regions, unit in idx_cnt.
	 * low[i] = high[i-1] + 1
	 * high[i] = high[i-1] * ifs_th_times
	 */
	ifs_th_l[IFS_CLM_TH_START_IDX] = 0;
	ifs_th_h_us[IFS_CLM_TH_START_IDX] = ifs_th0_us;
	ifs_th_h[IFS_CLM_TH_START_IDX] = rtwb_dm_ccx_us_to_idx(sc, ifs_th0_us);
	for (i = 1; i < RTW89_IFS_CLM_NUM; i++) {
		ifs_th_l[i] = ifs_th_h[i - 1] + 1;
		ifs_th_h_us[i] = ifs_th_h_us[i - 1] * ifs_th_times;
		ifs_th_h[i] = rtwb_dm_ccx_us_to_idx(sc, ifs_th_h_us[i]);
	}
	return 1;
}

/* rtw89_phy_ifs_clm_set_th_reg */
static void
rtwb_dm_ifs_clm_set_th_reg(struct rtwb_softc *sc)
{
	struct rtwb_env_monitor_info *env = &sc->sc_env_monitor;

	rtwb_phy_write32_mask(sc, R_IFS_T1, B_IFS_T1_TH_LOW_MSK,
	    env->ifs_clm_th_l[0]);
	rtwb_phy_write32_mask(sc, R_IFS_T2, B_IFS_T2_TH_LOW_MSK,
	    env->ifs_clm_th_l[1]);
	rtwb_phy_write32_mask(sc, R_IFS_T3, B_IFS_T3_TH_LOW_MSK,
	    env->ifs_clm_th_l[2]);
	rtwb_phy_write32_mask(sc, R_IFS_T4, B_IFS_T4_TH_LOW_MSK,
	    env->ifs_clm_th_l[3]);

	rtwb_phy_write32_mask(sc, R_IFS_T1, B_IFS_T1_TH_HIGH_MSK,
	    env->ifs_clm_th_h[0]);
	rtwb_phy_write32_mask(sc, R_IFS_T2, B_IFS_T2_TH_HIGH_MSK,
	    env->ifs_clm_th_h[1]);
	rtwb_phy_write32_mask(sc, R_IFS_T3, B_IFS_T3_TH_HIGH_MSK,
	    env->ifs_clm_th_h[2]);
	rtwb_phy_write32_mask(sc, R_IFS_T4, B_IFS_T4_TH_HIGH_MSK,
	    env->ifs_clm_th_h[3]);
}

/* rtw89_phy_ifs_clm_setting_init */
static void
rtwb_dm_ifs_clm_setting_init(struct rtwb_softc *sc)
{
	struct rtwb_env_monitor_info *env = &sc->sc_env_monitor;

	env->ifs_clm_app = RTW89_IFS_CLM_BACKGROUND;
	env->ifs_clm_mntr_time = 0;

	if (rtwb_dm_ifs_clm_th_update_check(sc, RTW89_IFS_CLM_INIT))
		rtwb_dm_ifs_clm_set_th_reg(sc);

	rtwb_phy_write32_mask(sc, R_IFS_COUNTER, B_IFS_COLLECT_EN, 1);
	rtwb_phy_write32_mask(sc, R_IFS_T1, B_IFS_T1_EN_MSK, 1);
	rtwb_phy_write32_mask(sc, R_IFS_T2, B_IFS_T2_EN_MSK, 1);
	rtwb_phy_write32_mask(sc, R_IFS_T3, B_IFS_T3_EN_MSK, 1);
	rtwb_phy_write32_mask(sc, R_IFS_T4, B_IFS_T4_EN_MSK, 1);
}

/* rtw89_phy_env_monitor_init (__rtw89_phy_env_monitor_init) */
void
rtwb_dm_env_monitor_init(struct rtwb_softc *sc)
{
	rtwb_dm_ccx_top_setting_init(sc);
	rtwb_dm_ifs_clm_setting_init(sc);
}

/* rtw89_phy_ccx_get_report */
static uint16_t
rtwb_dm_ccx_get_report(struct rtwb_softc *sc, uint16_t report,
    uint16_t score)
{
	struct rtwb_env_monitor_info *env = &sc->sc_env_monitor;
	uint32_t numer;
	uint16_t ret = 0;

	numer = report * score + (env->ccx_period >> 1);
	if (env->ccx_period)
		ret = numer / env->ccx_period;

	return ret >= score ? score - 1 : ret;
}

/* rtw89_phy_ccx_ms_to_period_unit */
static void
rtwb_dm_ccx_ms_to_period_unit(uint16_t time_ms, uint32_t *period,
    uint32_t *unit_idx)
{
	uint32_t idx;
	uint8_t quotient;

	if (time_ms >= CCX_MAX_PERIOD)
		time_ms = CCX_MAX_PERIOD;

	quotient = CCX_MAX_PERIOD_UNIT * time_ms / CCX_MAX_PERIOD;

	if (quotient < 4)
		idx = RTW89_CCX_4_US;
	else if (quotient < 8)
		idx = RTW89_CCX_8_US;
	else if (quotient < 16)
		idx = RTW89_CCX_16_US;
	else
		idx = RTW89_CCX_32_US;

	*unit_idx = idx;
	*period = (time_ms * MS_TO_4US_RATIO) >> idx;
}

/* rtw89_phy_ccx_racing_release */
static void
rtwb_dm_ccx_racing_release(struct rtwb_softc *sc)
{
	struct rtwb_env_monitor_info *env = &sc->sc_env_monitor;

	env->ccx_ongoing = 0;
	env->ccx_rac_lv = RTW89_RAC_RELEASE;
	env->ifs_clm_app = RTW89_IFS_CLM_BACKGROUND;
}

/* rtw89_phy_ccx_racing_ctrl (only valid levels are passed) */
static int
rtwb_dm_ccx_racing_ctrl(struct rtwb_softc *sc, uint8_t level)
{
	struct rtwb_env_monitor_info *env = &sc->sc_env_monitor;

	if (env->ccx_ongoing) {
		if (level <= env->ccx_rac_lv)
			return EINVAL;
		env->ccx_ongoing = 0;
	}

	env->ccx_rac_lv = level;
	return 0;
}

/*
 * rtw89_phy_ccx_trigger (rtw89_ccx_regs_ax, PHY_0) for IFS-CLM; NHM is
 * never triggered without the noise monitor (support_noise).
 */
static void
rtwb_dm_ccx_trigger(struct rtwb_softc *sc)
{
	rtwb_phy_write32_mask(sc, R_IFS_COUNTER, B_IFS_COUNTER_CLR_MSK, 0);
	rtwb_phy_write32_mask(sc, R_CCX, B_MEASUREMENT_TRIG_MSK, 0);
	rtwb_phy_write32_mask(sc, R_IFS_COUNTER, B_IFS_COUNTER_CLR_MSK, 1);
	rtwb_phy_write32_mask(sc, R_CCX, B_MEASUREMENT_TRIG_MSK, 1);

	sc->sc_env_monitor.ccx_ongoing = 1;
}

/*
 * rtw89_phy_ifs_clm_get_result and rtw89_phy_ifs_clm_get_utility, for
 * the false alarm ratios DIG uses. rtw89 also reads the TX, CCA and
 * interval histogram counters, which only its debug output, ACS and TAS
 * (absent on the 8852B) consume.
 */
static int
rtwb_dm_ifs_clm_get_result(struct rtwb_softc *sc)
{
	struct rtwb_env_monitor_info *env = &sc->sc_env_monitor;

	if (rtwb_phy_read32_mask(sc, R_IFSCNT, B_IFSCNT_DONE_MSK) == 0)
		return 0;

	env->ifs_clm_cckfa = rtwb_phy_read32_mask(sc, R_IFS_CLM_FA,
	    B_IFS_CLM_CCK_FA_MSK);
	env->ifs_clm_ofdmfa = rtwb_phy_read32_mask(sc, R_IFS_CLM_FA,
	    B_IFS_CLM_OFDM_FA_MSK);

	env->ifs_clm_cck_fa_permil = rtwb_dm_ccx_get_report(sc,
	    env->ifs_clm_cckfa, PERMIL);
	env->ifs_clm_ofdm_fa_permil = rtwb_dm_ccx_get_report(sc,
	    env->ifs_clm_ofdmfa, PERMIL);
	return 1;
}

/* rtw89_phy_ifs_clm_set */
static int
rtwb_dm_ifs_clm_set(struct rtwb_softc *sc, uint16_t mntr_time,
    uint8_t rac_lv, uint8_t ifs_clm_app)
{
	struct rtwb_env_monitor_info *env = &sc->sc_env_monitor;
	uint32_t period = 0, unit_idx = 0;

	if (rtwb_dm_ccx_racing_ctrl(sc, rac_lv))
		return EINVAL;

	if (mntr_time != env->ifs_clm_mntr_time) {
		rtwb_dm_ccx_ms_to_period_unit(mntr_time, &period, &unit_idx);
		rtwb_phy_write32_mask(sc, R_IFS_COUNTER, B_IFS_CLM_PERIOD_MSK,
		    period);
		rtwb_phy_write32_mask(sc, R_IFS_COUNTER,
		    B_IFS_CLM_COUNTER_UNIT_MSK, unit_idx);

		env->ifs_clm_mntr_time = mntr_time;
		env->ccx_period = period;
		env->ccx_unit_idx = unit_idx;
	}

	if (rtwb_dm_ifs_clm_th_update_check(sc, ifs_clm_app)) {
		env->ifs_clm_app = ifs_clm_app;
		rtwb_dm_ifs_clm_set_th_reg(sc);
	}

	return 0;
}

/*
 * rtw89_phy_env_monitor_track (PHY_0): collect the last IFS-CLM
 * measurement and start the next, 1.9 s long. rtw89 also reads the
 * EDCCA CLM ratio, for its debug output only.
 */
void
rtwb_dm_env_monitor_track(struct rtwb_softc *sc)
{
	if (sc->sc_env_monitor.ccx_manual_ctrl)
		return;

	rtwb_dm_ifs_clm_get_result(sc);

	rtwb_dm_ccx_racing_release(sc);
	if (rtwb_dm_ifs_clm_set(sc, 1900, RTW89_RAC_LV_1,
	    RTW89_IFS_CLM_BACKGROUND) == 0)
		rtwb_dm_ccx_trigger(sc);
}

/*
 * rtw89_physts_ie_page_valid + rtw89_phy_get_ie_bitmap_addr: AX chips
 * have no EHT page, and the pages after RSVD_9 move down by one.
 */
static int
rtwb_dm_physts_ie_bitmap_addr(int ie_page, uint32_t *addr)
{
	if (ie_page >= RTW89_PHYSTS_BITMAP_NUM || ie_page == RTW89_RSVD_9)
		return 0;
	else if (ie_page > RTW89_RSVD_9 && ie_page < RTW89_EHT_PKT)
		ie_page -= 1;

	if (ie_page == RTW89_EHT_PKT)
		return 0;

	*addr = R_PHY_STS_BITMAP_ADDR_START + (ie_page << 2);
	return 1;
}

/*
 * rtw89_physts_parsing_init (PHY_0). rtw89 runs it at DM init and again
 * when IEEE80211_CONF_MONITOR changes (rtw89_ops_config).
 */
void
rtwb_dm_physts_parsing_init(struct rtwb_softc *sc)
{
	uint32_t monitor_mode_mu_ies = 0, monitor_mode_su_ies = 0;
	uint32_t addr, val;
	int i;

	/* AX chips are physt_gen 0. */
	if (sc->sc_conf_monitor) {
		monitor_mode_mu_ies = BIT(RTW89_PHYSTS_IE09_FTR_0) |
		    BIT(RTW89_PHYSTS_IE10_FTR_PLCP_EXT);
		monitor_mode_su_ies = BIT(RTW89_PHYSTS_IE09_FTR_0);
	}

	/* rtw89_physts_enable_fail_report(false) */
	rtwb_phy_write32_set(sc, R_PLCP_HISTOGRAM, B_STS_DIS_TRIG_BY_FAIL);
	rtwb_phy_write32_set(sc, R_PLCP_HISTOGRAM, B_STS_DIS_TRIG_BY_BRK);

	/* rtw89_physts_enable_hdr_2 does nothing on AX chips. */

	for (i = 0; i < RTW89_PHYSTS_BITMAP_NUM; i++) {
		if (i == RTW89_RSVD_9 || i == RTW89_EHT_PKT)
			continue;
		if (!rtwb_dm_physts_ie_bitmap_addr(i, &addr))
			continue;

		val = rtwb_phy_read32(sc, addr);
		if (i == RTW89_HE_MU || i == RTW89_VHT_MU) {
			val |= BIT(RTW89_PHYSTS_IE13_DL_MU_DEF);
			val |= monitor_mode_mu_ies;
		} else if (i == RTW89_TRIG_BASE_PPDU) {
			val |= BIT(RTW89_PHYSTS_IE13_DL_MU_DEF) |
			    BIT(RTW89_PHYSTS_IE01_CMN_OFDM);
		} else if (i >= RTW89_CCK_PKT) {
			val &= ~(GENMASK(RTW89_PHYSTS_IE07_CMN_EXT_PATH_D,
			    RTW89_PHYSTS_IE04_CMN_EXT_PATH_A));

			if (i == RTW89_CCK_PKT)
				val |= BIT(RTW89_PHYSTS_IE01_CMN_OFDM);
			else if (i >= RTW89_HT_PKT)
				val |= BIT(
				    RTW89_PHYSTS_IE20_DBG_OFDM_FD_USER_SEG_0);
		}

		if (i == RTW89_HE_PKT || i == RTW89_VHT_PKT)
			val |= monitor_mode_su_ies;

		/* rtw89_physts_set_ie_bitmap */
		rtwb_phy_write32_mask(sc, addr, MASKDWORD, val);
	}
}

/* rssi_nolink, igi_max_performance_mode */
#define RTWB_DIG_RSSI_NOLINK	22
#define RTWB_DIG_IGI_MAX_PERF	0x5a

/* rtw89_phy_dig_para_reset */
static void
rtwb_dm_dig_para_reset(struct rtwb_softc *sc)
{
	struct rtwb_dig_info *dig = &sc->sc_dig;

	dig->cur_gaincode.lna_idx = LNA_IDX_MAX;
	dig->cur_gaincode.tia_idx = TIA_IDX_MAX;
	dig->cur_gaincode.rxb_idx = RXB_IDX_MAX;
	dig->force_gaincode.lna_idx = LNA_IDX_MAX;
	dig->force_gaincode.tia_idx = TIA_IDX_MAX;
	dig->force_gaincode.rxb_idx = RXB_IDX_MAX;

	dig->dyn_igi_max = RTWB_DIG_IGI_MAX_PERF;
	dig->dyn_igi_min = 0x20;	/* dynamic_igi_min */
	dig->dyn_pd_th_max = 0;		/* dynamic_pd_threshold_max */
	dig->dyn_pd_max_cnt = 0;
	dig->pd_low_th_ofst = 16;	/* pd_low_th_offset */
	dig->is_linked_pre = 0;
}

/* rtw89_phy_dig_cal_under_region (AX) */
static uint8_t
rtwb_dm_dig_cal_under_region(struct rtwb_softc *sc)
{
	uint8_t under_region = sc->sc_dig.pd_low_th_ofst;

	under_region += PD_TH_SB_FLTR_CMP_VAL;

	switch (sc->sc_chan.band_width) {
	case RTW89_CHANNEL_WIDTH_40:
		under_region += PD_TH_BW40_CMP_VAL;
		break;
	case RTW89_CHANNEL_WIDTH_80:
		under_region += PD_TH_BW80_CMP_VAL;
		break;
	case RTW89_CHANNEL_WIDTH_160:
		under_region += PD_TH_BW160_CMP_VAL;
		break;
	case RTW89_CHANNEL_WIDTH_20:
	default:
		under_region += PD_TH_BW20_CMP_VAL;
		break;
	}

	return under_region;
}

/* __rtw89_phy_dig_dyn_pd_th */
static uint32_t
rtwb_dm_dig_dyn_pd_th_val(struct rtwb_softc *sc, uint8_t rssi, int enable)
{
	struct rtwb_dig_info *dig = &sc->sc_dig;
	uint8_t ofdm_cca_th, under_region;
	uint8_t final_rssi;

	under_region = rtwb_dm_dig_cal_under_region(sc);
	dig->dyn_pd_th_max = dig->igi_rssi;

	final_rssi = MIN(rssi, dig->igi_rssi);
	ofdm_cca_th = MIN(MAX(final_rssi, PD_TH_MIN_RSSI + under_region),
	    PD_TH_MAX_RSSI + under_region);

	if (enable)
		return (ofdm_cca_th - under_region - PD_TH_MIN_RSSI) >> 1;
	return 0;
}

/*
 * rtw89_phy_dig_dyn_pd_th (rtw8852b_dig_regs). DIG can only be fixed
 * through debugfs (hal.disabled_dm_bitmap), so the dynamic value is used.
 */
static void
rtwb_dm_dig_dyn_pd_th(struct rtwb_softc *sc, uint8_t rssi, int enable)
{
	struct rtwb_dig_info *dig = &sc->sc_dig;
	uint8_t final_rssi, under_region;
	int8_t cck_cca_th;
	uint32_t pd_val;

	pd_val = rtwb_dm_dig_dyn_pd_th_val(sc, rssi, enable);
	dig->bak_dig = pd_val;

	rtwb_phy_write32_mask(sc, R_SEG0R_PD_V1, B_SEG0R_PD_LOWER_BOUND_MSK,
	    pd_val);
	rtwb_phy_write32_mask(sc, R_SEG0R_PD_V1,
	    B_SEG0R_PD_SPATIAL_REUSE_EN_MSK_V1, enable);

	/* rtw89_core_setup_phycap: hal.support_cckpd */
	if (sc->sc_cv <= RTWB_CHIP_CAV)
		return;

	final_rssi = MIN(rssi, dig->igi_rssi);
	under_region = rtwb_dm_dig_cal_under_region(sc);
	cck_cca_th = MAX((int8_t)(final_rssi - under_region),
	    CCKPD_TH_MIN_RSSI);
	pd_val = (uint32_t)(cck_cca_th - IGI_RSSI_MAX);

	rtwb_phy_write32_mask(sc, R_BMODE_PDTH_EN_V1,
	    B_BMODE_PDTH_LIMIT_EN_MSK_V1, enable);
	rtwb_phy_write32_mask(sc, R_BMODE_PDTH_V1,
	    B_BMODE_PDTH_LOWER_BOUND_MSK_V1, pd_val);
}

/* rtw89_phy_dig_sdagc_follow_pagc_config (rtw8852b_dig_regs) */
static void
rtwb_dm_dig_sdagc_follow_pagc_config(struct rtwb_softc *sc, int enable)
{
	rtwb_phy_write32_mask(sc, R_PATH0_P20_FOLLOW_BY_PAGCUGC_V2,
	    B_PATH0_P20_FOLLOW_BY_PAGCUGC_EN_MSK, enable);
	rtwb_phy_write32_mask(sc, R_PATH0_S20_FOLLOW_BY_PAGCUGC_V2,
	    B_PATH0_S20_FOLLOW_BY_PAGCUGC_EN_MSK, enable);
	rtwb_phy_write32_mask(sc, R_PATH1_P20_FOLLOW_BY_PAGCUGC_V2,
	    B_PATH1_P20_FOLLOW_BY_PAGCUGC_EN_MSK, enable);
	rtwb_phy_write32_mask(sc, R_PATH1_S20_FOLLOW_BY_PAGCUGC_V2,
	    B_PATH1_S20_FOLLOW_BY_PAGCUGC_EN_MSK, enable);
}

/*
 * rtw89_phy_dig_update_para. The LNA/TIA gain tables it selects are only
 * read with IGI control, which the 8852B does not have.
 */
static void
rtwb_dm_dig_update_para(struct rtwb_softc *sc)
{
	static const uint8_t igi_rssi_th[IGI_RSSI_TH_NUM] =
	    { 68, 84, 90, 98, 104 };
	static const uint16_t fa_th_2g[FA_TH_NUM] = { 22, 44, 66, 88 };
	static const uint16_t fa_th_5g[FA_TH_NUM] = { 4, 8, 12, 16 };
	static const uint16_t fa_th_nolink[FA_TH_NUM] = { 196, 352, 440, 528 };
	struct rtwb_dig_info *dig = &sc->sc_dig;
	int is_linked = sc->sc_sta.assoc;	/* total_sta_assoc > 0 */
	const uint16_t *fa_th_src;

	switch (sc->sc_chan.band_type) {
	case RTW89_BAND_2G:
		fa_th_src = is_linked ? fa_th_2g : fa_th_nolink;
		dig->force_gaincode_idx_en = 0;
		dig->dyn_pd_th_en = 1;
		break;
	case RTW89_BAND_5G:
	default:
		fa_th_src = is_linked ? fa_th_5g : fa_th_nolink;
		dig->force_gaincode_idx_en = 1;
		dig->dyn_pd_th_en = 1;
		break;
	}
	memcpy(dig->fa_th, fa_th_src, sizeof(dig->fa_th));
	memcpy(dig->igi_rssi_th, igi_rssi_th, sizeof(dig->igi_rssi_th));
}

/*
 * rtw89_phy_dig_init: rtw89_phy_dig_update_gain_para and
 * rtw89_phy_dig_set_igi_cr return at once without IGI control, leaving
 * rtw89_phy_dig_reset's PD threshold and SDAGC settings.
 */
static void
rtwb_dm_dig_init(struct rtwb_softc *sc)
{
	struct rtwb_dig_info *dig = &sc->sc_dig;

	/* rtw89_phy_dig_reset */
	dig->bypass_dig = 0;
	rtwb_dm_dig_para_reset(sc);
	rtwb_dm_dig_dyn_pd_th(sc, RTWB_DIG_RSSI_NOLINK, 0);
	rtwb_dm_dig_sdagc_follow_pagc_config(sc, 0);
	rtwb_dm_dig_update_para(sc);
}

/*
 * rtw89_phy_dig_ctrl (rtw8852b_dig_regs). The PD threshold can only be
 * fixed through debugfs (hal.disabled_dm_bitmap).
 */
static void
rtwb_dm_dig_ctrl(struct rtwb_softc *sc, int pause_dig, int restore)
{
	struct rtwb_dig_info *dig = &sc->sc_dig;
	uint32_t pd_val;
	int en_dig;

	if (dig->pause_dig == pause_dig)
		return;

	if (pause_dig) {
		en_dig = 0;
		pd_val = 0;
	} else {
		en_dig = sc->sc_sta.assoc;	/* total_sta_assoc > 0 */
		pd_val = restore ? dig->bak_dig : 0;
	}

	rtwb_phy_write32_mask(sc, R_SEG0R_PD_V1, B_SEG0R_PD_LOWER_BOUND_MSK,
	    pd_val);
	rtwb_phy_write32_mask(sc, R_SEG0R_PD_V1,
	    B_SEG0R_PD_SPATIAL_REUSE_EN_MSK_V1, en_dig);

	dig->pause_dig = pause_dig;
}

/* rtw89_phy_dig_suspend */
void
rtwb_dm_dig_suspend(struct rtwb_softc *sc)
{
	rtwb_dm_dig_ctrl(sc, 1, 0);
}

/* rtw89_phy_dig_resume */
void
rtwb_dm_dig_resume(struct rtwb_softc *sc, int restore)
{
	rtwb_dm_dig_ctrl(sc, 0, restore);
}

/* rtw89_phy_dig_update_rssi_info */
static void
rtwb_dm_dig_update_rssi_info(struct rtwb_softc *sc)
{
	struct rtwb_dig_info *dig = &sc->sc_dig;

	if (sc->sc_sta.assoc)	/* total_sta_assoc > 0 */
		dig->igi_rssi = sc->sc_ch_info.rssi_min >> 1;
	else
		dig->igi_rssi = RTWB_DIG_RSSI_NOLINK;
}

#define IGI_OFFSET_MAX	25
#define IGI_OFFSET_MUL	2

/*
 * rtw89_phy_dig_igi_offset_by_env. As in rtw89, the offset is a u8 and
 * the lowest noise level is -1, so a quiet channel lowers it by 2.
 */
static void
rtwb_dm_dig_igi_offset_by_env(struct rtwb_softc *sc)
{
	struct rtwb_dig_info *dig = &sc->sc_dig;
	struct rtwb_env_monitor_info *env = &sc->sc_env_monitor;
	uint8_t igi_offset = dig->fa_rssi_ofst;
	uint16_t fa_ratio;
	int noisy_lv;

	fa_ratio = env->ifs_clm_cck_fa_permil + env->ifs_clm_ofdm_fa_permil;

	if (fa_ratio < dig->fa_th[0])
		noisy_lv = RTW89_DIG_NOISY_LEVEL0;
	else if (fa_ratio < dig->fa_th[1])
		noisy_lv = RTW89_DIG_NOISY_LEVEL1;
	else if (fa_ratio < dig->fa_th[2])
		noisy_lv = RTW89_DIG_NOISY_LEVEL2;
	else if (fa_ratio < dig->fa_th[3])
		noisy_lv = RTW89_DIG_NOISY_LEVEL3;
	else
		noisy_lv = RTW89_DIG_NOISY_LEVEL_MAX;

	if (noisy_lv == RTW89_DIG_NOISY_LEVEL0 && igi_offset < 2)
		igi_offset = 0;
	else
		igi_offset += noisy_lv * IGI_OFFSET_MUL;

	igi_offset = MIN(igi_offset, IGI_OFFSET_MAX);
	dig->fa_rssi_ofst = igi_offset;
	dig->noisy_lv = noisy_lv;
}

#define IGI_RSSI_MIN	10
#define ABS_IGI_MIN	0xc

/*
 * rtw89_phy_cal_igi_fa_rssi. rtw89_phy_dig_diag only feeds rtw89's
 * diagnostics.
 */
static void
rtwb_dm_cal_igi_fa_rssi(struct rtwb_softc *sc)
{
	struct rtwb_dig_info *dig = &sc->sc_dig;
	uint8_t igi_min;

	rtwb_dm_dig_igi_offset_by_env(sc);

	igi_min = MAX((int)dig->igi_rssi - IGI_RSSI_MIN, 0);
	dig->dyn_igi_max = MIN(igi_min + IGI_OFFSET_MAX,
	    RTWB_DIG_IGI_MAX_PERF);
	dig->dyn_igi_min = MAX(igi_min, ABS_IGI_MIN);

	if (dig->dyn_igi_max >= dig->dyn_igi_min) {
		dig->igi_fa_rssi += dig->fa_rssi_ofst;
		dig->igi_fa_rssi = MIN(MAX(dig->igi_fa_rssi, dig->dyn_igi_min),
		    dig->dyn_igi_max);
	} else {
		dig->igi_fa_rssi = dig->dyn_igi_max;
	}
}

/*
 * rtw89_phy_dig (__rtw89_phy_dig, PHY_0): the packet detection
 * thresholds from the AP's RSSI and the false alarm ratio. Without IGI
 * control (rtw89_phy_dig_config_igi), the gain codes stay as they are.
 * rtwb has no MCC.
 */
void
rtwb_dm_dig(struct rtwb_softc *sc)
{
	struct rtwb_dig_info *dig = &sc->sc_dig;
	int is_linked = sc->sc_sta.assoc;	/* total_sta_assoc > 0 */

	if (dig->bypass_dig) {
		dig->bypass_dig = 0;
		return;
	}

	rtwb_dm_dig_update_rssi_info(sc);

	if (dig->pause_dig)
		return;

	if (dig->is_linked_pre != is_linked) {
		/* first connected or disconnected */
		rtwb_dm_dig_update_para(sc);
		dig->igi_fa_rssi = dig->igi_rssi;
	}
	dig->is_linked_pre = is_linked;

	rtwb_dm_cal_igi_fa_rssi(sc);

	rtwb_dm_dig_dyn_pd_th(sc, dig->igi_fa_rssi, dig->dyn_pd_th_en);

	if (dig->dyn_pd_th_en && dig->igi_fa_rssi > dig->dyn_pd_th_max)
		rtwb_dm_dig_sdagc_follow_pagc_config(sc, 1);
	else
		rtwb_dm_dig_sdagc_follow_pagc_config(sc, 0);
}

/*
 * rtw89_phy_config_edcca (rtw8852b_edcca_regs, PHY_0): during a scan
 * the EDCCA and PPDU levels are raised to EDCCA_MAX, then restored.
 */
void
rtwb_dm_config_edcca(struct rtwb_softc *sc, int scan)
{
	struct rtwb_edcca_bak *bak = &sc->sc_edcca_bak;

	if (scan) {
		bak->a = rtwb_phy_read32_mask(sc, R_SEG0R_EDCCA_LVL_V1,
		    B_EDCCA_LVL_MSK0);
		bak->p = rtwb_phy_read32_mask(sc, R_SEG0R_EDCCA_LVL_V1,
		    B_EDCCA_LVL_MSK1);
		bak->ppdu = rtwb_phy_read32_mask(sc, R_SEG0R_EDCCA_LVL_V1,
		    B_EDCCA_LVL_MSK3);

		rtwb_phy_write32_mask(sc, R_SEG0R_EDCCA_LVL_V1,
		    B_EDCCA_LVL_MSK0, EDCCA_MAX);
		rtwb_phy_write32_mask(sc, R_SEG0R_EDCCA_LVL_V1,
		    B_EDCCA_LVL_MSK1, EDCCA_MAX);
		rtwb_phy_write32_mask(sc, R_SEG0R_EDCCA_LVL_V1,
		    B_EDCCA_LVL_MSK3, EDCCA_MAX);
	} else {
		rtwb_phy_write32_mask(sc, R_SEG0R_EDCCA_LVL_V1,
		    B_EDCCA_LVL_MSK0, bak->a);
		rtwb_phy_write32_mask(sc, R_SEG0R_EDCCA_LVL_V1,
		    B_EDCCA_LVL_MSK1, bak->p);
		rtwb_phy_write32_mask(sc, R_SEG0R_EDCCA_LVL_V1,
		    B_EDCCA_LVL_MSK3, bak->ppdu);
	}
}

/* rtw89_phy_edcca_get_thre_by_rssi, in u8 as in rtw89 */
static uint8_t
rtwb_dm_edcca_get_thre_by_rssi(struct rtwb_softc *sc)
{
	uint8_t rssi_min = sc->sc_ch_info.rssi_min >> 1;
	uint8_t edcca_thre;

	if (!sc->sc_sta.assoc)		/* total_sta_assoc == 0 */
		return EDCCA_MAX;

	edcca_thre = rssi_min - RSSI_UNIT_CONVER + EDCCA_UNIT_CONVER -
	    EDCCA_TH_REF;
	return MAX(edcca_thre, EDCCA_TH_L2H_LB);
}

/*
 * rtw89_phy_edcca_track (rtw89_phy_edcca_thre_calc, PHY_0): the energy
 * detection threshold follows the AP's RSSI. rtw89_phy_edcca_log runs
 * with debugging enabled only, rtw89_phy_edcca_diag feeds diagnostics.
 */
void
rtwb_dm_edcca_track(struct rtwb_softc *sc)
{
	struct rtwb_edcca_bak *bak = &sc->sc_edcca_bak;
	uint8_t th;

	th = rtwb_dm_edcca_get_thre_by_rssi(sc);
	if (th == bak->th_old)
		return;
	bak->th_old = th;

	rtwb_phy_write32_mask(sc, R_SEG0R_EDCCA_LVL_V1, B_EDCCA_LVL_MSK0, th);
	rtwb_phy_write32_mask(sc, R_SEG0R_EDCCA_LVL_V1, B_EDCCA_LVL_MSK1, th);
	rtwb_phy_write32_mask(sc, R_SEG0R_EDCCA_LVL_V1, B_EDCCA_LVL_MSK3, th);
}

/* rtw89_dcfo_comp_init (AX, cfo_hw_comp) */
static void
rtwb_dm_dcfo_comp_init(struct rtwb_softc *sc)
{
	rtwb_phy_write32_mask(sc, R_DCFO_OPT, B_DCFO_OPT_EN, 1);
	rtwb_phy_write32_mask(sc, R_DCFO_WEIGHT, B_DCFO_WEIGHT_MSK, 8);
	rtwb_write32_mask(sc, R_AX_PWR_UL_CTRL2, B_AX_PWR_UL_CFO_MASK, 0x6);
}

/* rtw89_phy_cfo_set_crystal_cap (8852B: through the XTAL SI) */
static void
rtwb_dm_cfo_set_crystal_cap(struct rtwb_softc *sc, uint8_t crystal_cap,
    int force)
{
	struct rtwb_cfo_tracking_info *cfo = &sc->sc_cfo;
	uint8_t sc_xi_val = 0, sc_xo_val = 0;

	if (!force && cfo->crystal_cap == crystal_cap)
		return;

	rtwb_write_xtal_si(sc, XTAL_SI_XTAL_SC_XO, crystal_cap,
	    XTAL_SC_XO_MASK);
	rtwb_write_xtal_si(sc, XTAL_SI_XTAL_SC_XI, crystal_cap,
	    XTAL_SC_XI_MASK);
	rtwb_read_xtal_si(sc, XTAL_SI_XTAL_SC_XO, &sc_xo_val);
	rtwb_read_xtal_si(sc, XTAL_SI_XTAL_SC_XI, &sc_xi_val);

	cfo->crystal_cap = sc_xi_val;
	cfo->x_cap_ofst = (int8_t)((int)cfo->crystal_cap - cfo->def_x_cap);
}

/* rtw89_phy_cfo_init */
static void
rtwb_dm_cfo_init(struct rtwb_softc *sc)
{
	struct rtwb_cfo_tracking_info *cfo = &sc->sc_cfo;

	cfo->crystal_cap_default = sc->sc_efuse.xtal_cap & B_AX_XTAL_SC_MASK;
	cfo->crystal_cap = cfo->crystal_cap_default;
	cfo->def_x_cap = cfo->crystal_cap;
	cfo->x_cap_ub = MIN((int)cfo->def_x_cap + CFO_BOUND, 0x7f);
	cfo->x_cap_lb = MAX((int)cfo->def_x_cap - CFO_BOUND, 0x1);
	cfo->is_adjust = 0;
	cfo->divergence_lock_en = 0;
	cfo->x_cap_ofst = 0;
	cfo->lock_cnt = 0;
	cfo->rtw89_multi_cfo_mode = RTW89_TP_BASED_AVG_MODE;
	cfo->apply_compensation = 0;
	cfo->residual_cfo_acc = 0;
	rtwb_dm_cfo_set_crystal_cap(sc, cfo->crystal_cap_default, 1);
	rtwb_dm_dcfo_comp_init(sc);
	cfo->cfo_timer_ms = 2000;
	cfo->cfo_trig_by_timer_en = 0;
	cfo->phy_cfo_trk_cnt = 0;
	cfo->phy_cfo_status = RTW89_PHY_DCFO_STATE_NORMAL;
	cfo->cfo_ul_ofdma_acc_mode = RTW89_CFO_UL_OFDMA_ACC_ENABLE;
}

/* rtw89_phy_cfo_reset: step the crystal back towards its default. */
static void
rtwb_dm_cfo_reset(struct rtwb_softc *sc)
{
	struct rtwb_cfo_tracking_info *cfo = &sc->sc_cfo;
	uint8_t cap;

	cfo->def_x_cap = cfo->crystal_cap_default & B_AX_XTAL_SC_MASK;
	cfo->is_adjust = 0;
	if (cfo->crystal_cap == cfo->def_x_cap)
		return;
	cap = cfo->crystal_cap;
	cap += (cap > cfo->def_x_cap ? -1 : 1);
	rtwb_dm_cfo_set_crystal_cap(sc, cap, 0);
}

/* rtw89_dcfo_comp (rtw8852b_dcfo_comp, PHY_0) */
static void
rtwb_dm_dcfo_comp(struct rtwb_softc *sc, int32_t curr_cfo)
{
	int32_t cfo_avg_312, dcfo_comp_val;
	int sign;

	if (!sc->sc_sta.assoc)	/* total_sta_assoc > 0 */
		return;
	if (curr_cfo == 0)
		return;
	dcfo_comp_val = rtwb_phy_read32_mask(sc, R_DCFO, B_DCFO);
	sign = curr_cfo > 0 ? 1 : -1;
	cfo_avg_312 = curr_cfo / 625 + sign * dcfo_comp_val;
	rtwb_phy_write32_mask(sc, R_DCFO_COMP_S0, B_DCFO_COMP_S0_MSK,
	    (uint32_t)cfo_avg_312);
}

/*
 * rtw89_phy_cfo_crystal_cap_adjust: move the crystal by 1 or 3 steps
 * towards the AP's frequency while the offset is large enough.
 */
static void
rtwb_dm_cfo_crystal_cap_adjust(struct rtwb_softc *sc, int32_t curr_cfo)
{
	struct rtwb_cfo_tracking_info *cfo = &sc->sc_cfo;
	int crystal_cap = cfo->crystal_cap;
	int32_t cfo_abs = abs(curr_cfo);
	int sign;

	if (curr_cfo == 0)
		return;
	if (!cfo->is_adjust) {
		if (cfo_abs > CFO_TRK_ENABLE_TH)
			cfo->is_adjust = 1;
	} else {
		if (cfo_abs <= CFO_TRK_STOP_TH)
			cfo->is_adjust = 0;
	}
	if (!cfo->is_adjust)
		return;

	sign = curr_cfo > 0 ? 1 : -1;
	if (cfo_abs > CFO_TRK_STOP_TH_4)
		crystal_cap += 3 * sign;
	else if (cfo_abs > CFO_TRK_STOP_TH_3)
		crystal_cap += 3 * sign;
	else if (cfo_abs > CFO_TRK_STOP_TH_2)
		crystal_cap += 1 * sign;
	else if (cfo_abs > CFO_TRK_STOP_TH_1)
		crystal_cap += 1 * sign;
	else
		return;

	crystal_cap = MIN(MAX(crystal_cap, 0), 127);
	rtwb_dm_cfo_set_crystal_cap(sc, crystal_cap, 0);
}

/* phy_div */
static int32_t
rtwb_dm_phy_div(int32_t a, int32_t b)
{
	return b ? a / b : 0;
}

/*
 * rtw89_phy_average_cfo_calc, at splnet. The DCFO average is shifted by
 * dcfo_comp_sft (10) in 32 bits, wrapping as in rtw89.
 */
static int32_t
rtwb_dm_average_cfo_calc(struct rtwb_softc *sc)
{
	struct rtwb_cfo_tracking_info *cfo = &sc->sc_cfo;
	int32_t cfo_khz_all = 0, cfo_cnt_all = 0, cfo_all_avg = 0;
	int i;

	for (i = 0; i < CFO_TRACK_MAX_USER; i++) {
		if (cfo->cfo_cnt[i] == 0)
			continue;
		cfo_khz_all += cfo->cfo_tail[i];
		cfo_cnt_all += cfo->cfo_cnt[i];
		cfo_all_avg = rtwb_dm_phy_div(cfo_khz_all, cfo_cnt_all);
		cfo->pre_cfo_avg[i] = cfo->cfo_avg[i];
		cfo->dcfo_avg = rtwb_dm_phy_div(
		    (int32_t)((int64_t)cfo_khz_all << 10), cfo_cnt_all);
	}
	return cfo_all_avg;
}

/* rtw89_phy_cfo_statistics_reset, at splnet */
static void
rtwb_dm_cfo_statistics_reset(struct rtwb_softc *sc)
{
	struct rtwb_cfo_tracking_info *cfo = &sc->sc_cfo;

	memset(cfo->cfo_tail, 0, sizeof(cfo->cfo_tail));
	memset(cfo->cfo_cnt, 0, sizeof(cfo->cfo_cnt));
	cfo->packet_count = 0;
	cfo->packet_count_pre = 0;
	cfo->cfo_avg_pre = 0;
}

/*
 * rtw89_phy_cfo_dm. A station has one peer (total_sta_assoc is 0 or 1),
 * so rtw89_phy_multi_sta_cfo_calc is never used. The RX path adds
 * samples at splnet; rtw89 takes no lock.
 */
static void
rtwb_dm_cfo_dm(struct rtwb_softc *sc)
{
	struct rtwb_cfo_tracking_info *cfo = &sc->sc_cfo;
	uint8_t pre_x_cap = cfo->crystal_cap;
	int32_t new_cfo;
	int s;

	cfo->dcfo_avg = 0;
	if (!sc->sc_sta.assoc) {	/* total_sta_assoc == 0 */
		rtwb_dm_cfo_reset(sc);
		return;
	}

	s = splnet();
	if (cfo->packet_count == 0 ||
	    cfo->packet_count == cfo->packet_count_pre) {
		splx(s);
		return;
	}
	new_cfo = rtwb_dm_average_cfo_calc(sc);
	splx(s);

	if (cfo->divergence_lock_en) {
		cfo->lock_cnt++;
		if (cfo->lock_cnt > CFO_PERIOD_CNT) {
			cfo->divergence_lock_en = 0;
			cfo->lock_cnt = 0;
		} else {
			rtwb_dm_cfo_reset(sc);
		}
		return;
	}
	if (cfo->crystal_cap >= cfo->x_cap_ub ||
	    cfo->crystal_cap <= cfo->x_cap_lb) {
		cfo->divergence_lock_en = 1;
		rtwb_dm_cfo_reset(sc);
		return;
	}

	rtwb_dm_cfo_crystal_cap_adjust(sc, new_cfo);
	cfo->cfo_avg_pre = new_cfo;
	cfo->dcfo_avg_pre = cfo->dcfo_avg;
	if (cfo->crystal_cap != pre_x_cap) {
		if (cfo->dcfo_avg > 0)
			cfo->dcfo_avg -= CFO_SW_COMP_FINE_TUNE << 10;
		else
			cfo->dcfo_avg += CFO_SW_COMP_FINE_TUNE << 10;
	}
	rtwb_dm_dcfo_comp(sc, cfo->dcfo_avg);

	s = splnet();
	rtwb_dm_cfo_statistics_reset(sc);
	splx(s);
}

/*
 * rtw89_phy_cfo_track_work: while TX is fast, CFO tracking runs every
 * CFO_COMP_PERIOD ms instead of with the track task.
 */
void
rtwb_dm_cfo_timeout(void *arg)
{
	struct rtwb_softc *sc = arg;

	task_add(sc->sc_taskq, &sc->sc_cfo_task);
}

void
rtwb_dm_cfo_track_task(void *arg)
{
	struct rtwb_softc *sc = arg;
	struct rtwb_cfo_tracking_info *cfo = &sc->sc_cfo;

	rw_enter_write(&sc->sc_ioctl_rwl);
	if ((sc->sc_flags & RTWB_F_RUNNING) && cfo->cfo_trig_by_timer_en) {
		rtwb_leave_ps_mode(sc);
		rtwb_dm_cfo_dm(sc);
		timeout_add_msec(&sc->sc_cfo_to, cfo->cfo_timer_ms);
	}
	rw_exit_write(&sc->sc_ioctl_rwl);
}

/*
 * rtw89_phy_cfo_track, from the track task. net80211 has no 11ax, so no
 * HE trigger frames are counted (stats->rx_tf_periodic stays 0) and the
 * UL OFDMA hold state is never entered.
 */
void
rtwb_dm_cfo_track(struct rtwb_softc *sc)
{
	struct rtwb_cfo_tracking_info *cfo = &sc->sc_cfo;
	const struct rtwb_traffic_stats *stats = &sc->sc_tfc;
	int ofdma_acc_en = 0;

	switch (cfo->phy_cfo_status) {
	case RTW89_PHY_DCFO_STATE_NORMAL:
		if (stats->tx_throughput >= CFO_TP_UPPER) {
			cfo->phy_cfo_status = RTW89_PHY_DCFO_STATE_ENHANCE;
			cfo->cfo_trig_by_timer_en = 1;
			cfo->cfo_timer_ms = CFO_COMP_PERIOD;
			/* rtw89_phy_cfo_start_work */
			timeout_add_msec(&sc->sc_cfo_to, cfo->cfo_timer_ms);
		}
		break;
	case RTW89_PHY_DCFO_STATE_ENHANCE:
		if (stats->tx_throughput <= CFO_TP_LOWER)
			cfo->phy_cfo_status = RTW89_PHY_DCFO_STATE_NORMAL;
		else if (ofdma_acc_en &&
		    cfo->phy_cfo_trk_cnt >= CFO_PERIOD_CNT)
			cfo->phy_cfo_status = RTW89_PHY_DCFO_STATE_HOLD;
		else
			cfo->phy_cfo_trk_cnt++;

		if (cfo->phy_cfo_status == RTW89_PHY_DCFO_STATE_NORMAL) {
			cfo->phy_cfo_trk_cnt = 0;
			cfo->cfo_trig_by_timer_en = 0;
		}
		break;
	case RTW89_PHY_DCFO_STATE_HOLD:
		if (stats->tx_throughput <= CFO_TP_LOWER) {
			cfo->phy_cfo_status = RTW89_PHY_DCFO_STATE_NORMAL;
			cfo->phy_cfo_trk_cnt = 0;
			cfo->cfo_trig_by_timer_en = 0;
		} else {
			cfo->phy_cfo_trk_cnt++;
		}
		break;
	default:
		cfo->phy_cfo_status = RTW89_PHY_DCFO_STATE_NORMAL;
		cfo->phy_cfo_trk_cnt = 0;
		break;
	}
	if (cfo->cfo_trig_by_timer_en)
		return;
	rtwb_dm_cfo_dm(sc);
}

/* rtw89_phy_cfo_parse, from the RX path at splnet */
void
rtwb_dm_cfo_parse(struct rtwb_softc *sc, int16_t cfo_val, uint8_t macid)
{
	struct rtwb_cfo_tracking_info *cfo = &sc->sc_cfo;

	if (macid >= CFO_TRACK_MAX_USER)
		return;

	cfo->cfo_tail[macid] += cfo_val;
	cfo->cfo_cnt[macid]++;
	cfo->packet_count++;
}

/* rtw89_phy_edcca_init (rtw8852b_edcca_regs, PHY_0) */
static void
rtwb_dm_edcca_init(struct rtwb_softc *sc)
{
	memset(&sc->sc_edcca_bak, 0, sizeof(sc->sc_edcca_bak));
	rtwb_phy_write32_mask(sc, R_TX_COLLISION_T2R_ST,
	    B_TX_COLLISION_T2R_ST_M, 0x29);
}

/* rtw89_phy_ul_tb_info_init (ul_tb_waveform_ctrl) */
static void
rtwb_dm_ul_tb_info_init(struct rtwb_softc *sc)
{
	struct rtwb_phy_ul_tb_info *ul_tb_info = &sc->sc_ul_tb;

	ul_tb_info->dyn_tb_tri_en = 1;
	ul_tb_info->def_if_bandedge =
	    rtwb_phy_read32_mask(sc, R_BANDEDGE, B_BANDEDGE_EN);
}

/*
 * rtw89_phy_ul_tb_assoc: at association, the TX shape to return to, and
 * whether the band edge filter is controlled too (5 GHz at 40 MHz or
 * more, up to the second cut).
 */
void
rtwb_dm_ul_tb_assoc(struct rtwb_softc *sc)
{
	struct rtwb_vif *vif = &sc->sc_vif;

	vif->def_tri_idx = rtwb_phy_read32_mask(sc, R_DCFO_OPT,
	    B_TXSHAPE_TRIANGULAR_CFG);
	vif->dyn_tb_bedge_en = sc->sc_cv <= RTWB_CHIP_CBV &&
	    sc->sc_chan.band_type >= RTW89_BAND_5G &&
	    sc->sc_chan.band_width >= RTW89_CHANNEL_WIDTH_40;
}

/*
 * rtw89_phy_ul_tb_ctrl_track (rtw89_phy_ul_tb_ctrl_check,
 * rtw89_phy_ul_tb_waveform_ctrl; no power difference control on this
 * chip): while the AP triggers our uplink often, transmit without the
 * TX shape filter and band edge filter, else with their defaults.
 */
void
rtwb_dm_ul_tb_ctrl_track(struct rtwb_softc *sc)
{
	const struct rtwb_phy_ul_tb_info *ul_tb_info = &sc->sc_ul_tb;
	const struct rtwb_vif *vif = &sc->sc_vif;
	uint32_t tf = sc->sc_tfc.rx_tf_periodic;
	int high, low;

	if (!sc->sc_sta.assoc)
		return;

	high = tf > UL_TB_TF_CNT_L2H_TH;
	low = !high && tf < UL_TB_TF_CNT_H2L_TH;

	if (vif->dyn_tb_bedge_en) {
		if (high)
			rtwb_phy_write32_mask(sc, R_BANDEDGE, B_BANDEDGE_EN, 0);
		else if (low)
			rtwb_phy_write32_mask(sc, R_BANDEDGE, B_BANDEDGE_EN,
			    ul_tb_info->def_if_bandedge);
	}

	if (ul_tb_info->dyn_tb_tri_en) {
		if (high)
			rtwb_phy_write32_mask(sc, R_DCFO_OPT,
			    B_TXSHAPE_TRIANGULAR_CFG, 0);
		else if (low)
			rtwb_phy_write32_mask(sc, R_DCFO_OPT,
			    B_TXSHAPE_TRIANGULAR_CFG, vif->def_tri_idx);
	}
}

/* rtw8852bx_bb_cal_txpwr_ref */
static uint32_t
rtwb_dm_bb_cal_txpwr_ref(int16_t ref, uint16_t pwr_ofst_decrease)
{
	const uint16_t tssi_16dbm_cw = 0x12c;
	const uint8_t base_cw_0db = 0x27;
	int16_t pwr_s10_3;
	int16_t rf_pwr_cw;
	uint16_t bb_pwr_cw;
	uint32_t pwr_cw;
	uint32_t tssi_ofst_cw;

	pwr_s10_3 = (ref << 1) + (int16_t)(base_cw_0db << 3) -
	    pwr_ofst_decrease;
	bb_pwr_cw = FIELD_GET(GENMASK(2, 0), (uint16_t)pwr_s10_3);
	rf_pwr_cw = FIELD_GET(GENMASK(8, 3), (uint16_t)pwr_s10_3);
	rf_pwr_cw = MIN(MAX(rf_pwr_cw, 15), 63);
	pwr_cw = (rf_pwr_cw << 3) | bb_pwr_cw;

	tssi_ofst_cw = (uint32_t)((int16_t)tssi_16dbm_cw + (ref << 1) -
	    (16 << 3)) - pwr_ofst_decrease;

	return FIELD_PREP(B_DPD_TSSI_CW, tssi_ofst_cw) |
	    FIELD_PREP(B_DPD_PWR_CW, pwr_cw) |
	    FIELD_PREP(B_DPD_REF, (uint32_t)ref);
}

/*
 * rtw8852bx_set_txpwr_ref (PHY_0). @pwr_ofst (unit: 1/8 dBm): power of
 * path A minus power of path B.
 */
void
rtwb_dm_set_txpwr_ref(struct rtwb_softc *sc, int16_t pwr_ofst)
{
	static const uint32_t addr[RTWB_RF_PATH_NUM] = { 0x5800, 0x7800 };
	const uint32_t mask = B_DPD_TSSI_CW | B_DPD_PWR_CW | B_DPD_REF;
	uint16_t ofst_dec[RTWB_RF_PATH_NUM];
	const uint8_t ofst_ofdm = 0x4;
	const uint8_t ofst_cck = 0x8;
	const int16_t ref_ofdm = 0;
	const int16_t ref_cck = 0;
	uint32_t val;
	int i;

	rtwb_mac_txpwr_write32_mask(sc, R_AX_PWR_RATE_CTRL, B_AX_PWR_REF, 0x0);

	ofst_dec[RF_PATH_A] = pwr_ofst > 0 ? 0 : abs(pwr_ofst);
	ofst_dec[RF_PATH_B] = pwr_ofst > 0 ? pwr_ofst : 0;

	for (i = 0; i < RTWB_RF_PATH_NUM; i++) {
		val = rtwb_dm_bb_cal_txpwr_ref(ref_ofdm, ofst_dec[i]);
		rtwb_phy_write32_mask(sc, addr[i] + ofst_ofdm, mask, val);
	}

	for (i = 0; i < RTWB_RF_PATH_NUM; i++) {
		val = rtwb_dm_bb_cal_txpwr_ref(ref_cck, ofst_dec[i]);
		rtwb_phy_write32_mask(sc, addr[i] + ofst_cck, mask, val);
	}
}

/* rtw8852bx_set_txpwr_ctrl (__rtw8852bx_set_txpwr_ctrl, PHY_0) */
static void
rtwb_dm_set_txpwr_ctrl(struct rtwb_softc *sc)
{
	rtwb_dm_set_txpwr_ref(sc, 0);
}

/* rtw8852bx_thermal_trim */
static void
rtwb_dm_thermal_trim(struct rtwb_softc *sc)
{
	struct rtwb_power_trim_info *info = &sc->sc_pwr_trim;
	uint8_t raw, val;
	int i;

	if (!info->pg_thermal_trim)
		return;

	for (i = 0; i < RTWB_RF_PATH_NUM; i++) {
		/* __thm_setting */
		raw = info->thermal_trim[i];
		val = ((raw & 0x1) << 3) | ((raw & 0x1f) >> 1);
		rtwb_phy_write_rf_v1(sc, i, RR_TM2, RR_TM2_OFF, val);
	}
}

/* rtw8852bx_pa_bias_trim */
static void
rtwb_dm_pa_bias_trim(struct rtwb_softc *sc)
{
	struct rtwb_power_trim_info *info = &sc->sc_pwr_trim;
	uint8_t pabias_2g, pabias_5g;
	int i;

	if (!info->pg_pa_bias_trim)
		return;

	for (i = 0; i < RTWB_RF_PATH_NUM; i++) {
		pabias_2g = FIELD_GET(GENMASK(3, 0), info->pa_bias_trim[i]);
		pabias_5g = FIELD_GET(GENMASK(7, 4), info->pa_bias_trim[i]);

		rtwb_phy_write_rf_v1(sc, i, RR_BIASA, RR_BIASA_TXG, pabias_2g);
		rtwb_phy_write_rf_v1(sc, i, RR_BIASA, RR_BIASA_TXA, pabias_5g);
	}
}

/* rtw8852bx_power_trim (__rtw8852bx_power_trim) */
static void
rtwb_dm_power_trim(struct rtwb_softc *sc)
{
	rtwb_dm_thermal_trim(sc);
	rtwb_dm_pa_bias_trim(sc);
}

/* rtw89_subband_to_gain_offset_band_of_ofdm (the 8852B has no 6 GHz) */
static int
rtwb_dm_subband_to_gain_offset_band_of_ofdm(uint8_t subband)
{
	switch (subband) {
	default:
	case RTW89_CH_2G:
		return RTW89_GAIN_OFFSET_2G_OFDM;
	case RTW89_CH_5G_BAND_1:
		return RTW89_GAIN_OFFSET_5G_LOW;
	case RTW89_CH_5G_BAND_3:
		return RTW89_GAIN_OFFSET_5G_MID;
	case RTW89_CH_5G_BAND_4:
		return RTW89_GAIN_OFFSET_5G_HIGH;
	}
}

#define RTWB_CLAMP(v, lo, hi)	MIN(MAX((v), (lo)), (hi))
#define S8_MIN			(-128)
#define S8_MAX			127

/*
 * rtw8852bx_set_gain_offset (PHY_0): apply the efuse RX gain calibration.
 * The external loss average at the end is 8852BT only.
 */
void
rtwb_phy_set_gain_offset(struct rtwb_softc *sc, uint8_t subband)
{
	static const uint32_t gain_err_addr[2] = {
		R_P0_AGC_RSVD, R_P1_AGC_RSVD
	};
	static const uint32_t rssi_ofst_addr[2] = {
		R_PATH0_G_TIA1_LNA6_OP1DB_V1, R_PATH1_G_TIA1_LNA6_OP1DB_V1
	};
	struct rtwb_phy_efuse_gain *efuse_gain = &sc->sc_efuse_gain;
	int gain_ofdm_band;
	int32_t offset_a, offset_b;
	int32_t offset_ofdm, offset_cck;
	int32_t tmp;
	int path;

	if (efuse_gain->comp_valid) {
		for (path = RF_PATH_A; path < RTWB_RF_PATH_NUM; path++) {
			tmp = efuse_gain->comp[path][subband];
			tmp = RTWB_CLAMP(tmp << 2, S8_MIN, S8_MAX);
			rtwb_phy_write32_mask(sc, gain_err_addr[path],
			    MASKBYTE0, tmp);
		}
	}

	if (!efuse_gain->offset_valid)
		return;

	gain_ofdm_band = rtwb_dm_subband_to_gain_offset_band_of_ofdm(subband);

	offset_a = -efuse_gain->offset[RF_PATH_A][gain_ofdm_band];
	offset_b = -efuse_gain->offset[RF_PATH_B][gain_ofdm_band];

	tmp = -((offset_a << 2) + (efuse_gain->offset_base >> 2));
	tmp = RTWB_CLAMP(tmp, S8_MIN, S8_MAX);
	rtwb_phy_write32_mask(sc, rssi_ofst_addr[RF_PATH_A],
	    B_PATH0_R_G_OFST_MASK, tmp);

	tmp = -((offset_b << 2) + (efuse_gain->offset_base >> 2));
	tmp = RTWB_CLAMP(tmp, S8_MIN, S8_MAX);
	rtwb_phy_write32_mask(sc, rssi_ofst_addr[RF_PATH_B],
	    B_PATH0_R_G_OFST_MASK, tmp);

	if (sc->sc_antenna_rx == RF_B) {
		offset_ofdm = -efuse_gain->offset[RF_PATH_B][gain_ofdm_band];
		offset_cck = -efuse_gain->offset[RF_PATH_B][0];
	} else {
		offset_ofdm = -efuse_gain->offset[RF_PATH_A][gain_ofdm_band];
		offset_cck = -efuse_gain->offset[RF_PATH_A][0];
	}

	tmp = (offset_ofdm << 4) + efuse_gain->offset_base;
	tmp = RTWB_CLAMP(tmp, S8_MIN, S8_MAX);
	rtwb_phy_write32_mask(sc, R_P0_RPL1, B_P0_RPL1_BIAS_MASK, tmp);

	tmp = (offset_ofdm << 4) + efuse_gain->rssi_base;
	tmp = RTWB_CLAMP(tmp, S8_MIN, S8_MAX);
	rtwb_phy_write32_mask(sc, R_P1_RPL1, B_P0_RPL1_BIAS_MASK, tmp);

	if (subband == RTW89_CH_2G) {
		tmp = (offset_cck << 3) + (efuse_gain->offset_base >> 1);
		tmp = RTWB_CLAMP(tmp, S8_MIN >> 1, S8_MAX >> 1);
		rtwb_phy_write32_mask(sc, R_RX_RPL_OFST,
		    B_RX_RPL_OFST_CCK_MASK, tmp);
	}
}

/* rtw8852bx_ctrl_btg_bt_rx (__rtw8852bx_ctrl_btg_bt_rx, PHY_0) */
void
rtwb_phy_ctrl_btg_bt_rx(struct rtwb_softc *sc, int en)
{
	if (en) {
		rtwb_phy_write32_mask(sc, R_PATH0_BT_SHARE_V1,
		    B_PATH0_BT_SHARE_V1, 0x1);
		rtwb_phy_write32_mask(sc, R_PATH0_BTG_PATH_V1,
		    B_PATH0_BTG_PATH_V1, 0x0);
		rtwb_phy_write32_mask(sc, R_PATH1_G_LNA6_OP1DB_V1,
		    B_PATH1_G_LNA6_OP1DB_V1, 0x20);
		rtwb_phy_write32_mask(sc, R_PATH1_G_TIA0_LNA6_OP1DB_V1,
		    B_PATH1_G_TIA0_LNA6_OP1DB_V1, 0x30);
		rtwb_phy_write32_mask(sc, R_PATH1_BT_SHARE_V1,
		    B_PATH1_BT_SHARE_V1, 0x1);
		rtwb_phy_write32_mask(sc, R_PATH1_BTG_PATH_V1,
		    B_PATH1_BTG_PATH_V1, 0x1);
		rtwb_phy_write32_mask(sc, R_PMAC_GNT, B_PMAC_GNT_P1, 0x0);
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_BT_SHARE, 0x1);
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_BT_SEG0, 0x2);
		rtwb_phy_write32_mask(sc, R_BT_DYN_DC_EST_EN_V1,
		    B_BT_DYN_DC_EST_EN_MSK, 0x1);
		rtwb_phy_write32_mask(sc, R_GNT_BT_WGT_EN, B_GNT_BT_WGT_EN,
		    0x1);
	} else {
		rtwb_phy_write32_mask(sc, R_PATH0_BT_SHARE_V1,
		    B_PATH0_BT_SHARE_V1, 0x0);
		rtwb_phy_write32_mask(sc, R_PATH0_BTG_PATH_V1,
		    B_PATH0_BTG_PATH_V1, 0x0);
		rtwb_phy_write32_mask(sc, R_PATH1_G_LNA6_OP1DB_V1,
		    B_PATH1_G_LNA6_OP1DB_V1, 0x1a);
		rtwb_phy_write32_mask(sc, R_PATH1_G_TIA0_LNA6_OP1DB_V1,
		    B_PATH1_G_TIA0_LNA6_OP1DB_V1, 0x2a);
		rtwb_phy_write32_mask(sc, R_PATH1_BT_SHARE_V1,
		    B_PATH1_BT_SHARE_V1, 0x0);
		rtwb_phy_write32_mask(sc, R_PATH1_BTG_PATH_V1,
		    B_PATH1_BTG_PATH_V1, 0x0);
		rtwb_phy_write32_mask(sc, R_PMAC_GNT, B_PMAC_GNT_P1, 0xc);
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_BT_SHARE, 0x0);
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_BT_SEG0, 0x0);
		rtwb_phy_write32_mask(sc, R_BT_DYN_DC_EST_EN_V1,
		    B_BT_DYN_DC_EST_EN_MSK, 0x1);
		rtwb_phy_write32_mask(sc, R_GNT_BT_WGT_EN, B_GNT_BT_WGT_EN,
		    0x0);
	}
}

/* rtw8852bx_bb_ctrl_rx_path (__rtw8852bx_bb_ctrl_rx_path) */
void
rtwb_dm_bb_ctrl_rx_path(struct rtwb_softc *sc, uint8_t rx_path)
{
	const struct rtwb_chan *chan = &sc->sc_chan;
	uint32_t rst_mask0;
	uint32_t rst_mask1;

	if (rx_path == RF_A) {
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_ANT_RX_SEG0, 1);
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_1RCCA_SEG0, 1);
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_1RCCA_SEG1, 1);
		rtwb_phy_write32_mask(sc, R_RXHT_MCS_LIMIT, B_RXHT_MCS_LIMIT, 0);
		rtwb_phy_write32_mask(sc, R_RXVHT_MCS_LIMIT, B_RXVHT_MCS_LIMIT,
		    0);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHE_USER_MAX, 4);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHE_MAX_NSS, 0);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHETB_MAX_NSS, 0);
	} else if (rx_path == RF_B) {
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_ANT_RX_SEG0, 2);
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_1RCCA_SEG0, 2);
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_1RCCA_SEG1, 2);
		rtwb_phy_write32_mask(sc, R_RXHT_MCS_LIMIT, B_RXHT_MCS_LIMIT, 0);
		rtwb_phy_write32_mask(sc, R_RXVHT_MCS_LIMIT, B_RXVHT_MCS_LIMIT,
		    0);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHE_USER_MAX, 4);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHE_MAX_NSS, 0);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHETB_MAX_NSS, 0);
	} else if (rx_path == RF_AB) {
		rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_ANT_RX_SEG0, 3);
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_1RCCA_SEG0, 3);
		rtwb_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_1RCCA_SEG1, 3);
		rtwb_phy_write32_mask(sc, R_RXHT_MCS_LIMIT, B_RXHT_MCS_LIMIT, 1);
		rtwb_phy_write32_mask(sc, R_RXVHT_MCS_LIMIT, B_RXVHT_MCS_LIMIT,
		    1);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHE_USER_MAX, 4);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHE_MAX_NSS, 1);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHETB_MAX_NSS, 1);
	}

	rtwb_phy_set_gain_offset(sc, chan->subband_type);

	if (chan->band_type == RTW89_BAND_2G &&
	    (rx_path == RF_B || rx_path == RF_AB))
		rtwb_phy_ctrl_btg_bt_rx(sc, 1);
	else
		rtwb_phy_ctrl_btg_bt_rx(sc, 0);

	rst_mask0 = B_P0_TXPW_RSTB_MANON | B_P0_TXPW_RSTB_TSSI;
	rst_mask1 = B_P1_TXPW_RSTB_MANON | B_P1_TXPW_RSTB_TSSI;
	if (rx_path == RF_A) {
		rtwb_phy_write32_mask(sc, R_P0_TXPW_RSTB, rst_mask0, 1);
		rtwb_phy_write32_mask(sc, R_P0_TXPW_RSTB, rst_mask0, 3);
	} else {
		rtwb_phy_write32_mask(sc, R_P1_TXPW_RSTB, rst_mask1, 1);
		rtwb_phy_write32_mask(sc, R_P1_TXPW_RSTB, rst_mask1, 3);
	}
}

/* rtw8852bx_bb_ctrl_rf_mode_rx_path */
static void
rtwb_dm_bb_ctrl_rf_mode_rx_path(struct rtwb_softc *sc, uint8_t rx_path)
{
	if (rx_path == RF_A) {
		rtwb_phy_write32_mask(sc, R_P0_RFMODE,
		    B_P0_RFMODE_ORI_TXRX_FTM_TX, 0x1233312);
		rtwb_phy_write32_mask(sc, R_P0_RFMODE_FTM_RX,
		    B_P0_RFMODE_FTM_RX, 0x333);
		rtwb_phy_write32_mask(sc, R_P1_RFMODE,
		    B_P1_RFMODE_ORI_TXRX_FTM_TX, 0x1111111);
		rtwb_phy_write32_mask(sc, R_P1_RFMODE_FTM_RX,
		    B_P1_RFMODE_FTM_RX, 0x111);
	} else if (rx_path == RF_B) {
		rtwb_phy_write32_mask(sc, R_P0_RFMODE,
		    B_P0_RFMODE_ORI_TXRX_FTM_TX, 0x1111111);
		rtwb_phy_write32_mask(sc, R_P0_RFMODE_FTM_RX,
		    B_P0_RFMODE_FTM_RX, 0x111);
		rtwb_phy_write32_mask(sc, R_P1_RFMODE,
		    B_P1_RFMODE_ORI_TXRX_FTM_TX, 0x1233312);
		rtwb_phy_write32_mask(sc, R_P1_RFMODE_FTM_RX,
		    B_P1_RFMODE_FTM_RX, 0x333);
	} else if (rx_path == RF_AB) {
		rtwb_phy_write32_mask(sc, R_P0_RFMODE,
		    B_P0_RFMODE_ORI_TXRX_FTM_TX, 0x1233312);
		rtwb_phy_write32_mask(sc, R_P0_RFMODE_FTM_RX,
		    B_P0_RFMODE_FTM_RX, 0x333);
		rtwb_phy_write32_mask(sc, R_P1_RFMODE,
		    B_P1_RFMODE_ORI_TXRX_FTM_TX, 0x1233312);
		rtwb_phy_write32_mask(sc, R_P1_RFMODE_FTM_RX,
		    B_P1_RFMODE_FTM_RX, 0x333);
	}
}

/* rtw8852bx_bb_cfg_txrx_path (__rtw8852bx_bb_cfg_txrx_path) */
static void
rtwb_dm_bb_cfg_txrx_path(struct rtwb_softc *sc)
{
	uint8_t rx_path = sc->sc_antenna_rx ? sc->sc_antenna_rx : RF_AB;
	uint8_t rx_nss = sc->sc_rx_nss;

	if (rx_path != RF_AB)
		rx_nss = 1;

	rtwb_dm_bb_ctrl_rx_path(sc, rx_path);
	rtwb_dm_bb_ctrl_rf_mode_rx_path(sc, rx_path);

	if (rx_nss == 1) {
		rtwb_phy_write32_mask(sc, R_RXHT_MCS_LIMIT, B_RXHT_MCS_LIMIT, 0);
		rtwb_phy_write32_mask(sc, R_RXVHT_MCS_LIMIT, B_RXVHT_MCS_LIMIT,
		    0);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHE_MAX_NSS, 0);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHETB_MAX_NSS, 0);
	} else {
		rtwb_phy_write32_mask(sc, R_RXHT_MCS_LIMIT, B_RXHT_MCS_LIMIT, 1);
		rtwb_phy_write32_mask(sc, R_RXVHT_MCS_LIMIT, B_RXVHT_MCS_LIMIT,
		    1);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHE_MAX_NSS, 1);
		rtwb_phy_write32_mask(sc, R_RXHE, B_RXHETB_MAX_NSS, 1);
	}

	rtwb_phy_write32_mask(sc, R_MAC_SEL, B_MAC_SEL_MOD, 0x0);
}

/*
 * rtw89_phy_dm_init. Steps that do nothing on the 8852B are noted in
 * place; rfk_hw_init is NULL for this chip.
 */
void
rtwb_phy_dm_init(struct rtwb_softc *sc)
{
	rtwb_dm_stat_init(sc);
	rtwb_dm_bb_sethw(sc);
	/* rtw89_phy_diag_init: clears software diagnostics only. */
	rtwb_dm_env_monitor_init(sc);
	/* rtw89_phy_nhm_setting_init: no support_noise. */
	rtwb_dm_physts_parsing_init(sc);
	rtwb_dm_dig_init(sc);
	rtwb_dm_cfo_init(sc);
	/* rtw89_phy_bb_wrap_init: no AX hook. */
	rtwb_dm_edcca_init(sc);
	/* rtw89_phy_ch_info_init: no AX hook. */
	rtwb_dm_ul_tb_info_init(sc);
	/*
	 * rtw89_phy_antdiv_init, rtw89_phy_antdiv_set_ant: no antenna
	 * diversity on two-path chips. rtw89_chip_rfe_gpio: NULL.
	 */

	rtwb_phy_init_rf_nctl(sc);
	rtwb_rfk_init(sc);
	rtwb_dm_set_txpwr_ctrl(sc);
	rtwb_dm_power_trim(sc);
	rtwb_dm_bb_cfg_txrx_path(sc);
}
