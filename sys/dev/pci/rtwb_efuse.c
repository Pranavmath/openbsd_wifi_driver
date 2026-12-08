/*	$OpenBSD$	*/

/*
 * Copyright (c) 2026 The rtwb authors
 * Copyright (c) 2019-2022 Realtek Corporation
 *
 * Efuse access for the RTL8852BE. Ported from Linux rtw89 (efuse.c,
 * rtw8852b_common.c), BSD-3-Clause; see if_rtwbreg.h for the license.
 *
 * The efuse is one-time-programmable memory holding the MAC address and
 * per-board calibration. This driver only ever READS it: the single
 * function that issues efuse commands (rtwb_efuse_read_ddv) builds them
 * from an address alone and asserts that no mode bits are set.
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

#define EFUSE_EXTERNALPN_ADDR_AX	0x5EC

/*
 * Layout of the 8852B logical efuse map (struct rtw8852bx_efuse).
 * Only the fields this driver uses are named.
 */
struct rtwb_efuse_tssi_offset {
	uint8_t	cck_tssi[TSSI_CCK_CH_GROUP_NUM];
	uint8_t	bw40_tssi[TSSI_MCS_2G_CH_GROUP_NUM];
	uint8_t	rsvd[7];
	uint8_t	bw40_1s_tssi_5g[TSSI_MCS_5G_CH_GROUP_NUM];
} __packed;

struct rtwb_efuse_map {
	uint8_t	rsvd[0x210];
	struct rtwb_efuse_tssi_offset path_a_tssi;
	uint8_t	rsvd1[10];
	struct rtwb_efuse_tssi_offset path_b_tssi;
	uint8_t	rsvd2[94];
	uint8_t	channel_plan;
	uint8_t	xtal_k;
	uint8_t	rsvd3;
	uint8_t	iqk_lck;
	uint8_t	rsvd4[5];
	uint8_t	misc0;		/* reg_setting, tx/rx_diversity, ... */
	uint8_t	rsvd5;
	uint8_t	misc1;		/* shared_ant, coex_type, ... */
	uint8_t	eeprom_version;
	uint8_t	customer_id;
	uint8_t	tx_bb_swing_2g;
	uint8_t	tx_bb_swing_5g;
	uint8_t	tx_cali_pwr_trk_mode;
	uint8_t	trx_path_selection;
	uint8_t	rfe_type;
	uint8_t	country_code[2];
	uint8_t	rsvd7[3];
	uint8_t	path_a_therm;
	uint8_t	path_b_therm;
	uint8_t	rsvd8[2];
	uint8_t	rx_gain_2g_ofdm;
	uint8_t	rsvd9;
	uint8_t	rx_gain_2g_cck;
	uint8_t	rsvd10;
	uint8_t	rx_gain_5g_low;
	uint8_t	rsvd11;
	uint8_t	rx_gain_5g_mid;
	uint8_t	rsvd12;
	uint8_t	rx_gain_5g_high;
	uint8_t	rsvd13[35];
	uint8_t	path_a_cck_pwr_idx[6];
	uint8_t	path_a_bw40_1tx_pwr_idx[5];
	uint8_t	path_a_pwr_idx_diff[3];
	uint8_t	rsvd14[0xf2];
	uint8_t	mac_addr[ETHER_ADDR_LEN];	/* PCIe variant (e_efuse) */
} __packed;

CTASSERT(sizeof(struct rtwb_efuse_map) <= RTWB_EFUSE_LOG_SIZE);

/*
 * Read `size' bytes of the physical efuse starting at `addr'
 * (rtw89_dump_physical_efuse_map_ddv).
 */
static int
rtwb_efuse_read_ddv(struct rtwb_softc *sc, uint8_t *map, uint32_t addr,
    uint32_t size)
{
	uint32_t ctl, end;
	int error = 0;

	/* rtw89_enable_efuse_pwr_cut_ddv */
	rtwb_write8_set(sc, R_AX_PMC_DBG_CTRL2, B_AX_SYSON_DIS_PMCR_AX_WRMSK);
	rtwb_write16_set(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B14);
	delay(1000);
	rtwb_write16_set(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B15);
	rtwb_write16_clr(sc, R_AX_SYS_ISO_CTRL, B_AX_ISO_EB2CORE);

	for (end = addr + size; addr < end; addr++) {
		/* Read command: address only; mode bits must stay zero. */
		ctl = FIELD_PREP(B_AX_EF_ADDR_MASK, addr);
		KASSERT((ctl & (B_AX_EF_MODE_SEL_MASK | B_AX_EF_DATA_MASK)) == 0);
		rtwb_write32(sc, R_AX_EFUSE_CTRL, ctl);

		if (rtwb_poll32(sc, R_AX_EFUSE_CTRL, B_AX_EF_RDY, B_AX_EF_RDY,
		    1, 1000000, &ctl)) {
			error = EBUSY;
			break;
		}
		*map++ = ctl & 0xff;
	}

	/* rtw89_disable_efuse_pwr_cut_ddv */
	rtwb_write16_set(sc, R_AX_SYS_ISO_CTRL, B_AX_ISO_EB2CORE);
	rtwb_write16_clr(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B15);
	delay(1000);
	rtwb_write16_clr(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B14);
	rtwb_write8_clr(sc, R_AX_PMC_DBG_CTRL2, B_AX_SYSON_DIS_PMCR_AX_WRMSK);

	return error;
}

/*
 * Read the "DAV" efuse through the XTAL serial interface
 * (rtw89_dump_physical_efuse_map_dav). Mode select is written as 0 (read).
 */
static int
rtwb_efuse_read_dav(struct rtwb_softc *sc, uint8_t *map, uint32_t addr,
    uint32_t size)
{
	uint32_t end;
	uint8_t v;
	int error, i;

	for (end = addr + size; addr < end; addr++) {
		if ((error = rtwb_write_xtal_si(sc, XTAL_SI_CTRL, 0x40,
		    FULL_BIT_MASK)) ||
		    (error = rtwb_write_xtal_si(sc, XTAL_SI_LOW_ADDR,
		    addr & 0xff, XTAL_SI_LOW_ADDR_MASK)) ||
		    (error = rtwb_write_xtal_si(sc, XTAL_SI_CTRL, addr >> 8,
		    XTAL_SI_HIGH_ADDR_MASK)) ||
		    (error = rtwb_write_xtal_si(sc, XTAL_SI_CTRL, 0,
		    XTAL_SI_MODE_SEL_MASK)))
			return error;

		for (i = 0; ; i++) {
			error = rtwb_read_xtal_si(sc, XTAL_SI_CTRL, &v);
			if (error == 0 && (v & XTAL_SI_RDY))
				break;
			if (i >= 10000) {
				printf("%s: failed to read dav efuse\n",
				    DEVNAME(sc));
				return ETIMEDOUT;
			}
			delay(1);
		}

		if ((error = rtwb_read_xtal_si(sc, XTAL_SI_READ_VAL, &v)))
			return error;
		*map++ = v;
	}
	return 0;
}

/* rtw89_dump_physical_efuse_map: up to 5 attempts. */
static int
rtwb_efuse_read_phys(struct rtwb_softc *sc, uint8_t *map, uint32_t addr,
    uint32_t size, int dav)
{
	int error = 0, retry;

	for (retry = 0; retry < 5; retry++) {
		error = dav ? rtwb_efuse_read_dav(sc, map, addr, size) :
		    rtwb_efuse_read_ddv(sc, map, addr, size);
		if (error == 0)
			return 0;
		printf("%s: efuse read (dav=%d) failed, retrying (%d)\n",
		    DEVNAME(sc), dav, retry);
	}
	return error;
}

/*
 * Decode the physical map's packed (header, word-enable, data) records
 * into the logical map (rtw89_dump_logical_efuse_map).
 */
static int
rtwb_efuse_phys_to_log(const uint8_t *phy, uint32_t phy_size,
    uint8_t *log, uint32_t log_size)
{
	uint32_t pi = RTWB_EFUSE_SEC_CTRL, li;
	uint8_t hdr1, hdr2, blk, word_en;
	int i;

	while (pi < phy_size - RTWB_EFUSE_SEC_CTRL) {
		hdr1 = phy[pi];
		hdr2 = phy[pi + 1];
		if (hdr1 == 0xff || hdr2 == 0xff)
			break;

		blk = ((hdr2 & 0xf0) >> 4) | ((hdr1 & 0x0f) << 4);
		word_en = hdr2 & 0xf;
		pi += 2;

		for (i = 0; i < 4; i++) {
			if (word_en & (1 << i))
				continue;	/* word not present */

			li = (blk << 3) + (i << 1);
			if (pi + 1 > phy_size - RTWB_EFUSE_SEC_CTRL - 1 ||
			    li + 1 > log_size)
				return EINVAL;

			log[li] = phy[pi];
			log[li + 1] = phy[pi + 1];
			pi += 2;
		}
	}
	return 0;
}

/* rtw89_efuse_read_fw_secure_ax (detection only; see rtwb_fw.c) */
int
rtwb_efuse_read_fw_secure(struct rtwb_softc *sc)
{
	uint8_t map[2];
	int error;

	error = rtwb_efuse_read_phys(sc, map, EFUSE_EXTERNALPN_ADDR_AX,
	    sizeof(map), 0);
	if (error) {
		printf("%s: failed to read secure boot info\n", DEVNAME(sc));
		return error;
	}

	/*
	 * Unprogrammed (0xff 0xff) means no secure boot. Anything else may
	 * mean a signed-firmware configuration, which this driver does not
	 * implement; flag it so firmware download refuses to proceed.
	 */
	sc->sc_fw_sec.secure_boot = !(map[0] == 0xff && map[1] == 0xff);
	return 0;
}

/* _decode_efuse_gain: two signed 4-bit gains; 0xff means unprogrammed. */
static int
rtwb_efuse_decode_gain(uint8_t data, int8_t *high, int8_t *low)
{
	if (high)
		*high = (int8_t)(data & 0xf0) >> 4;
	if (low)
		*low = (int8_t)(data << 4) >> 4;

	return data != 0xff;
}

/* rtw8852bx_efuse_parsing_gain_offset */
static void
rtwb_efuse_parse_gain_offset(struct rtwb_softc *sc,
    const struct rtwb_efuse_map *map)
{
	struct rtwb_phy_efuse_gain *gain = &sc->sc_efuse_gain;
	int valid = 0;

	valid |= rtwb_efuse_decode_gain(map->rx_gain_2g_cck,
	    &gain->offset[RF_PATH_A][RTW89_GAIN_OFFSET_2G_CCK],
	    &gain->offset[RF_PATH_B][RTW89_GAIN_OFFSET_2G_CCK]);
	valid |= rtwb_efuse_decode_gain(map->rx_gain_2g_ofdm,
	    &gain->offset[RF_PATH_A][RTW89_GAIN_OFFSET_2G_OFDM],
	    &gain->offset[RF_PATH_B][RTW89_GAIN_OFFSET_2G_OFDM]);
	valid |= rtwb_efuse_decode_gain(map->rx_gain_5g_low,
	    &gain->offset[RF_PATH_A][RTW89_GAIN_OFFSET_5G_LOW],
	    &gain->offset[RF_PATH_B][RTW89_GAIN_OFFSET_5G_LOW]);
	valid |= rtwb_efuse_decode_gain(map->rx_gain_5g_mid,
	    &gain->offset[RF_PATH_A][RTW89_GAIN_OFFSET_5G_MID],
	    &gain->offset[RF_PATH_B][RTW89_GAIN_OFFSET_5G_MID]);
	valid |= rtwb_efuse_decode_gain(map->rx_gain_5g_high,
	    &gain->offset[RF_PATH_A][RTW89_GAIN_OFFSET_5G_HIGH],
	    &gain->offset[RF_PATH_B][RTW89_GAIN_OFFSET_5G_HIGH]);

	gain->offset_valid = valid;
}

/* rtw8852bx_efuse_parsing_tssi */
static void
rtwb_efuse_parse_tssi(struct rtwb_softc *sc, const struct rtwb_efuse_map *map)
{
	struct rtwb_tssi_info *tssi = &sc->sc_rfk.tssi;
	const struct rtwb_efuse_tssi_offset *ofst[] = {
		&map->path_a_tssi, &map->path_b_tssi
	};
	int i;

	tssi->thermal[RF_PATH_A] = map->path_a_therm;
	tssi->thermal[RF_PATH_B] = map->path_b_therm;

	for (i = 0; i < RTWB_RF_PATH_NUM; i++) {
		memcpy(tssi->tssi_cck[i], ofst[i]->cck_tssi,
		    sizeof(ofst[i]->cck_tssi));
		memcpy(tssi->tssi_mcs[i], ofst[i]->bw40_tssi,
		    sizeof(ofst[i]->bw40_tssi));
		memcpy(tssi->tssi_mcs[i] + TSSI_MCS_2G_CH_GROUP_NUM,
		    ofst[i]->bw40_1s_tssi_5g, sizeof(ofst[i]->bw40_1s_tssi_5g));
	}
}

/* __rtw8852bx_read_efuse */
static void
rtwb_efuse_parse_log_map(struct rtwb_softc *sc)
{
	struct rtwb_efuse *ef = &sc->sc_efuse;
	const struct rtwb_efuse_map *map = (const void *)ef->log_map;

	ef->country_code[0] = map->country_code[0];
	ef->country_code[1] = map->country_code[1];
	rtwb_efuse_parse_tssi(sc, map);
	rtwb_efuse_parse_gain_offset(sc, map);
	memcpy(ef->addr, map->mac_addr, ETHER_ADDR_LEN);
	ef->rfe_type = map->rfe_type;
	ef->xtal_cap = map->xtal_k;
}

/* rtw8852bx_phycap_parsing_tssi */
static void
rtwb_efuse_parse_tssi_trim(struct rtwb_softc *sc)
{
	/* Addresses are in decreasing order. */
	static const uint32_t tssi_trim_addr[RTWB_RF_PATH_NUM] = {
		0x5D6, 0x5AB
	};
	struct rtwb_tssi_info *tssi = &sc->sc_rfk.tssi;
	const uint8_t *phycap_map = sc->sc_efuse.phycap_map;
	uint32_t ofst;
	int i, j, pg = 0;

	for (i = 0; i < RTWB_RF_PATH_NUM; i++) {
		for (j = 0; j < TSSI_TRIM_CH_GROUP_NUM; j++) {
			ofst = tssi_trim_addr[i] - RTWB_PHYCAP_ADDR - j;
			tssi->tssi_trim[i][j] = phycap_map[ofst];
			if (phycap_map[ofst] != 0xff)
				pg = 1;
		}
	}

	if (!pg) {
		memset(tssi->tssi_trim, 0, sizeof(tssi->tssi_trim));
		DPRINTF(("%s: [TSSI][TRIM] no PG, set all trim info to 0\n",
		    DEVNAME(sc)));
	}
}

/* rtw8852bx_phycap_parsing_thermal_trim */
static void
rtwb_efuse_parse_thermal_trim(struct rtwb_softc *sc)
{
	static const uint32_t thm_trim_addr[RTWB_RF_PATH_NUM] = {
		0x5DF, 0x5DC
	};
	struct rtwb_power_trim_info *info = &sc->sc_pwr_trim;
	const uint8_t *phycap_map = sc->sc_efuse.phycap_map;
	int i;

	for (i = 0; i < RTWB_RF_PATH_NUM; i++) {
		info->thermal_trim[i] =
		    phycap_map[thm_trim_addr[i] - RTWB_PHYCAP_ADDR];
		if (info->thermal_trim[i] != 0xff)
			info->pg_thermal_trim = 1;
	}
}

/* rtw8852bx_phycap_parsing_pa_bias_trim */
static void
rtwb_efuse_parse_pa_bias_trim(struct rtwb_softc *sc)
{
	static const uint32_t pabias_trim_addr[RTWB_RF_PATH_NUM] = {
		0x5DE, 0x5DB
	};
	struct rtwb_power_trim_info *info = &sc->sc_pwr_trim;
	const uint8_t *phycap_map = sc->sc_efuse.phycap_map;
	int i;

	for (i = 0; i < RTWB_RF_PATH_NUM; i++) {
		info->pa_bias_trim[i] =
		    phycap_map[pabias_trim_addr[i] - RTWB_PHYCAP_ADDR];
		if (info->pa_bias_trim[i] != 0xff)
			info->pg_pa_bias_trim = 1;
	}
}

/* rtw8852bx_phycap_parsing_gain_comp */
static void
rtwb_efuse_parse_gain_comp(struct rtwb_softc *sc)
{
	static const uint32_t comp_addrs[][RTW89_SUBBAND_2GHZ_5GHZ_NR] = {
		{ 0x5BB, 0x5BA, 0, 0x5B9, 0x5B8 },
		{ 0x590, 0x58F, 0, 0x58E, 0x58D },
	};
	struct rtwb_phy_efuse_gain *gain = &sc->sc_efuse_gain;
	const uint8_t *phycap_map = sc->sc_efuse.phycap_map;
	int valid = 0;
	int path, i;
	uint8_t data;

	for (path = 0; path < 2; path++)
		for (i = 0; i < RTW89_SUBBAND_2GHZ_5GHZ_NR; i++) {
			if (comp_addrs[path][i] == 0)
				continue;

			data = phycap_map[comp_addrs[path][i] -
			    RTWB_PHYCAP_ADDR];
			valid |= rtwb_efuse_decode_gain(data, NULL,
			    &gain->comp[path][i]);
		}

	gain->comp_valid = valid;
}

/*
 * rtw89_parse_efuse_map_ax + rtw89_parse_phycap_map_ax. Requires the MAC
 * to be powered on.
 */
int
rtwb_efuse_parse(struct rtwb_softc *sc)
{
	struct rtwb_efuse *ef = &sc->sc_efuse;
	uint8_t *phy, *dav;
	int error;

	if (rtwb_read16(sc, R_AX_SYS_WL_EFUSE_CTRL) & B_AX_AUTOLOAD_SUS)
		ef->valid = 1;
	else
		printf("%s: failed to check efuse autoload\n", DEVNAME(sc));

	phy = malloc(RTWB_EFUSE_PHY_SIZE, M_DEVBUF, M_WAITOK);
	dav = malloc(RTWB_EFUSE_DAV_PHY_SIZE, M_DEVBUF, M_WAITOK);

	error = rtwb_efuse_read_phys(sc, phy, 0, RTWB_EFUSE_PHY_SIZE, 0);
	if (error) {
		printf("%s: failed to read efuse physical map\n", DEVNAME(sc));
		goto out;
	}
	error = rtwb_efuse_read_phys(sc, dav, 0, RTWB_EFUSE_DAV_PHY_SIZE, 1);
	if (error) {
		printf("%s: failed to read efuse dav map\n", DEVNAME(sc));
		goto out;
	}

	memset(ef->log_map, 0xff, sizeof(ef->log_map));
	error = rtwb_efuse_phys_to_log(phy, RTWB_EFUSE_PHY_SIZE,
	    ef->log_map, RTWB_EFUSE_LOG_SIZE);
	if (error) {
		printf("%s: corrupt efuse logical map\n", DEVNAME(sc));
		goto out;
	}
	/*
	 * rtw89 decodes the DAV map with the main map's size limits; we bound
	 * it by the real buffer sizes instead, and don't fail on it.
	 */
	if (rtwb_efuse_phys_to_log(dav, RTWB_EFUSE_DAV_PHY_SIZE,
	    ef->log_map + RTWB_EFUSE_LOG_SIZE, RTWB_EFUSE_DAV_LOG_SIZE))
		printf("%s: corrupt efuse dav map\n", DEVNAME(sc));
	rtwb_efuse_parse_log_map(sc);

	error = rtwb_efuse_read_phys(sc, ef->phycap_map, RTWB_PHYCAP_ADDR,
	    RTWB_PHYCAP_SIZE, 0);
	if (error) {
		printf("%s: failed to read phycap map\n", DEVNAME(sc));
		goto out;
	}
	/* rtw8852bx_phycap_parsing_power_cal */
	if (ef->phycap_map[RTWB_PWR_K_CHK_OFFSET - RTWB_PHYCAP_ADDR] ==
	    RTWB_PWR_K_CHK_VALUE)
		ef->power_k_valid = 1;
	rtwb_efuse_parse_tssi_trim(sc);
	rtwb_efuse_parse_thermal_trim(sc);
	rtwb_efuse_parse_pa_bias_trim(sc);
	rtwb_efuse_parse_gain_comp(sc);
out:
	free(dav, M_DEVBUF, RTWB_EFUSE_DAV_PHY_SIZE);
	free(phy, M_DEVBUF, RTWB_EFUSE_PHY_SIZE);
	return error;
}
