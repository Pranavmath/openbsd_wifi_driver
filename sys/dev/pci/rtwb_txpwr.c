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
 * TX power: tables from the firmware file's TXPWR elements, regulatory
 * selection and the per-channel TX power registers (rtw89 fw.c
 * rtw89_load_rfe_data_from_fw, regd.c, phy.c rtw89_phy_set_txpwr_*,
 * rtw8852b_common.c __rtw8852bx_set_txpwr).
 *
 * Every value programmed is the minimum of the regulatory limit for the
 * channel, the SAR limit and the TPE constraint, exactly as rtw89
 * computes it. rtwb has no regulatory stack and no SAR source: the
 * regulation comes from the country programmed in the efuse, else the
 * worldwide (WW) one, which is what rtw89 uses until a country is set.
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

/* rtw8852b_chip_info txpwr_factor_{bb,rf,mac}: 1/8, 1/4, 1/2 dB units */
#define RTWB_TXPWR_FACTOR_BB	3
#define RTWB_TXPWR_FACTOR_RF	2
#define RTWB_TXPWR_FACTOR_MAC	1

#define RTWB_SAR_TXPWR_MAC_MAX	63	/* RTW89_SAR_TXPWR_MAC_MAX */

/* Firmware TXPWR element entries (fw.h), little-endian, packed. */
struct rtwb_fw_txpwr_byrate_entry {
	uint8_t		band;
	uint8_t		nss;
	uint8_t		rs;
	uint8_t		shf;
	uint8_t		len;
	uint32_t	data;
	uint8_t		bw;
	uint8_t		ofdma;
} __packed;

struct rtwb_fw_txpwr_lmt_entry {	/* rtw89_fw_txpwr_lmt_{2,5}ghz_entry */
	uint8_t		bw;
	uint8_t		nt;
	uint8_t		rs;
	uint8_t		bf;
	uint8_t		regd;
	uint8_t		ch_idx;
	int8_t		v;
} __packed;

/* rtw89_fw_txpwr_lmt_ru_{2,5}ghz_entry */
struct rtwb_fw_txpwr_lmt_ru_entry {
	uint8_t		ru;
	uint8_t		nt;
	uint8_t		regd;
	uint8_t		ch_idx;
	int8_t		v;
} __packed;

struct rtwb_fw_tx_shape_lmt_entry {
	uint8_t		band;
	uint8_t		tx_shape_rs;
	uint8_t		regd;
	uint8_t		v;
	uint8_t		reg6_pwr;
} __packed;

/* TX power limit pages (phy.h struct rtw89_txpwr_limit_ax / _ru_ax). */
struct rtwb_txpwr_limit {
	int8_t		cck_20m[RTW89_BF_NUM];
	int8_t		cck_40m[RTW89_BF_NUM];
	int8_t		ofdm[RTW89_BF_NUM];
	int8_t		mcs_20m[RTW89_BW20_SEC_NUM_AX][RTW89_BF_NUM];
	int8_t		mcs_40m[RTW89_BW40_SEC_NUM_AX][RTW89_BF_NUM];
	int8_t		mcs_80m[RTW89_BW80_SEC_NUM_AX][RTW89_BF_NUM];
	int8_t		mcs_160m[RTW89_BF_NUM];
	int8_t		mcs_40m_0p5[RTW89_BF_NUM];
	int8_t		mcs_40m_2p5[RTW89_BF_NUM];
};
CTASSERT(sizeof(struct rtwb_txpwr_limit) == RTW89_TXPWR_LMT_PAGE_SIZE_AX);

struct rtwb_txpwr_limit_ru {
	int8_t		ru26[RTW89_RU_SEC_NUM_AX];
	int8_t		ru52[RTW89_RU_SEC_NUM_AX];
	int8_t		ru106[RTW89_RU_SEC_NUM_AX];
};
CTASSERT(sizeof(struct rtwb_txpwr_limit_ru) ==
    RTW89_TXPWR_LMT_RU_PAGE_SIZE_AX);

struct rtwb_rate_desc {			/* struct rtw89_rate_desc */
	uint8_t		nss;
	uint8_t		rs;
	uint8_t		ofdma;
	uint8_t		idx;
};

struct rtwb_sar_parm {			/* struct rtw89_sar_parm */
	uint32_t	center_freq;
	uint8_t		ntx;
	int		force_path;
	int		path;
};

/* rtw89_ww_regd */
static const struct rtwb_regd rtwb_ww_regd = {
	"00", { RTW89_WW, RTW89_WW, RTW89_WW }
};

/* rtw89_rs_idx_num_ax / rtw89_rs_nss_num_ax */
static const uint8_t rtwb_rs_idx_num[] = {
	[RTW89_RS_CCK] = RTW89_RATE_CCK_NUM,
	[RTW89_RS_OFDM] = RTW89_RATE_OFDM_NUM,
	[RTW89_RS_MCS] = RTW89_RATE_MCS_NUM_AX,
	[RTW89_RS_HEDCM] = RTW89_RATE_HEDCM_NUM,
	[RTW89_RS_OFFSET] = RTW89_RATE_OFFSET_NUM_AX,
};
static const uint8_t rtwb_rs_nss_num[] = {
	[RTW89_RS_CCK] = 1,
	[RTW89_RS_OFDM] = 1,
	[RTW89_RS_MCS] = RTW89_NSS_NUM,
	[RTW89_RS_HEDCM] = RTW89_NSS_HEDCM_NUM,
	[RTW89_RS_OFFSET] = 1,
};

static inline int8_t
rtwb_txpwr_rf_to_mac(int8_t txpwr_rf)		/* rtw89_phy_txpwr_rf_to_mac */
{
	return txpwr_rf >> (RTWB_TXPWR_FACTOR_RF - RTWB_TXPWR_FACTOR_MAC);
}

static inline int16_t
rtwb_txpwr_mac_to_bb(int8_t txpwr_mac)		/* rtw89_phy_txpwr_mac_to_bb */
{
	return txpwr_mac << (RTWB_TXPWR_FACTOR_BB - RTWB_TXPWR_FACTOR_MAC);
}

static inline int8_t
rtwb_txpwr_dbm_to_mac(int8_t dbm)		/* rtw89_phy_txpwr_dbm_to_mac */
{
	int16_t v = dbm << RTWB_TXPWR_FACTOR_MAC;

	return MIN(MAX(v, -64), 63);
}

void
rtwb_txpwr_free(struct rtwb_softc *sc)
{
	struct rtwb_txpwr_info *txp = sc->sc_txpwr;

	if (txp == NULL)
		return;
	free(txp->regd_map, M_DEVBUF, txp->regd_nr * sizeof(*txp->regd_map));
	free(txp, M_DEVBUF, sizeof(*txp));
	sc->sc_txpwr = NULL;
}

/*
 * rtw89_txpwr_entcpy and __fw_txpwr_entry_acceptable: copy the part of a
 * firmware entry that `entry' knows; a longer entry is only accepted if
 * its unknown tail is zero. Like rtw89, `entry' is not cleared between
 * entries.
 */
static int
rtwb_txpwr_entcpy(void *entry, size_t size, const uint8_t *cursor,
    const struct rtwb_txpwr_conf *conf)
{
	size_t i;

	memcpy(entry, cursor, MIN(size, conf->ent_sz));
	for (i = size; i < conf->ent_sz; i++) {
		if (cursor[i] != 0)
			return 0;
	}
	return 1;
}

#define RTWB_TXPWR_CONF_END(conf)	\
	((conf)->data + (conf)->num_ents * (conf)->ent_sz)

/* rtw89_phy_raw_byr_seek */
static int8_t *
rtwb_txpwr_raw_byr_seek(struct rtwb_txpwr_byrate *head,
    const struct rtwb_rate_desc *desc)
{
	switch (desc->rs) {
	case RTW89_RS_CCK:
		return &head->cck[desc->idx];
	case RTW89_RS_OFDM:
		return &head->ofdm[desc->idx];
	case RTW89_RS_MCS:
		return &head->mcs[desc->ofdma][desc->nss][desc->idx];
	case RTW89_RS_HEDCM:
		return &head->hedcm[desc->ofdma][desc->nss][desc->idx];
	case RTW89_RS_OFFSET:
		return &head->offset[desc->idx];
	default:
		return &head->trap;
	}
}

/* fw_txpwr_byrate_entry_valid */
static int
rtwb_txpwr_byrate_entry_valid(const struct rtwb_fw_txpwr_byrate_entry *e)
{
	if (e->band >= RTW89_BAND_NUM || e->bw >= RTW89_BYR_BW_NUM)
		return 0;

	switch (e->rs) {
	case RTW89_RS_CCK:
		return e->shf + e->len <= RTW89_RATE_CCK_NUM;
	case RTW89_RS_OFDM:
		return e->shf + e->len <= RTW89_RATE_OFDM_NUM;
	case RTW89_RS_MCS:
		return e->shf + e->len <= __RTW89_RATE_MCS_NUM &&
		    e->nss < RTW89_NSS_NUM && e->ofdma < RTW89_OFDMA_NUM;
	case RTW89_RS_HEDCM:
		return e->shf + e->len <= RTW89_RATE_HEDCM_NUM &&
		    e->nss < RTW89_NSS_HEDCM_NUM && e->ofdma < RTW89_OFDMA_NUM;
	case RTW89_RS_OFFSET:
		return e->shf + e->len <= __RTW89_RATE_OFFSET_NUM;
	default:
		return 0;
	}
}

/* rtw89_fw_load_txpwr_byrate (via rtw89_load_txpwr_table) */
static void
rtwb_txpwr_load_byrate(struct rtwb_txpwr_info *txp)
{
	const struct rtwb_txpwr_conf *conf = &txp->conf[RTWB_TXPWR_BYRATE];
	struct rtwb_fw_txpwr_byrate_entry entry;
	struct rtwb_txpwr_byrate *head;
	struct rtwb_rate_desc desc;
	const uint8_t *cursor;
	uint32_t data;
	int i;

	memset(&entry, 0, sizeof(entry));
	memset(&desc, 0, sizeof(desc));
	for (cursor = conf->data; cursor < RTWB_TXPWR_CONF_END(conf);
	    cursor += conf->ent_sz) {
		if (!rtwb_txpwr_entcpy(&entry, sizeof(entry), cursor, conf) ||
		    !rtwb_txpwr_byrate_entry_valid(&entry))
			continue;

		head = &txp->byr[entry.band][entry.bw];
		data = letoh32(entry.data);
		desc.ofdma = entry.ofdma;
		desc.nss = entry.nss;
		desc.rs = entry.rs;
		for (i = 0; i < entry.len; i++, data >>= 8) {
			desc.idx = entry.shf + i;
			*rtwb_txpwr_raw_byr_seek(head, &desc) = data & 0xff;
		}
	}
}

/* rtw89_fw_load_txpwr_lmt_2ghz with fw_txpwr_lmt_2ghz_entry_valid */
static void
rtwb_txpwr_load_lmt_2ghz(struct rtwb_txpwr_info *txp)
{
	const struct rtwb_txpwr_conf *conf = &txp->conf[RTWB_TXPWR_LMT_2GHZ];
	struct rtwb_fw_txpwr_lmt_entry e;
	const uint8_t *cursor;

	memset(&e, 0, sizeof(e));
	for (cursor = conf->data; cursor < RTWB_TXPWR_CONF_END(conf);
	    cursor += conf->ent_sz) {
		if (!rtwb_txpwr_entcpy(&e, sizeof(e), cursor, conf))
			continue;
		if (e.bw >= RTW89_2G_BW_NUM || e.nt >= RTW89_NTX_NUM ||
		    e.rs >= RTW89_RS_LMT_NUM || e.bf >= RTW89_BF_NUM ||
		    e.regd >= RTW89_REGD_NUM || e.ch_idx >= RTW89_2G_CH_NUM)
			continue;

		txp->lmt_2ghz[e.bw][e.nt][e.rs][e.bf][e.regd][e.ch_idx] = e.v;
	}
}

/* rtw89_fw_load_txpwr_lmt_5ghz with fw_txpwr_lmt_5ghz_entry_valid */
static void
rtwb_txpwr_load_lmt_5ghz(struct rtwb_txpwr_info *txp)
{
	const struct rtwb_txpwr_conf *conf = &txp->conf[RTWB_TXPWR_LMT_5GHZ];
	struct rtwb_fw_txpwr_lmt_entry e;
	const uint8_t *cursor;

	memset(&e, 0, sizeof(e));
	for (cursor = conf->data; cursor < RTWB_TXPWR_CONF_END(conf);
	    cursor += conf->ent_sz) {
		if (!rtwb_txpwr_entcpy(&e, sizeof(e), cursor, conf))
			continue;
		if (e.bw >= RTW89_5G_BW_NUM || e.nt >= RTW89_NTX_NUM ||
		    e.rs >= RTW89_RS_LMT_NUM || e.bf >= RTW89_BF_NUM ||
		    e.regd >= RTW89_REGD_NUM || e.ch_idx >= RTW89_5G_CH_NUM)
			continue;

		txp->lmt_5ghz[e.bw][e.nt][e.rs][e.bf][e.regd][e.ch_idx] = e.v;
	}
}

/* rtw89_fw_load_txpwr_lmt_ru_2ghz with fw_txpwr_lmt_ru_2ghz_entry_valid */
static void
rtwb_txpwr_load_lmt_ru_2ghz(struct rtwb_txpwr_info *txp)
{
	const struct rtwb_txpwr_conf *conf =
	    &txp->conf[RTWB_TXPWR_LMT_RU_2GHZ];
	struct rtwb_fw_txpwr_lmt_ru_entry e;
	const uint8_t *cursor;

	memset(&e, 0, sizeof(e));
	for (cursor = conf->data; cursor < RTWB_TXPWR_CONF_END(conf);
	    cursor += conf->ent_sz) {
		if (!rtwb_txpwr_entcpy(&e, sizeof(e), cursor, conf))
			continue;
		if (e.ru >= RTW89_RU_NUM || e.nt >= RTW89_NTX_NUM ||
		    e.regd >= RTW89_REGD_NUM || e.ch_idx >= RTW89_2G_CH_NUM)
			continue;

		txp->lmt_ru_2ghz[e.ru][e.nt][e.regd][e.ch_idx] = e.v;
	}
}

/* rtw89_fw_load_txpwr_lmt_ru_5ghz with fw_txpwr_lmt_ru_5ghz_entry_valid */
static void
rtwb_txpwr_load_lmt_ru_5ghz(struct rtwb_txpwr_info *txp)
{
	const struct rtwb_txpwr_conf *conf =
	    &txp->conf[RTWB_TXPWR_LMT_RU_5GHZ];
	struct rtwb_fw_txpwr_lmt_ru_entry e;
	const uint8_t *cursor;

	memset(&e, 0, sizeof(e));
	for (cursor = conf->data; cursor < RTWB_TXPWR_CONF_END(conf);
	    cursor += conf->ent_sz) {
		if (!rtwb_txpwr_entcpy(&e, sizeof(e), cursor, conf))
			continue;
		if (e.ru >= RTW89_RU_NUM || e.nt >= RTW89_NTX_NUM ||
		    e.regd >= RTW89_REGD_NUM || e.ch_idx >= RTW89_5G_CH_NUM)
			continue;

		txp->lmt_ru_5ghz[e.ru][e.nt][e.regd][e.ch_idx] = e.v;
	}
}

/* rtw89_fw_load_tx_shape_lmt with fw_tx_shape_lmt_entry_valid */
static void
rtwb_txpwr_load_tx_shape_lmt(struct rtwb_txpwr_info *txp)
{
	const struct rtwb_txpwr_conf *conf =
	    &txp->conf[RTWB_TXPWR_TX_SHAPE_LMT];
	struct rtwb_fw_tx_shape_lmt_entry e;
	const uint8_t *cursor;

	memset(&e, 0, sizeof(e));
	for (cursor = conf->data; cursor < RTWB_TXPWR_CONF_END(conf);
	    cursor += conf->ent_sz) {
		if (!rtwb_txpwr_entcpy(&e, sizeof(e), cursor, conf))
			continue;
		if (e.band >= RTW89_BAND_NUM ||
		    e.tx_shape_rs >= RTW89_RS_TX_SHAPE_NUM ||
		    e.regd >= RTW89_REGD_NUM ||
		    e.reg6_pwr >= NUM_OF_RTW89_REG_6GHZ_POWER)
			continue;

		txp->tx_shape_lmt[e.band][e.tx_shape_rs][e.regd][e.reg6_pwr] =
		    e.v;
	}
}

/* rtw89_regd_find_reg_by_name */
static const struct rtwb_regd *
rtwb_regd_find_reg_by_name(struct rtwb_txpwr_info *txp, const char *alpha2)
{
	u_int i;

	for (i = 0; i < txp->regd_nr; i++) {
		if (memcmp(txp->regd_map[i].alpha2, alpha2, 2) == 0)
			return &txp->regd_map[i];
	}
	return &rtwb_ww_regd;
}

/*
 * rtw89_core_setup_rfe_parms (rtw89_load_rfe_data_from_fw) and the
 * regulatory setup (rtw89_regd_setup, rtw89_regd_init_hint).
 *
 * rtw89 takes a country programmed in the efuse; otherwise it follows
 * the wireless stack, which starts at the world domain "00" and maps to
 * rtw89_ww_regd. rtwb has no stack country, so it stays there.
 *
 * The TX shape RU limits are not expanded: only the 8852C/BE chips read
 * them. DA limits are never taken (see rtwb_fw_elm_handle).
 */
int
rtwb_txpwr_init(struct rtwb_softc *sc)
{
	struct rtwb_txpwr_info *txp = sc->sc_txpwr;
	const uint8_t *cc = sc->sc_efuse.country_code;

	rtwb_txpwr_load_byrate(txp);
	rtwb_txpwr_load_lmt_2ghz(txp);
	rtwb_txpwr_load_lmt_5ghz(txp);
	rtwb_txpwr_load_lmt_ru_2ghz(txp);
	rtwb_txpwr_load_lmt_ru_5ghz(txp);
	rtwb_txpwr_load_tx_shape_lmt(txp);

	/*
	 * rtw89_regd_setup_reg_rules: a PCIe device follows ETSI limits for
	 * the UK unless the ACPI DSM REG_RULES_EN function says otherwise;
	 * rtwb evaluates no ACPI methods.
	 */
	txp->txpwr_uk_follow_etsi = 1;
	txp->regd = rtwb_regd_find_reg_by_name(txp, (const char *)cc);

	DPRINTF(("%s: efuse country %02x%02x, regulatory %s: 2G %u, 5G %u\n",
	    DEVNAME(sc), cc[0], cc[1], txp->regd->alpha2,
	    txp->regd->txpwr_regd[RTW89_BAND_2G],
	    txp->regd->txpwr_regd[RTW89_BAND_5G]));
	return 0;
}

/* rtw89_regd_get */
static uint8_t
rtwb_regd_get(struct rtwb_softc *sc, uint8_t band)
{
	struct rtwb_txpwr_info *txp = sc->sc_txpwr;
	uint8_t txpwr_regd = txp->regd->txpwr_regd[band];

	if (txp->txpwr_uk_follow_etsi && txpwr_regd == RTW89_UK)
		return RTW89_ETSI;

	return txpwr_regd;
}

/*
 * rtw89_query_sar. rtwb has no SAR source (RTW89_SAR_SOURCE_NONE), so
 * nothing is limited here. This is where a platform SAR limit plugs in:
 * on bare metal rtw89 reads the ACPI RWRD/RWSI/RWGS methods of the
 * card's node (rtw89_sar_cfg_acpi; see tools/rtwbt/sarssdt.py) and
 * returns, in MAC units, the per-subband limit of the selected table and
 * regulation for sar_parm->center_freq (per path with support_sar_by_ant,
 * with the 2TX downgrade for sar_parm->ntx).
 */
static int8_t
rtwb_txpwr_query_sar(struct rtwb_softc *sc,
    const struct rtwb_sar_parm *sar_parm)
{
	return RTWB_SAR_TXPWR_MAC_MAX;
}

/*
 * rtw89_phy_get_tpe_constraint: the Transmit Power Envelope only
 * constrains 6 GHz, which the 8852B does not have.
 */
static int8_t
rtwb_txpwr_tpe_constraint(uint8_t band)
{
	return rtwb_txpwr_dbm_to_mac(INT8_MAX);
}

/* rtw89_phy_read_txpwr_byrate */
static int8_t
rtwb_txpwr_read_byrate(struct rtwb_softc *sc, uint8_t band, uint8_t bw,
    const struct rtwb_rate_desc *desc)
{
	struct rtwb_txpwr_byrate *head;

	if (desc->rs == RTW89_RS_CCK)
		band = RTW89_BAND_2G;

	head = &sc->sc_txpwr->byr[band][bw];
	return rtwb_txpwr_rf_to_mac(*rtwb_txpwr_raw_byr_seek(head, desc));
}

/* rtw89_channel_to_idx (2 and 5 GHz) */
static uint8_t
rtwb_txpwr_channel_to_idx(struct rtwb_softc *sc, uint8_t channel)
{
	if (channel >= 1 && channel <= 14)
		return channel - 1;
	if (channel >= 36 && channel <= 64)
		return (channel - 36) / 2;
	if (channel >= 100 && channel <= 144)
		return ((channel - 100) / 2) + 15;
	if (channel >= 149 && channel <= 177)
		return ((channel - 149) / 2) + 38;

	printf("%s: unknown channel: %d\n", DEVNAME(sc), channel);
	return 0;
}

/*
 * rtw89_phy_read_txpwr_limit: the regulation's limit, else the WW one.
 * The antenna gain (DA) branch is omitted: rtw89_can_apply_ant_gain
 * needs DA tables, which this firmware does not carry, and an ACPI
 * antenna gain table.
 */
static int8_t
rtwb_txpwr_read_limit(struct rtwb_softc *sc, uint8_t band, uint8_t bw,
    uint8_t ntx, uint8_t rs, uint8_t bf, uint8_t ch)
{
	struct rtwb_txpwr_info *txp = sc->sc_txpwr;
	uint8_t ch_idx = rtwb_txpwr_channel_to_idx(sc, ch);
	uint8_t regd = rtwb_regd_get(sc, band);
	struct rtwb_sar_parm sar_parm = {
		.center_freq = ieee80211_ieee2mhz(ch, band == RTW89_BAND_2G ?
		    IEEE80211_CHAN_2GHZ : IEEE80211_CHAN_5GHZ),
		.ntx = ntx,
	};
	int8_t lmt, sar, cstr;

	switch (band) {
	case RTW89_BAND_2G:
		if (bw >= RTW89_2G_BW_NUM)
			goto badbw;
		lmt = txp->lmt_2ghz[bw][ntx][rs][bf][regd][ch_idx];
		if (lmt == 0)
			lmt = txp->lmt_2ghz[bw][ntx][rs][bf][RTW89_WW][ch_idx];
		break;
	case RTW89_BAND_5G:
		if (bw >= RTW89_5G_BW_NUM)
			goto badbw;
		lmt = txp->lmt_5ghz[bw][ntx][rs][bf][regd][ch_idx];
		if (lmt == 0)
			lmt = txp->lmt_5ghz[bw][ntx][rs][bf][RTW89_WW][ch_idx];
		break;
	default:
		goto badbw;
	}

	lmt = rtwb_txpwr_rf_to_mac(lmt);
	sar = rtwb_txpwr_query_sar(sc, &sar_parm);
	cstr = rtwb_txpwr_tpe_constraint(band);

	return MIN(MIN(lmt, sar), cstr);

badbw:
	printf("%s: invalid band %u bandwidth %u\n", DEVNAME(sc), band, bw);
	return 0;
}

/* __fill_txpwr_limit_nonbf_bf */
static void
rtwb_txpwr_fill_nonbf_bf(struct rtwb_softc *sc, int8_t *ptr, uint8_t band,
    uint8_t bw, uint8_t ntx, uint8_t rs, uint8_t ch)
{
	int i;

	for (i = 0; i < RTW89_BF_NUM; i++)
		ptr[i] = rtwb_txpwr_read_limit(sc, band, bw, ntx, rs, i, ch);
}

/* rtw89_phy_fill_txpwr_limit_20m_ax */
static void
rtwb_txpwr_fill_limit_20m(struct rtwb_softc *sc,
    struct rtwb_txpwr_limit *lmt, uint8_t band, uint8_t ntx, uint8_t ch)
{
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->cck_20m, band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_CCK, ch);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->cck_40m, band,
	    RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_CCK, ch);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->ofdm, band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_OFDM, ch);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->mcs_20m[0], band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_MCS, ch);
}

/* rtw89_phy_fill_txpwr_limit_40m_ax */
static void
rtwb_txpwr_fill_limit_40m(struct rtwb_softc *sc,
    struct rtwb_txpwr_limit *lmt, uint8_t band, uint8_t ntx, uint8_t ch,
    uint8_t pri_ch)
{
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->cck_20m, band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_CCK, ch - 2);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->cck_40m, band,
	    RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_CCK, ch);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->ofdm, band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_OFDM, pri_ch);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->mcs_20m[0], band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_MCS, ch - 2);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->mcs_20m[1], band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_MCS, ch + 2);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->mcs_40m[0], band,
	    RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_MCS, ch);
}

/* rtw89_phy_fill_txpwr_limit_80m_ax */
static void
rtwb_txpwr_fill_limit_80m(struct rtwb_softc *sc,
    struct rtwb_txpwr_limit *lmt, uint8_t band, uint8_t ntx, uint8_t ch,
    uint8_t pri_ch)
{
	int8_t val_0p5_n[RTW89_BF_NUM], val_0p5_p[RTW89_BF_NUM];
	int i;

	rtwb_txpwr_fill_nonbf_bf(sc, lmt->ofdm, band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_OFDM, pri_ch);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->mcs_20m[0], band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_MCS, ch - 6);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->mcs_20m[1], band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_MCS, ch - 2);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->mcs_20m[2], band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_MCS, ch + 2);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->mcs_20m[3], band,
	    RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_MCS, ch + 6);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->mcs_40m[0], band,
	    RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_MCS, ch - 4);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->mcs_40m[1], band,
	    RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_MCS, ch + 4);
	rtwb_txpwr_fill_nonbf_bf(sc, lmt->mcs_80m[0], band,
	    RTW89_CHANNEL_WIDTH_80, ntx, RTW89_RS_MCS, ch);

	rtwb_txpwr_fill_nonbf_bf(sc, val_0p5_n, band,
	    RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_MCS, ch - 4);
	rtwb_txpwr_fill_nonbf_bf(sc, val_0p5_p, band,
	    RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_MCS, ch + 4);

	for (i = 0; i < RTW89_BF_NUM; i++)
		lmt->mcs_40m_0p5[i] = MIN(val_0p5_n[i], val_0p5_p[i]);
}

/*
 * rtw89_phy_fill_txpwr_limit_ax. The 8852B supports 20, 40 and 80 MHz
 * (support_bandwidths), so the 160 MHz case never occurs.
 */
static void
rtwb_txpwr_fill_limit(struct rtwb_softc *sc, const struct rtwb_chan *chan,
    struct rtwb_txpwr_limit *lmt, uint8_t ntx)
{
	uint8_t band = chan->band_type;
	uint8_t pri_ch = chan->primary_channel;
	uint8_t ch = chan->channel;

	memset(lmt, 0, sizeof(*lmt));

	switch (chan->band_width) {
	case RTW89_CHANNEL_WIDTH_20:
		rtwb_txpwr_fill_limit_20m(sc, lmt, band, ntx, ch);
		break;
	case RTW89_CHANNEL_WIDTH_40:
		rtwb_txpwr_fill_limit_40m(sc, lmt, band, ntx, ch, pri_ch);
		break;
	case RTW89_CHANNEL_WIDTH_80:
		rtwb_txpwr_fill_limit_80m(sc, lmt, band, ntx, ch, pri_ch);
		break;
	}
}

/* rtw89_phy_read_txpwr_limit_ru (DA branch omitted as above) */
static int8_t
rtwb_txpwr_read_limit_ru(struct rtwb_softc *sc, uint8_t band, uint8_t ru,
    uint8_t ntx, uint8_t ch)
{
	struct rtwb_txpwr_info *txp = sc->sc_txpwr;
	uint8_t ch_idx = rtwb_txpwr_channel_to_idx(sc, ch);
	uint8_t regd = rtwb_regd_get(sc, band);
	struct rtwb_sar_parm sar_parm = {
		.center_freq = ieee80211_ieee2mhz(ch, band == RTW89_BAND_2G ?
		    IEEE80211_CHAN_2GHZ : IEEE80211_CHAN_5GHZ),
		.ntx = ntx,
	};
	int8_t lmt_ru, sar, cstr;

	switch (band) {
	case RTW89_BAND_2G:
		lmt_ru = txp->lmt_ru_2ghz[ru][ntx][regd][ch_idx];
		if (lmt_ru == 0)
			lmt_ru = txp->lmt_ru_2ghz[ru][ntx][RTW89_WW][ch_idx];
		break;
	case RTW89_BAND_5G:
		lmt_ru = txp->lmt_ru_5ghz[ru][ntx][regd][ch_idx];
		if (lmt_ru == 0)
			lmt_ru = txp->lmt_ru_5ghz[ru][ntx][RTW89_WW][ch_idx];
		break;
	default:
		printf("%s: unknown band type: %d\n", DEVNAME(sc), band);
		return 0;
	}

	lmt_ru = rtwb_txpwr_rf_to_mac(lmt_ru);
	sar = rtwb_txpwr_query_sar(sc, &sar_parm);
	cstr = rtwb_txpwr_tpe_constraint(band);

	return MIN(MIN(lmt_ru, sar), cstr);
}

/*
 * rtw89_phy_fill_txpwr_limit_ru_{20,40,80}m_ax: RU limits of the 20 MHz
 * sections, from the lowest. 160 MHz never occurs on the 8852B.
 */
static void
rtwb_txpwr_fill_limit_ru(struct rtwb_softc *sc,
    const struct rtwb_chan *chan, struct rtwb_txpwr_limit_ru *lmt_ru,
    uint8_t ntx)
{
	static const int ofst_20m[] = { 0 };
	static const int ofst_40m[] = { -2, 2 };
	static const int ofst_80m[] = { -6, -2, 2, 6 };
	uint8_t band = chan->band_type;
	uint8_t ch = chan->channel;
	const int *ofst;
	int i, n;

	memset(lmt_ru, 0, sizeof(*lmt_ru));

	switch (chan->band_width) {
	case RTW89_CHANNEL_WIDTH_20:
		ofst = ofst_20m;
		n = nitems(ofst_20m);
		break;
	case RTW89_CHANNEL_WIDTH_40:
		ofst = ofst_40m;
		n = nitems(ofst_40m);
		break;
	case RTW89_CHANNEL_WIDTH_80:
		ofst = ofst_80m;
		n = nitems(ofst_80m);
		break;
	default:
		return;
	}

	for (i = 0; i < n; i++) {
		lmt_ru->ru26[i] = rtwb_txpwr_read_limit_ru(sc, band,
		    RTW89_RU26, ntx, ch + ofst[i]);
		lmt_ru->ru52[i] = rtwb_txpwr_read_limit_ru(sc, band,
		    RTW89_RU52, ntx, ch + ofst[i]);
		lmt_ru->ru106[i] = rtwb_txpwr_read_limit_ru(sc, band,
		    RTW89_RU106, ntx, ch + ofst[i]);
	}
}

/* Pack 4 signed values into a TX power table word. */
static uint32_t
rtwb_txpwr_pack4(const int8_t *v)
{
	return FIELD_PREP(GENMASK(7, 0), (uint8_t)v[0]) |
	    FIELD_PREP(GENMASK(15, 8), (uint8_t)v[1]) |
	    FIELD_PREP(GENMASK(23, 16), (uint8_t)v[2]) |
	    FIELD_PREP(GENMASK(31, 24), (uint8_t)v[3]);
}

/* rtw89_phy_set_txpwr_byrate_ax (rf_path_num 2) */
static void
rtwb_txpwr_set_byrate(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	static const uint8_t rs[] = {
		RTW89_RS_CCK,
		RTW89_RS_OFDM,
		RTW89_RS_MCS,
		RTW89_RS_HEDCM,
	};
	struct rtwb_rate_desc cur;
	uint8_t band = chan->band_type;
	uint32_t addr;
	int8_t v[4];
	int i;

	CTASSERT(RTW89_RATE_CCK_NUM % 4 == 0);
	CTASSERT(RTW89_RATE_OFDM_NUM % 4 == 0);
	CTASSERT(RTW89_RATE_MCS_NUM_AX % 4 == 0);
	CTASSERT(RTW89_RATE_HEDCM_NUM % 4 == 0);

	memset(&cur, 0, sizeof(cur));
	memset(v, 0, sizeof(v));
	addr = R_AX_PWR_BY_RATE;
	for (cur.nss = 0; cur.nss < RTWB_RF_PATH_NUM; cur.nss++) {
		for (i = 0; i < nitems(rs); i++) {
			if (cur.nss >= rtwb_rs_nss_num[rs[i]])
				continue;

			cur.rs = rs[i];
			for (cur.idx = 0; cur.idx < rtwb_rs_idx_num[rs[i]];
			    cur.idx++) {
				v[cur.idx % 4] = rtwb_txpwr_read_byrate(sc,
				    band, 0, &cur);

				if ((cur.idx + 1) % 4)
					continue;

				rtwb_mac_txpwr_write32(sc, addr,
				    rtwb_txpwr_pack4(v));
				addr += 4;
			}
		}
	}
}

/* rtw89_phy_set_txpwr_offset_ax */
static void
rtwb_txpwr_set_offset(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	struct rtwb_rate_desc desc = {
		.nss = RTW89_NSS_1,
		.rs = RTW89_RS_OFFSET,
	};
	int8_t v[RTW89_RATE_OFFSET_NUM_AX];
	uint32_t val;

	for (desc.idx = 0; desc.idx < RTW89_RATE_OFFSET_NUM_AX; desc.idx++)
		v[desc.idx] = rtwb_txpwr_read_byrate(sc, chan->band_type, 0,
		    &desc);

	CTASSERT(RTW89_RATE_OFFSET_NUM_AX == 5);
	val = FIELD_PREP(GENMASK(3, 0), (uint8_t)v[0]) |
	    FIELD_PREP(GENMASK(7, 4), (uint8_t)v[1]) |
	    FIELD_PREP(GENMASK(11, 8), (uint8_t)v[2]) |
	    FIELD_PREP(GENMASK(15, 12), (uint8_t)v[3]) |
	    FIELD_PREP(GENMASK(19, 16), (uint8_t)v[4]);

	rtwb_mac_txpwr_write32_mask(sc, R_AX_PWR_RATE_OFST_CTRL,
	    GENMASK(19, 0), val);
}

/* rtw89_get_tx_shape_idx (2/5 GHz: default 6 GHz power category) */
static uint8_t
rtwb_txpwr_get_tx_shape_idx(struct rtwb_softc *sc, uint8_t band,
    uint8_t rs)
{
	return sc->sc_txpwr->tx_shape_lmt[band][rs][rtwb_regd_get(sc, band)]
	    [RTW89_REG_6GHZ_POWER_DFLT];
}

/* rtw8852bx_bb_set_tx_shape_dfir */
static void
rtwb_txpwr_set_tx_shape_dfir(struct rtwb_softc *sc,
    const struct rtwb_chan *chan, uint8_t tx_shape_idx)
{
	static const uint32_t param_flat[] = {
		0x023D23FF, 0x0029B354, 0x000FC1C8, 0x00FDB053,
		0x00F86F9A, 0x06FAEF92, 0x00FE5FCC, 0x00FFDFF5
	};
	static const uint32_t param_sharp[] = {
		0x023D83FF, 0x002C636A, 0x0013F204, 0x00008090,
		0x00F87FB0, 0x06F99F83, 0x00FDBFBA, 0x00003FF5
	};
	static const uint32_t param_sharp_14[] = {
		0x023B13FF, 0x001C42DE, 0x00FDB0AD, 0x00F60F6E,
		0x00FD8F92, 0x0602D011, 0x0001C02C, 0x00FFF00A
	};
	const uint32_t *param;
	int i;

	if (chan->channel > 14) {
		printf("%s: set tx shape dfir by unknown ch: %d on 2G\n",
		    DEVNAME(sc), chan->channel);
		return;
	}

	if (chan->channel == 14)
		param = param_sharp_14;
	else
		param = tx_shape_idx == 0 ? param_flat : param_sharp;

	for (i = 0; i < nitems(param_flat); i++)
		rtwb_phy_write32_mask(sc, R_TXFIR0 + (i << 2), MASKDWORD,
		    param[i]);
}

/* rtw8852bx_set_tx_shape */
static void
rtwb_txpwr_set_tx_shape(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	uint8_t band = chan->band_type;
	uint8_t tx_shape_cck, tx_shape_ofdm;

	tx_shape_cck = rtwb_txpwr_get_tx_shape_idx(sc, band, RTW89_RS_CCK);
	tx_shape_ofdm = rtwb_txpwr_get_tx_shape_idx(sc, band, RTW89_RS_OFDM);

	if (band == RTW89_BAND_2G)
		rtwb_txpwr_set_tx_shape_dfir(sc, chan, tx_shape_cck);

	rtwb_phy_write32_mask(sc, R_DCFO_OPT, B_TXSHAPE_TRIANGULAR_CFG,
	    tx_shape_ofdm);
}

/* rtw89_phy_set_txpwr_limit_ax (rf_path_num 2) */
static void
rtwb_txpwr_set_limit(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	struct rtwb_txpwr_limit lmt;
	const int8_t *ptr;
	uint32_t addr;
	int i, j;

	addr = R_AX_PWR_LMT;
	for (i = 0; i < RTWB_RF_PATH_NUM; i++) {
		rtwb_txpwr_fill_limit(sc, chan, &lmt, i);

		ptr = (const int8_t *)&lmt;
		for (j = 0; j < RTW89_TXPWR_LMT_PAGE_SIZE_AX;
		    j += 4, addr += 4, ptr += 4)
			rtwb_mac_txpwr_write32(sc, addr, rtwb_txpwr_pack4(ptr));
	}
}

/* rtw89_phy_set_txpwr_limit_ru_ax (rf_path_num 2) */
static void
rtwb_txpwr_set_limit_ru(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	struct rtwb_txpwr_limit_ru lmt_ru;
	const int8_t *ptr;
	uint32_t addr;
	int i, j;

	addr = R_AX_PWR_RU_LMT;
	for (i = 0; i < RTWB_RF_PATH_NUM; i++) {
		rtwb_txpwr_fill_limit_ru(sc, chan, &lmt_ru, i);

		ptr = (const int8_t *)&lmt_ru;
		for (j = 0; j < RTW89_TXPWR_LMT_RU_PAGE_SIZE_AX;
		    j += 4, addr += 4, ptr += 4)
			rtwb_mac_txpwr_write32(sc, addr, rtwb_txpwr_pack4(ptr));
	}
}

/* rtw8852bx_get_txpwr_sar_diff */
static int16_t
rtwb_txpwr_get_sar_diff(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	struct rtwb_sar_parm sar_parm = {
		.center_freq = chan->freq,
		.force_path = 1,
	};
	int16_t sar_bb_a, sar_bb_b;

	sar_parm.path = RF_PATH_A;
	sar_bb_a = rtwb_txpwr_mac_to_bb(rtwb_txpwr_query_sar(sc, &sar_parm));

	sar_parm.path = RF_PATH_B;
	sar_bb_b = rtwb_txpwr_mac_to_bb(rtwb_txpwr_query_sar(sc, &sar_parm));

	return sar_bb_a - sar_bb_b;
}

/*
 * rtw8852bx_set_txpwr_diff. rtw89_phy_ant_gain_pwr_offset is 0: antenna
 * gain never applies (see rtwb_txpwr_read_limit).
 */
static void
rtwb_txpwr_set_diff(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	rtwb_dm_set_txpwr_ref(sc, rtwb_txpwr_get_sar_diff(sc, chan));
}

/* rtw8852bx_set_txpwr (__rtw8852bx_set_txpwr, PHY_0) */
void
rtwb_txpwr_set(struct rtwb_softc *sc, const struct rtwb_chan *chan)
{
	rtwb_txpwr_set_byrate(sc, chan);
	rtwb_txpwr_set_offset(sc, chan);
	rtwb_txpwr_set_tx_shape(sc, chan);
	rtwb_txpwr_set_limit(sc, chan);
	rtwb_txpwr_set_limit_ru(sc, chan);
	rtwb_txpwr_set_diff(sc, chan);
}
