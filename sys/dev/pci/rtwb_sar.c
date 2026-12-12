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
 * SAR (specific absorption rate) TX power limits from the platform's ACPI
 * tables (rtw89 acpi.c and sar.c).
 *
 * The laptop vendor describes, under the card's ACPI node, a static
 * (WRDS) or dynamic (RWRD, selected by RWSI) SAR table and a geo SAR
 * table (RWGS) adjusting it per regulation. rtw89 reads them once when
 * the device is set up and caps every TX power limit with them
 * (rtw89_query_sar); with no such tables there is no SAR limit.
 *
 * Deviation: rtwb does not start without them (rtwb_init). The laptop
 * this driver is for has them, and Linux applies them there; without
 * them the chip would transmit louder than under Linux. The caps found
 * are always printed at attach, so a bare-metal boot shows whether the
 * card's ACPI node was found.
 *
 * The 8852B has no TAS (support_tas is false), so nothing but the ACPI
 * tables shapes the limit, and the common SAR source (nl80211 SAR specs
 * from userland) has no OpenBSD counterpart.
 */

#include "acpi.h"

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

#if NACPI > 0
#include <dev/acpi/acpireg.h>
#include <dev/acpi/acpivar.h>
#include <dev/acpi/amltypes.h>
#include <dev/acpi/dsdt.h>
#endif

#include <dev/pci/if_rtwbreg.h>
#include <dev/pci/if_rtwbvar.h>

/* rtw8852b_chip_info txpwr_factor_mac: 1/2 dB units */
#define RTWB_TXPWR_FACTOR_MAC	1

#if NACPI > 0

/*
 * Sizes of the static and dynamic SAR headers (rtw89_acpi_*_sar_hdr):
 * cid (le16) and rev, then for the dynamic one the table count.
 */
#define RTWB_ACPI_STATIC_SAR_HDR_SIZE	3
#define RTWB_ACPI_DYNAMIC_SAR_HDR_SIZE	4

/* A method's result flattened to bytes (struct rtw89_acpi_data). */
struct rtwb_acpi_data {
	uint32_t	len;
	uint8_t		*buf;
};

/*
 * Geo SAR table formats (struct rtw89_acpi_geo_sar_{hp,rt}_{legacy,
 * has_6ghz}): for each geo regulation, one value per band, each a
 * maximum (u8) followed by deltas (s8), one per antenna for HP and a
 * single one for RT.
 */
struct rtwb_acpi_geo_sar_handler {
	uint8_t		nregd;
	uint8_t		nband;
	uint8_t		ndelta;
	uint8_t		(*regd_convert_idx)(uint8_t);
};

/*
 * A recognized SAR table format (struct rtw89_acpi_sar_recognition): a
 * table is v[ant][subband] (u8), ant_nr antennas of subband_nr subbands.
 */
struct rtwb_acpi_sar_recognition {
	uint16_t	cid;
	uint8_t		rev;
	uint8_t		ant_nr;
	uint8_t		subband_nr;
	const struct rtwb_acpi_geo_sar_handler *geo;
	uint8_t		(*rfpath_to_antidx)(uint8_t);
	int16_t		(*normalize)(uint8_t);
};

/* rtw89_acpi_traversal_object */
static uint32_t
rtwb_acpi_traversal_object(struct rtwb_softc *sc, const struct aml_value *obj,
    uint8_t *pos)
{
	uint32_t len = 0, sub_len;
	int i;

	switch (obj->type) {
	case AML_OBJTYPE_INTEGER:
		if (pos)
			pos[len] = obj->v_integer;
		len++;
		break;
	case AML_OBJTYPE_BUFFER:
		if (obj->length == 0) {
			DPRINTF(("%s: acpi: invalid buffer type\n",
			    DEVNAME(sc)));
			return 0;
		}
		if (pos)
			memcpy(pos, obj->v_buffer, obj->length);
		len += obj->length;
		break;
	case AML_OBJTYPE_PACKAGE:
		if (obj->length == 0) {
			DPRINTF(("%s: acpi: invalid package type\n",
			    DEVNAME(sc)));
			return 0;
		}
		for (i = 0; i < obj->length; i++) {
			sub_len = rtwb_acpi_traversal_object(sc,
			    obj->v_package[i], pos ? pos + len : NULL);
			if (sub_len == 0)
				return 0;
			len += sub_len;
		}
		break;
	default:
		DPRINTF(("%s: acpi: unhandled type: %d\n", DEVNAME(sc),
		    obj->type));
		return 0;
	}

	return len;
}

/*
 * rtw89_acpi_evaluate_method: evaluate a method of the card's own node
 * (no search up the namespace, as acpi_get_handle with a relative name)
 * and flatten its result.
 */
static int
rtwb_acpi_evaluate_method(struct rtwb_softc *sc, const char *method,
    struct rtwb_acpi_data *data)
{
	struct aml_value res;
	uint32_t len;
	int error = 0;

	if (sc->sc_acpi_node == NULL)
		return ENXIO;

	if (aml_searchname(sc->sc_acpi_node, method) == NULL) {
		DPRINTF(("%s: acpi (%s): failed to get handle\n", DEVNAME(sc),
		    method));
		return ENOENT;
	}

	if (aml_evalname(acpi_softc, sc->sc_acpi_node, method, 0, NULL,
	    &res) != 0) {
		DPRINTF(("%s: acpi (%s): failed to evaluate object\n",
		    DEVNAME(sc), method));
		aml_freevalue(&res);
		return EIO;
	}

	len = rtwb_acpi_traversal_object(sc, &res, NULL);
	if (len == 0) {
		DPRINTF(("%s: acpi (%s): failed to traversal obj len\n",
		    DEVNAME(sc), method));
		error = EINVAL;
		goto out;
	}

	data->len = len;
	data->buf = malloc(len, M_DEVBUF, M_WAITOK | M_ZERO);
	rtwb_acpi_traversal_object(sc, &res, data->buf);

out:
	aml_freevalue(&res);
	return error;
}

static void
rtwb_acpi_data_free(struct rtwb_acpi_data *data)
{
	free(data->buf, M_DEVBUF, data->len);
}

/* rtw89_acpi_sar_get_subband (2 and 5 GHz) */
static uint8_t
rtwb_acpi_sar_get_subband(struct rtwb_softc *sc, uint32_t center_freq)
{
	if (center_freq >= 5180 && center_freq <= 5240)
		return RTW89_ACPI_SAR_5GHZ_SUBBAND_1;
	if (center_freq >= 5250 && center_freq <= 5320)
		return RTW89_ACPI_SAR_5GHZ_SUBBAND_2;
	if (center_freq >= 5500 && center_freq <= 5720)
		return RTW89_ACPI_SAR_5GHZ_SUBBAND_2E;
	if (center_freq >= 5745 && center_freq <= 5885)
		return RTW89_ACPI_SAR_5GHZ_SUBBAND_3_4;
	if (center_freq < 2412 || center_freq > 2484)
		DPRINTF(("%s: center freq %u to ACPI SAR subband is "
		    "unhandled\n", DEVNAME(sc), center_freq));
	return RTW89_ACPI_SAR_2GHZ_SUBBAND;
}

/* rtw89_acpi_sar_subband_to_band */
static uint8_t
rtwb_acpi_sar_subband_to_band(uint8_t subband)
{
	switch (subband) {
	case RTW89_ACPI_SAR_2GHZ_SUBBAND:
		return RTW89_BAND_2G;
	case RTW89_ACPI_SAR_5GHZ_SUBBAND_1:
	case RTW89_ACPI_SAR_5GHZ_SUBBAND_2:
	case RTW89_ACPI_SAR_5GHZ_SUBBAND_2E:
	case RTW89_ACPI_SAR_5GHZ_SUBBAND_3_4:
		return RTW89_BAND_5G;
	default:
		return RTW89_BAND_6G;
	}
}

/* rtw89_acpi_sar_rfpath_to_hp_antidx */
static uint8_t
rtwb_acpi_sar_rfpath_to_hp_antidx(uint8_t rfpath)
{
	return rfpath == RF_PATH_A ? 1 : 0;
}

/* rtw89_acpi_sar_rfpath_to_rt_antidx */
static uint8_t
rtwb_acpi_sar_rfpath_to_rt_antidx(uint8_t rfpath)
{
	return rfpath == RF_PATH_B ? 1 : 0;
}

/* rtw89_acpi_sar_normalize_hp_val: (10 + v / 2) dBm */
static int16_t
rtwb_acpi_sar_normalize_hp_val(uint8_t v)
{
	const uint8_t bias = 10, fct = 1;
	uint16_t res;

	res = (bias << TXPWR_FACTOR_OF_RTW89_ACPI_SAR) +
	    (v << (TXPWR_FACTOR_OF_RTW89_ACPI_SAR - fct));
	return MIN(res, MAX_VAL_OF_RTW89_ACPI_SAR);
}

/* rtw89_acpi_sar_normalize_rt_val: v / 8 dBm */
static int16_t
rtwb_acpi_sar_normalize_rt_val(uint8_t v)
{
	const uint8_t fct = 3;
	uint16_t res;

	res = v << (TXPWR_FACTOR_OF_RTW89_ACPI_SAR - fct);
	return MIN(res, MAX_VAL_OF_RTW89_ACPI_SAR);
}

/* rtw89_acpi_geo_sar_normalize_delta: delta / 2 dB */
static int16_t
rtwb_acpi_geo_sar_normalize_delta(int8_t delta)
{
	const uint8_t fct = 1;

	return delta * (1 << (TXPWR_FACTOR_OF_RTW89_ACPI_SAR - fct));
}

/* rtw89_acpi_geo_sar_regd_convert_hp_idx */
static uint8_t
rtwb_acpi_geo_sar_regd_convert_hp_idx(uint8_t regd)
{
	switch (regd) {
	case RTW89_FCC:
	case RTW89_IC:
	case RTW89_NCC:
	case RTW89_CHILE:
	case RTW89_MEXICO:
		return RTW89_ACPI_GEO_SAR_REGD_HP_FCC;
	case RTW89_ETSI:
	case RTW89_MKK:
	case RTW89_ACMA:
		return RTW89_ACPI_GEO_SAR_REGD_HP_ETSI;
	default:
		return RTW89_ACPI_GEO_SAR_REGD_HP_WW;
	}
}

/* rtw89_acpi_geo_sar_regd_convert_rt_idx */
static uint8_t
rtwb_acpi_geo_sar_regd_convert_rt_idx(uint8_t regd)
{
	switch (regd) {
	case RTW89_FCC:
	case RTW89_NCC:
	case RTW89_CHILE:
	case RTW89_MEXICO:
		return RTW89_ACPI_GEO_SAR_REGD_RT_FCC;
	case RTW89_ETSI:
	case RTW89_ACMA:
		return RTW89_ACPI_GEO_SAR_REGD_RT_ETSI;
	case RTW89_MKK:
		return RTW89_ACPI_GEO_SAR_REGD_RT_MKK;
	case RTW89_IC:
		return RTW89_ACPI_GEO_SAR_REGD_RT_IC;
	case RTW89_KCC:
		return RTW89_ACPI_GEO_SAR_REGD_RT_KCC;
	default:
		return RTW89_ACPI_GEO_SAR_REGD_RT_WW;
	}
}

/* rtw89_acpi_geo_sar_handler_{hp,rt}_{legacy,has_6ghz} */
static const struct rtwb_acpi_geo_sar_handler rtwb_acpi_geo_sar_hp_legacy = {
	RTW89_ACPI_GEO_SAR_REGD_NR_HP, 2, RTW89_ACPI_SAR_ANT_NR_STD,
	rtwb_acpi_geo_sar_regd_convert_hp_idx
};
static const struct rtwb_acpi_geo_sar_handler rtwb_acpi_geo_sar_hp_has_6ghz = {
	RTW89_ACPI_GEO_SAR_REGD_NR_HP, 3, RTW89_ACPI_SAR_ANT_NR_STD,
	rtwb_acpi_geo_sar_regd_convert_hp_idx
};
static const struct rtwb_acpi_geo_sar_handler rtwb_acpi_geo_sar_rt_legacy = {
	RTW89_ACPI_GEO_SAR_REGD_NR_RT, 2, 1,
	rtwb_acpi_geo_sar_regd_convert_rt_idx
};
static const struct rtwb_acpi_geo_sar_handler rtwb_acpi_geo_sar_rt_has_6ghz = {
	RTW89_ACPI_GEO_SAR_REGD_NR_RT, 3, 1,
	rtwb_acpi_geo_sar_regd_convert_rt_idx
};

static size_t
rtwb_acpi_geo_sar_data_size(const struct rtwb_acpi_geo_sar_handler *hdl)
{
	return hdl->nregd * hdl->nband * (1 + hdl->ndelta);
}

/* rtw89_acpi_sar_recs, in the same order */
static const struct rtwb_acpi_sar_recognition rtwb_acpi_sar_recs[] = {
	{	/* std_legacy */
		RTW89_ACPI_SAR_CID_HP, RTW89_ACPI_SAR_REV_LEGACY,
		RTW89_ACPI_SAR_ANT_NR_STD, RTW89_ACPI_SAR_SUBBAND_NR_LEGACY,
		&rtwb_acpi_geo_sar_hp_legacy,
		rtwb_acpi_sar_rfpath_to_hp_antidx,
		rtwb_acpi_sar_normalize_hp_val
	},
	{	/* std_has_6ghz */
		RTW89_ACPI_SAR_CID_HP, RTW89_ACPI_SAR_REV_HAS_6GHZ,
		RTW89_ACPI_SAR_ANT_NR_STD, RTW89_ACPI_SAR_SUBBAND_NR_HAS_6GHZ,
		&rtwb_acpi_geo_sar_hp_has_6ghz,
		rtwb_acpi_sar_rfpath_to_hp_antidx,
		rtwb_acpi_sar_normalize_hp_val
	},
	{	/* std_legacy */
		RTW89_ACPI_SAR_CID_RT, RTW89_ACPI_SAR_REV_LEGACY,
		RTW89_ACPI_SAR_ANT_NR_STD, RTW89_ACPI_SAR_SUBBAND_NR_LEGACY,
		&rtwb_acpi_geo_sar_rt_legacy,
		rtwb_acpi_sar_rfpath_to_rt_antidx,
		rtwb_acpi_sar_normalize_rt_val
	},
	{	/* std_has_6ghz */
		RTW89_ACPI_SAR_CID_RT, RTW89_ACPI_SAR_REV_HAS_6GHZ,
		RTW89_ACPI_SAR_ANT_NR_STD, RTW89_ACPI_SAR_SUBBAND_NR_HAS_6GHZ,
		&rtwb_acpi_geo_sar_rt_has_6ghz,
		rtwb_acpi_sar_rfpath_to_rt_antidx,
		rtwb_acpi_sar_normalize_rt_val
	},
	{	/* sml_legacy */
		RTW89_ACPI_SAR_CID_RT, RTW89_ACPI_SAR_REV_LEGACY,
		RTW89_ACPI_SAR_ANT_NR_SML, RTW89_ACPI_SAR_SUBBAND_NR_LEGACY,
		&rtwb_acpi_geo_sar_rt_legacy,
		rtwb_acpi_sar_rfpath_to_rt_antidx,
		rtwb_acpi_sar_normalize_rt_val
	},
	{	/* sml_has_6ghz */
		RTW89_ACPI_SAR_CID_RT, RTW89_ACPI_SAR_REV_HAS_6GHZ,
		RTW89_ACPI_SAR_ANT_NR_SML, RTW89_ACPI_SAR_SUBBAND_NR_HAS_6GHZ,
		&rtwb_acpi_geo_sar_rt_has_6ghz,
		rtwb_acpi_sar_rfpath_to_rt_antidx,
		rtwb_acpi_sar_normalize_rt_val
	},
};

/*
 * rtw89_acpi_sar_load_{std,sml}_{legacy,has_6ghz}: subbands the table
 * does not describe (6 GHz in a legacy table) are unlimited.
 */
static void
rtwb_acpi_sar_load(const struct rtwb_acpi_sar_recognition *rec,
    const uint8_t *content, struct rtwb_sar_entry *ent)
{
	uint8_t subband, path, antidx;

	for (subband = 0; subband < NUM_OF_RTW89_ACPI_SAR_SUBBAND; subband++) {
		for (path = 0; path < NUM_OF_RTW89_ACPI_SAR_RF_PATH; path++) {
			antidx = rec->rfpath_to_antidx(path);
			if (subband < rec->subband_nr)
				ent->v[subband][path] = rec->normalize(content[
				    antidx * rec->subband_nr + subband]);
			else
				ent->v[subband][path] =
				    MAX_VAL_OF_RTW89_ACPI_SAR;
		}
	}
}

/*
 * rtw89_acpi_geo_sar_load_{hp,rt}_{legacy,has_6ghz} with
 * rtw89_acpi_geo_sar_load_by_{hp,rt}: add the geo delta of the
 * regulation's entry and cap at its maximum.
 */
static void
rtwb_acpi_geo_sar_load(const struct rtwb_acpi_sar_recognition *rec,
    const uint8_t *content, uint8_t regd, struct rtwb_sar_entry *ent)
{
	const struct rtwb_acpi_geo_sar_handler *hdl = rec->geo;
	const size_t val_size = 1 + hdl->ndelta;
	const uint8_t *ent_val;
	uint8_t subband, path, band, delta_idx;
	int16_t delta, max;
	int32_t v;

	content += hdl->regd_convert_idx(regd) * hdl->nband * val_size;

	for (subband = 0; subband < NUM_OF_RTW89_ACPI_SAR_SUBBAND; subband++) {
		band = rtwb_acpi_sar_subband_to_band(subband);
		if (band >= hdl->nband)
			continue;

		ent_val = content + band * val_size;
		max = rec->normalize(ent_val[0]);
		for (path = 0; path < NUM_OF_RTW89_ACPI_SAR_RF_PATH; path++) {
			delta_idx = hdl->ndelta > 1 ?
			    rtwb_acpi_sar_rfpath_to_hp_antidx(path) : 0;
			delta = rtwb_acpi_geo_sar_normalize_delta(
			    (int8_t)ent_val[1 + delta_idx]);
			v = ent->v[subband][path] + delta;
			ent->v[subband][path] = MIN(MAX(v,
			    MIN_VAL_OF_RTW89_ACPI_SAR), max);
		}
	}
}

/*
 * rtw89_acpi_sar_recognize. rtw89 divides by the table count without
 * checking it; a count of 0 is rejected here instead.
 */
static const struct rtwb_acpi_sar_recognition *
rtwb_acpi_sar_recognize(struct rtwb_softc *sc, uint32_t pld_len,
    uint8_t tbl_cnt, uint16_t cid, uint8_t rev)
{
	const struct rtwb_acpi_sar_recognition *rec;
	uint32_t tbl_len;
	int i;

	if (tbl_cnt == 0) {
		DPRINTF(("%s: acpi: invalid tbl cnt %u\n", DEVNAME(sc),
		    tbl_cnt));
		return NULL;
	}
	tbl_len = pld_len / tbl_cnt;

	DPRINTF(("%s: acpi sar: cid 0x%x, rev %u, tbl len %u, tbl cnt %u\n",
	    DEVNAME(sc), cid, rev, tbl_len, tbl_cnt));

	if (pld_len % tbl_cnt) {
		DPRINTF(("%s: acpi: invalid pld len %u\n", DEVNAME(sc),
		    pld_len));
		return NULL;
	}
	if (tbl_len > RTW89_ACPI_SAR_SIZE_MAX) {
		DPRINTF(("%s: acpi: invalid tbl len %u\n", DEVNAME(sc),
		    tbl_len));
		return NULL;
	}
	if (tbl_cnt > MAX_NUM_OF_RTW89_ACPI_SAR_TBL) {
		DPRINTF(("%s: acpi: invalid tbl cnt %u\n", DEVNAME(sc),
		    tbl_cnt));
		return NULL;
	}

	for (i = 0; i < nitems(rtwb_acpi_sar_recs); i++) {
		rec = &rtwb_acpi_sar_recs[i];
		if (rec->cid == cid && rec->rev == rev &&
		    rec->ant_nr * rec->subband_nr == tbl_len)
			return rec;
	}

	DPRINTF(("%s: acpi: failed to recognize\n", DEVNAME(sc)));
	return NULL;
}

/* rtw89_acpi_evaluate_static_sar */
static const struct rtwb_acpi_sar_recognition *
rtwb_acpi_evaluate_static_sar(struct rtwb_softc *sc,
    struct rtwb_sar_cfg_acpi *cfg)
{
	const struct rtwb_acpi_sar_recognition *rec = NULL;
	struct rtwb_sar_entry tmp;
	struct rtwb_acpi_data data;
	uint8_t regd;

	if (rtwb_acpi_evaluate_method(sc, RTW89_ACPI_METHOD_STATIC_SAR,
	    &data) != 0)
		return NULL;

	DPRINTF(("%s: acpi load static sar\n", DEVNAME(sc)));

	if (data.len <= RTWB_ACPI_STATIC_SAR_HDR_SIZE) {
		DPRINTF(("%s: acpi: invalid buf len %u\n", DEVNAME(sc),
		    data.len));
		goto out;
	}

	rec = rtwb_acpi_sar_recognize(sc,
	    data.len - RTWB_ACPI_STATIC_SAR_HDR_SIZE, 1,
	    data.buf[0] | data.buf[1] << 8, data.buf[2]);
	if (rec == NULL)
		goto out;

	memset(&tmp, 0, sizeof(tmp));
	rtwb_acpi_sar_load(rec, data.buf + RTWB_ACPI_STATIC_SAR_HDR_SIZE,
	    &tmp);
	for (regd = 0; regd < RTW89_REGD_NUM; regd++)
		cfg->tables[0].entries[regd] = tmp;
	cfg->valid_num = 1;

out:
	rtwb_acpi_data_free(&data);
	return rec;
}

/* rtw89_acpi_evaluate_dynamic_sar */
static const struct rtwb_acpi_sar_recognition *
rtwb_acpi_evaluate_dynamic_sar(struct rtwb_softc *sc,
    struct rtwb_sar_cfg_acpi *cfg)
{
	const struct rtwb_acpi_sar_recognition *rec = NULL;
	const uint8_t *content;
	struct rtwb_sar_entry tmp;
	struct rtwb_acpi_data data;
	uint8_t cnt, regd;
	u_int i;

	if (rtwb_acpi_evaluate_method(sc, RTW89_ACPI_METHOD_DYNAMIC_SAR,
	    &data) != 0)
		return NULL;

	DPRINTF(("%s: acpi load dynamic sar\n", DEVNAME(sc)));

	if (data.len <= RTWB_ACPI_DYNAMIC_SAR_HDR_SIZE) {
		DPRINTF(("%s: acpi: invalid buf len %u\n", DEVNAME(sc),
		    data.len));
		goto out;
	}

	cnt = data.buf[3];
	rec = rtwb_acpi_sar_recognize(sc,
	    data.len - RTWB_ACPI_DYNAMIC_SAR_HDR_SIZE, cnt,
	    data.buf[0] | data.buf[1] << 8, data.buf[2]);
	if (rec == NULL)
		goto out;

	content = data.buf + RTWB_ACPI_DYNAMIC_SAR_HDR_SIZE;
	for (i = 0; i < cnt; i++) {
		memset(&tmp, 0, sizeof(tmp));
		rtwb_acpi_sar_load(rec,
		    content + rec->ant_nr * rec->subband_nr * i, &tmp);
		for (regd = 0; regd < RTW89_REGD_NUM; regd++)
			cfg->tables[i].entries[regd] = tmp;
	}
	cfg->valid_num = cnt;

out:
	rtwb_acpi_data_free(&data);
	return rec;
}

/*
 * rtw89_acpi_evaluate_dynamic_sar_indicator: RWSI gives, per antenna,
 * the 1-based number of the dynamic SAR table to use. `changed' is NULL
 * on the initial evaluation.
 */
static int
rtwb_acpi_evaluate_dynamic_sar_indicator(struct rtwb_softc *sc,
    struct rtwb_sar_cfg_acpi *cfg, int *changed)
{
	struct rtwb_sar_indicator *ind = &cfg->indicator;
	struct rtwb_sar_indicator tmp = *ind;
	struct rtwb_acpi_data data;
	uint8_t path, antidx, sel;
	int error;

	error = rtwb_acpi_evaluate_method(sc,
	    RTW89_ACPI_METHOD_DYNAMIC_SAR_INDICATOR, &data);
	if (error)
		return error;

	if (changed == NULL)
		DPRINTF(("%s: acpi load dynamic sar indicator\n",
		    DEVNAME(sc)));

	if (data.len != ind->fields) {
		DPRINTF(("%s: acpi: invalid buf len %u\n", DEVNAME(sc),
		    data.len));
		error = EINVAL;
		goto out;
	}

	for (path = 0; path < NUM_OF_RTW89_ACPI_SAR_RF_PATH; path++) {
		antidx = ind->rfpath_to_antidx(path);
		if (antidx >= ind->fields)
			antidx = 0;

		/* convert the table index from 1-based to 0-based */
		sel = data.buf[antidx] - 1;
		if (sel >= cfg->valid_num)
			sel = 0;

		tmp.tblsel[path] = sel;
	}

	if (memcmp(ind, &tmp, sizeof(*ind)) == 0) {
		if (changed)
			*changed = 0;
	} else {
		if (changed)
			*changed = 1;
		*ind = tmp;
	}

out:
	rtwb_acpi_data_free(&data);
	return error;
}

/* rtw89_acpi_evaluate_geo_sar */
static void
rtwb_acpi_evaluate_geo_sar(struct rtwb_softc *sc,
    const struct rtwb_acpi_sar_recognition *rec,
    struct rtwb_sar_cfg_acpi *cfg)
{
	struct rtwb_acpi_data data;
	size_t expected = rtwb_acpi_geo_sar_data_size(rec->geo);
	uint8_t regd;
	u_int i;

	if (rtwb_acpi_evaluate_method(sc, RTW89_ACPI_METHOD_GEO_SAR,
	    &data) != 0)
		return;

	DPRINTF(("%s: acpi load geo sar\n", DEVNAME(sc)));

	if (data.len != expected) {
		DPRINTF(("%s: acpi: invalid buf len %u (expected %zu)\n",
		    DEVNAME(sc), data.len, expected));
		goto out;
	}

	for (i = 0; i < cfg->valid_num; i++)
		for (regd = 0; regd < RTW89_REGD_NUM; regd++)
			rtwb_acpi_geo_sar_load(rec, data.buf, regd,
			    &cfg->tables[i].entries[regd]);

out:
	rtwb_acpi_data_free(&data);
}

/* rtw89_acpi_evaluate_sar */
static int
rtwb_acpi_evaluate_sar(struct rtwb_softc *sc, struct rtwb_sar_cfg_acpi *cfg)
{
	struct rtwb_sar_indicator *ind = &cfg->indicator;
	const struct rtwb_acpi_sar_recognition *rec;
	int fetch_indicator = 0;

	rec = rtwb_acpi_evaluate_static_sar(sc, cfg);
	if (rec == NULL) {
		rec = rtwb_acpi_evaluate_dynamic_sar(sc, cfg);
		if (rec == NULL)
			return ENOENT;
		fetch_indicator = 1;
	}

	rtwb_acpi_evaluate_geo_sar(sc, rec, cfg);

	switch (rec->cid) {
	case RTW89_ACPI_SAR_CID_HP:
		cfg->downgrade_2tx = 3 << TXPWR_FACTOR_OF_RTW89_ACPI_SAR;
		ind->fields = RTW89_ACPI_SAR_ANT_NR_STD;
		break;
	case RTW89_ACPI_SAR_CID_RT:
		cfg->downgrade_2tx = 0;
		ind->fields = 1;
		break;
	}

	if (fetch_indicator) {
		ind->rfpath_to_antidx = rec->rfpath_to_antidx;
		if (rtwb_acpi_evaluate_dynamic_sar_indicator(sc, cfg,
		    NULL) != 0)
			fetch_indicator = 0;
	}

	if (!fetch_indicator)
		memset(ind->tblsel, 0, sizeof(ind->tblsel));

	ind->enable_sync = fetch_indicator;
	return 0;
}

/*
 * The debug output of rtw89_apply_sar_acpi, more compact: a table's WW
 * entry, then the regulations whose entries differ from it. The 6 GHz
 * subbands are left out, the 8852B has no 6 GHz.
 */
static void
rtwb_sar_dump_table(struct rtwb_softc *sc, u_int idx,
    const struct rtwb_sar_table *tbl)
{
#ifdef RTWB_DEBUG
	const struct rtwb_sar_entry *ent;
	uint8_t regd, k;

	for (regd = 0; regd < RTW89_REGD_NUM; regd++) {
		ent = &tbl->entries[regd];
		if (regd != RTW89_WW && memcmp(ent, &tbl->entries[RTW89_WW],
		    sizeof(*ent)) == 0)
			continue;
		printf("%s: SAR-ACPI-[%u] REGD-%s%s (unit: 1/%u dBm):",
		    DEVNAME(sc), idx, rtwb_regd_get_string(regd),
		    regd == RTW89_WW ? " (and REGDs not listed)" : "",
		    1 << TXPWR_FACTOR_OF_RTW89_ACPI_SAR);
		for (k = 0; k < RTW89_ACPI_SAR_SUBBAND_NR_LEGACY; k++)
			printf(" {%d, %d}", ent->v[k][RF_PATH_A],
			    ent->v[k][RF_PATH_B]);
		printf("\n");
	}
#endif
}

/* A value in 1/8 dBm (TXPWR_FACTOR_OF_RTW89_ACPI_SAR), in dBm. */
static void
rtwb_sar_print_dbm(int v)
{
	const int fct = TXPWR_FACTOR_OF_RTW89_ACPI_SAR;

	if (v < 0) {
		printf("-");
		v = -v;
	}
	printf("%d", v >> fct);
	if (v & ((1 << fct) - 1))
		printf(".%03d", ((v & ((1 << fct) - 1)) * 1000) >> fct);
}

/*
 * The caps in effect at attach, always printed: the larger of both paths
 * in the 2 GHz band and over the 5 GHz subbands, from the world (WW)
 * entries of the selected tables.
 */
static void
rtwb_sar_print(struct rtwb_softc *sc)
{
	const struct rtwb_sar_cfg_acpi *cfg = sc->sc_sar;
	const uint8_t *tblsel = cfg->indicator.tblsel;
	const struct rtwb_sar_entry *ent_a, *ent_b;
	int v2, v5, k;

	ent_a = &cfg->tables[tblsel[RF_PATH_A]].entries[RTW89_WW];
	ent_b = &cfg->tables[tblsel[RF_PATH_B]].entries[RTW89_WW];

	k = RTW89_ACPI_SAR_2GHZ_SUBBAND;
	v2 = MAX(ent_a->v[k][RF_PATH_A], ent_b->v[k][RF_PATH_B]);
	k = RTW89_ACPI_SAR_5GHZ_SUBBAND_1;
	v5 = MAX(ent_a->v[k][RF_PATH_A], ent_b->v[k][RF_PATH_B]);
	for (k++; k <= RTW89_ACPI_SAR_5GHZ_SUBBAND_3_4; k++) {
		v5 = MAX(v5, ent_a->v[k][RF_PATH_A]);
		v5 = MAX(v5, ent_b->v[k][RF_PATH_B]);
	}

	printf("%s: ACPI SAR limits: 2 GHz ", DEVNAME(sc));
	rtwb_sar_print_dbm(v2);
	printf(" dBm, 5 GHz ");
	rtwb_sar_print_dbm(v5);
	printf(" dBm\n");
}

#endif /* NACPI > 0 */

/*
 * rtw89_sar_init: rtw89_set_sar_from_acpi with rtw89_apply_sar_acpi.
 * rtw89_tas_init returns at once (no TAS on the 8852B).
 */
void
rtwb_sar_init(struct rtwb_softc *sc)
{
#if NACPI > 0
	struct rtwb_sar_cfg_acpi *cfg;
	u_int i;
	int error;

	if (acpi_softc == NULL)
		goto none;
	sc->sc_acpi_node = acpi_find_pci(sc->sc_pc, sc->sc_tag);
	if (sc->sc_acpi_node == NULL)
		goto none;

	cfg = malloc(sizeof(*cfg), M_DEVBUF, M_WAITOK | M_ZERO);

	error = rtwb_acpi_evaluate_sar(sc, cfg);
	if (error) {
		DPRINTF(("%s: evaluating ACPI SAR returns %d\n", DEVNAME(sc),
		    error));
		goto fail;
	}
	if (cfg->valid_num == 0) {
		DPRINTF(("%s: no valid SAR table from ACPI\n", DEVNAME(sc)));
		goto fail;
	}

	DPRINTF(("%s: SAR-ACPI downgrade 2TX: %u (unit: 1/%u dBm), "
	    "indicator sync %d\n", DEVNAME(sc), cfg->downgrade_2tx,
	    1 << TXPWR_FACTOR_OF_RTW89_ACPI_SAR, cfg->indicator.enable_sync));
	for (i = 0; i < cfg->valid_num; i++)
		rtwb_sar_dump_table(sc, i, &cfg->tables[i]);

	sc->sc_sar = cfg;
	rtwb_sar_print(sc);
	return;

fail:
	free(cfg, M_DEVBUF, sizeof(*cfg));
none:
#endif
	printf("%s: no ACPI SAR limits found; the interface will not start\n",
	    DEVNAME(sc));
}

#if NACPI > 0
/*
 * rtw89_query_sar_config_acpi. The 8852B supports SAR by antenna: the
 * limit of a path is its own, otherwise the larger of both paths, which
 * the chip refines per path (rtwb_txpwr_get_sar_diff).
 */
static int32_t
rtwb_sar_query_config_acpi(struct rtwb_softc *sc,
    const struct rtwb_sar_parm *sar_parm)
{
	const struct rtwb_sar_cfg_acpi *cfg = sc->sc_sar;
	const struct rtwb_sar_indicator *ind = &cfg->indicator;
	const struct rtwb_sar_entry *ent_a, *ent_b;
	uint8_t subband, regd;
	int32_t cfg_a, cfg_b, v;

	/* No 6 GHz span on the 8852B: low and high subband are one. */
	subband = rtwb_acpi_sar_get_subband(sc, sar_parm->center_freq);
	regd = rtwb_regd_get(sc, rtwb_acpi_sar_subband_to_band(subband));

	/* rtw89_sar_cfg_acpi_get_ent, rtw89_sar_cfg_acpi_get_min */
	ent_a = &cfg->tables[ind->tblsel[RF_PATH_A]].entries[regd];
	ent_b = &cfg->tables[ind->tblsel[RF_PATH_B]].entries[regd];
	cfg_a = ent_a->v[subband][RF_PATH_A];
	cfg_b = ent_b->v[subband][RF_PATH_B];

	if (sar_parm->force_path)
		v = sar_parm->path == RF_PATH_B ? cfg_b : cfg_a;
	else
		v = MAX(cfg_a, cfg_b);

	if (sar_parm->ntx == RTW89_2TX)
		v -= cfg->downgrade_2tx;

	return v;
}
#endif

/*
 * rtw89_query_sar: the SAR limit in MAC units (rtw89_txpwr_sar_to_mac),
 * RTW89_SAR_TXPWR_MAC_MAX if there is none.
 */
int8_t
rtwb_sar_query(struct rtwb_softc *sc, const struct rtwb_sar_parm *sar_parm)
{
#if NACPI > 0
	const uint8_t fct = TXPWR_FACTOR_OF_RTW89_ACPI_SAR;
	int32_t cfg;

	if (sc->sc_sar == NULL)
		return RTW89_SAR_TXPWR_MAC_MAX;

	cfg = rtwb_sar_query_config_acpi(sc, sar_parm);
	cfg >>= fct - RTWB_TXPWR_FACTOR_MAC;
	return MIN(MAX(cfg, RTW89_SAR_TXPWR_MAC_MIN), RTW89_SAR_TXPWR_MAC_MAX);
#else
	return RTW89_SAR_TXPWR_MAC_MAX;
#endif
}

/*
 * rtw89_sar_track (rtw89_sar_track_acpi; rtw89_tas_track does nothing
 * without TAS): re-read the dynamic SAR indicator. Returns whether the
 * TX power must be set again.
 */
int
rtwb_sar_track(struct rtwb_softc *sc)
{
#if NACPI > 0
	struct rtwb_sar_cfg_acpi *cfg = sc->sc_sar;
	int changed, error;

	if (cfg == NULL || !cfg->indicator.enable_sync)
		return 0;

	error = rtwb_acpi_evaluate_dynamic_sar_indicator(sc, cfg, &changed);
	if (error == 0)
		return changed;

	DPRINTF(("%s: %s: failed to track indicator: %d; reset and disable\n",
	    DEVNAME(sc), __func__, error));
	memset(cfg->indicator.tblsel, 0, sizeof(cfg->indicator.tblsel));
	cfg->indicator.enable_sync = 0;
	return 1;
#else
	return 0;
#endif
}
