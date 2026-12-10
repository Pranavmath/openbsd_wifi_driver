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
 * Firmware loading and download (rtw89 fw.c).
 *
 * The firmware file is Realtek's, unmodified. It is sent to the chip over
 * the H2C DMA channel and runs from the chip's RAM; nothing is written to
 * any non-volatile memory.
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

/* struct rtw89_mfw_hdr / rtw89_mfw_info */
#define RTWB_MFW_HDR_SIZE	16
#define RTWB_MFW_INFO_SIZE	16

/* struct rtw89_fw_hdr (v0): 8 words, then 4 words per section. */
#define RTWB_FW_HDR_SIZE	32
#define RTWB_FW_SEC_HDR_SIZE	16

static inline uint32_t
rtwb_le32(const uint8_t *p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

/*
 * rtw89_mfw_recognize: pick the image of `type' for the closest chip cut
 * not newer than ours, ignoring manufacturing (mp) images.
 */
static int
rtwb_mfw_recognize(struct rtwb_softc *sc, uint8_t type)
{
	struct rtwb_fw *fw = &sc->sc_fw;
	const uint8_t *mfw = fw->file, *info, *best = NULL;
	uint32_t shift, size;
	int i, n;

	if (fw->filesize < RTWB_MFW_HDR_SIZE || mfw[0] != RTW89_MFW_SIG)
		return EINVAL;
	n = mfw[1];
	if (RTWB_MFW_HDR_SIZE + n * RTWB_MFW_INFO_SIZE > fw->filesize)
		return EINVAL;

	for (i = 0; i < n; i++) {
		/* cv, type, mp, rsvd, shift, size, rsvd2 */
		info = mfw + RTWB_MFW_HDR_SIZE + i * RTWB_MFW_INFO_SIZE;
		if (info[1] != type || info[2] != 0 || info[0] > sc->sc_cv)
			continue;
		if (best == NULL || best[0] < info[0])
			best = info;
	}
	if (best == NULL)
		return ENOENT;

	shift = rtwb_le32(best + 4);
	size = rtwb_le32(best + 8);
	if (shift > fw->filesize || size > fw->filesize - shift)
		return EINVAL;
	fw->img = mfw + shift;
	fw->imgsize = size;
	return 0;
}

/*
 * rtw89_fw_hdr_parser_v0: section table, header lengths. Without secure
 * boot, signature sections are downloaded like any other section.
 */
static int
rtwb_fw_hdr_parse(struct rtwb_softc *sc)
{
	struct rtwb_fw *fw = &sc->sc_fw;
	struct rtwb_fw_section *sec;
	const uint8_t *hdr = fw->img, *sh, *bin, *end = fw->img + fw->imgsize;
	uint32_t w1, w3, w6, w7, base_hdr_len, mssc, mssc_len;
	int i;

	if (fw->imgsize < RTWB_FW_HDR_SIZE)
		return EINVAL;
	w1 = rtwb_le32(hdr + 4);
	w3 = rtwb_le32(hdr + 12);
	w6 = rtwb_le32(hdr + 24);
	w7 = rtwb_le32(hdr + 28);

	if (FIELD_GET(FW_HDR_W3_HDR_VER, w3) != 0) {
		printf("%s: unsupported firmware header version %u\n",
		    DEVNAME(sc), FIELD_GET(FW_HDR_W3_HDR_VER, w3));
		return ENOTSUP;
	}
	fw->ver[0] = FIELD_GET(FW_HDR_W1_MAJOR_VERSION, w1);
	fw->ver[1] = FIELD_GET(FW_HDR_W1_MINOR_VERSION, w1);
	fw->ver[2] = FIELD_GET(FW_HDR_W1_SUBVERSION, w1);
	fw->ver[3] = FIELD_GET(FW_HDR_W1_SUBINDEX, w1);

	fw->nsections = FIELD_GET(FW_HDR_W6_SEC_NUM, w6);
	if (fw->nsections == 0 || fw->nsections > FWDL_SECTION_MAX_NUM ||
	    fw->nsections > nitems(fw->sections))
		return EINVAL;
	base_hdr_len = RTWB_FW_HDR_SIZE + fw->nsections * RTWB_FW_SEC_HDR_SIZE;
	if (base_hdr_len > fw->imgsize)
		return EINVAL;

	fw->part_size = FWDL_SECTION_PER_PKT_LEN;	/* AX generation */
	if (w7 & FW_HDR_W7_DYN_HDR) {
		fw->hdr_len = FIELD_GET(FW_HDR_W3_LEN, w3);
		if (fw->hdr_len < base_hdr_len + 4 || fw->hdr_len > fw->imgsize)
			return EINVAL;
		fw->dyn_hdr_len = fw->hdr_len - base_hdr_len;
		/* struct rtw89_fw_dynhdr_hdr: hdr_len must match. */
		if (rtwb_le32(hdr + base_hdr_len) != fw->dyn_hdr_len)
			return EINVAL;
	} else {
		fw->hdr_len = base_hdr_len;
		fw->dyn_hdr_len = 0;
	}

	bin = hdr + fw->hdr_len;
	for (i = 0; i < fw->nsections; i++) {
		sh = hdr + RTWB_FW_HDR_SIZE + i * RTWB_FW_SEC_HDR_SIZE;
		sec = &fw->sections[i];
		w1 = rtwb_le32(sh + 4);
		sec->type = FIELD_GET(FWSECTION_HDR_W1_SECTIONTYPE, w1);
		sec->len = FIELD_GET(FWSECTION_HDR_W1_SEC_SIZE, w1);
		if (w1 & FWSECTION_HDR_W1_CHECKSUM)
			sec->len += FWDL_SECTION_CHKSUM_LEN;
		sec->dladdr = rtwb_le32(sh) & 0x1fffffff;
		sec->addr = bin;

		mssc_len = 0;
		if (sec->type == FWDL_SECURITY_SECTION_TYPE) {
			mssc = rtwb_le32(sh + 8);
			if ((mssc & FORMATTED_MSSC_MASK) == FORMATTED_MSSC) {
				/* Only used by newer, secure-boot firmware. */
				printf("%s: formatted MSS section not "
				    "supported\n", DEVNAME(sc));
				return ENOTSUP;
			}
			/* Trailing signatures; only sent with secure boot. */
			mssc_len = mssc * FWDL_SECURITY_SIGLEN;
		}
		if (sec->len > end - bin || mssc_len > end - bin - sec->len)
			return EINVAL;
		DPRINTF(("%s: fw section %d: type %u len 0x%x dl 0x%08x\n",
		    DEVNAME(sc), i, sec->type, sec->len, sec->dladdr));
		bin += sec->len + mssc_len;
	}
	if (bin != end) {
		printf("%s: firmware size mismatch\n", DEVNAME(sc));
		return EINVAL;
	}
	return 0;
}

/* struct rtw89_fw_element_hdr, including its 8-byte union head. */
#define RTWB_FW_ELM_HDR_SIZE	32

/* rtw89_mfw_get_size: elements follow the last image in the container. */
static uint32_t
rtwb_mfw_get_size(struct rtwb_softc *sc)
{
	const uint8_t *info;

	/* rtwb_mfw_recognize validated the header and its image table. */
	info = sc->sc_fw.file + RTWB_MFW_HDR_SIZE +
	    (sc->sc_fw.file[1] - 1) * RTWB_MFW_INFO_SIZE;
	return rtwb_le32(info + 4) + rtwb_le32(info + 8);
}

/*
 * rtw89_build_phy_tbl_from_elm: the table points at the element's register
 * pairs in the firmware file. Returns 1 if the element is ignored.
 */
static int
rtwb_fw_elm_phy_tbl(struct rtwb_softc *sc, const uint8_t *elm, uint32_t id,
    uint32_t size)
{
	struct rtwb_fw_elm_info *ei = &sc->sc_fw.elm;
	struct rtwb_phy_table *tbl;
	uint16_t aid;
	uint8_t idx;
	int rf_path = -1;

	switch (id) {
	case RTW89_FW_ELEMENT_ID_BB_REG:
		tbl = &ei->bb_tbl;
		break;
	case RTW89_FW_ELEMENT_ID_BB_GAIN:
		tbl = &ei->bb_gain;
		break;
	case RTW89_FW_ELEMENT_ID_RADIO_A:
	case RTW89_FW_ELEMENT_ID_RADIO_B:
	case RTW89_FW_ELEMENT_ID_RADIO_C:
	case RTW89_FW_ELEMENT_ID_RADIO_D:
		rf_path = RF_PATH_A + (id - RTW89_FW_ELEMENT_ID_RADIO_A);
		/* rf_radio[] slots beyond our paths are never used. */
		idx = elm[24];		/* u.reg2.idx */
		if (idx >= RTWB_RF_PATH_NUM)
			return 1;
		tbl = &ei->rf_radio[idx];
		break;
	case RTW89_FW_ELEMENT_ID_RF_NCTL:
		tbl = &ei->rf_nctl;
		break;
	default:
		return 1;
	}

	/* rtw89_hal::aid is 0 on AX chips. */
	aid = elm[12] | (elm[13] << 8);
	if (aid != 0 || tbl->regs != NULL)
		return 1;

	tbl->regs = (const struct rtwb_reg2_def *)(elm + RTWB_FW_ELM_HDR_SIZE);
	tbl->n_regs = size / sizeof(struct rtwb_reg2_def);
	tbl->rf_path = rf_path;
	return 0;
}

/*
 * rtw89_fw_recognize_txpwr_from_elm: take the element made for our RFE
 * type, else the default (RFE 0) one; the last match wins. Entries are
 * used in place in the firmware file.
 */
static int
rtwb_fw_elm_txpwr(struct rtwb_softc *sc, const uint8_t *elm, int idx)
{
	struct rtwb_txpwr_conf *conf = &sc->sc_txpwr->conf[idx];
	uint8_t rfe_type = elm[26];	/* u.txpwr.rfe_type */
	uint16_t aid;

	aid = elm[12] | (elm[13] << 8);
	if (aid != 0)
		return 1;

	if (rfe_type != sc->sc_efuse.rfe_type &&
	    (rfe_type != RTW89_TXPWR_CONF_DFLT_RFE_TYPE ||
	    (conf->data != NULL &&
	    conf->rfe_type != RTW89_TXPWR_CONF_DFLT_RFE_TYPE)))
		return 0;

	conf->rfe_type = rfe_type;
	conf->ent_sz = elm[27];
	conf->num_ents = rtwb_le32(elm + 28);
	conf->data = elm + RTWB_FW_ELM_HDR_SIZE;
	return 0;
}

/*
 * rtw89_build_txpwr_trk_tbl_from_elm: the element holds one row of
 * DELTA_SWINGIDX_SIZE deltas per subband for each type in its bitmap.
 */
static int
rtwb_fw_elm_txpwr_trk(struct rtwb_softc *sc, const uint8_t *elm,
    uint32_t size)
{
	struct rtwb_fw_elm_info *ei = &sc->sc_fw.elm;
	const uint32_t needed = RTW89_DEFAULT_NEEDED_FW_TXPWR_TRK_5GHZ |
	    RTW89_DEFAULT_NEEDED_FW_TXPWR_TRK_2GHZ;
	const int8_t (*rows)[DELTA_SWINGIDX_SIZE];
	uint32_t bitmap, offset = 0;
	uint16_t aid;
	int subband, type;

	aid = elm[12] | (elm[13] << 8);
	if (aid != 0)
		return 1;

	bitmap = rtwb_le32(elm + 24);	/* u.txpwr_trk.bitmap */
	if ((bitmap & needed) != needed) {
		printf("%s: needed txpwr trk bitmap %08x but %08x\n",
		    DEVNAME(sc), needed, bitmap);
		return ENOENT;
	}

	memset(ei->txpwr_trk, 0, sizeof(ei->txpwr_trk));
	rows = (const int8_t (*)[DELTA_SWINGIDX_SIZE])
	    (elm + RTWB_FW_ELM_HDR_SIZE);
	for (type = 0; bitmap; type++, bitmap >>= 1) {
		if (!(bitmap & BIT(0)))
			continue;

		if (type >= __RTW89_FW_TXPWR_TRK_TYPE_6GHZ_START &&
		    type <= __RTW89_FW_TXPWR_TRK_TYPE_6GHZ_MAX)
			subband = 4;
		else if (type >= __RTW89_FW_TXPWR_TRK_TYPE_5GHZ_START &&
		    type <= __RTW89_FW_TXPWR_TRK_TYPE_5GHZ_MAX)
			subband = 3;
		else if (type >= __RTW89_FW_TXPWR_TRK_TYPE_2GHZ_START &&
		    type <= __RTW89_FW_TXPWR_TRK_TYPE_2GHZ_MAX)
			subband = 1;
		else
			break;

		ei->txpwr_trk[type] = &rows[offset];

		offset += subband;
		if (offset * DELTA_SWINGIDX_SIZE > size) {
			printf("%s: unexpected txpwr trk offset %u over "
			    "size %u\n", DEVNAME(sc), offset, size);
			memset(ei->txpwr_trk, 0, sizeof(ei->txpwr_trk));
			return EFAULT;
		}
	}
	return 0;
}

/*
 * rtw89_recognize_regd_from_elm with rtw89_regd_entcpy: entries shorter
 * than struct rtw89_fw_regd_entry (9 bytes) get the defaults, unknown
 * regulations map to RTW89_NA. The latter element wins.
 */
static int
rtwb_fw_elm_regd(struct rtwb_softc *sc, const uint8_t *elm)
{
	struct rtwb_txpwr_info *txp = sc->sc_txpwr;
	uint8_t entry[9], ent_sz = elm[27];	/* u.regd.ent_sz */
	uint32_t i, num_ents = rtwb_le32(elm + 28);
	const uint8_t *cursor = elm + RTWB_FW_ELM_HDR_SIZE;
	struct rtwb_regd *regd;
	int band;

	/* RTW89_REGD_MAX_COUNTRY_NUM */
	if (num_ents > UINT8_MAX) {
		printf("%s: regd element ents (%u) are over max num (%d)\n",
		    DEVNAME(sc), num_ents, UINT8_MAX);
		return 1;
	}

	free(txp->regd_map, M_DEVBUF, txp->regd_nr * sizeof(*txp->regd_map));
	txp->regd_map = mallocarray(num_ents, sizeof(*txp->regd_map),
	    M_DEVBUF, M_WAITOK | M_ZERO);
	txp->regd_nr = num_ents;

	for (i = 0; i < num_ents; i++, cursor += ent_sz) {
		/* alpha2, rule_2ghz/5ghz/6ghz (RTW89_NA), fmap (0) */
		memset(entry, 0, sizeof(entry));
		entry[2] = entry[3] = entry[4] = RTW89_NA;
		memcpy(entry, cursor, MIN(sizeof(entry), ent_sz));

		regd = &txp->regd_map[i];
		regd->alpha2[0] = entry[0];
		regd->alpha2[1] = entry[1];
		regd->alpha2[2] = '\0';
		for (band = 0; band < RTW89_BAND_NUM; band++)
			regd->txpwr_regd[band] = entry[2 + band] <
			    RTW89_REGD_NUM ? entry[2 + band] : RTW89_NA;
	}
	return 0;
}

/*
 * One element (an entry of rtw89's __fw_element_handlers). Returns 0 if
 * it was recognized, 1 if it is ignored, or an error. DA (antenna gain)
 * TX power limits are not taken: rtw89 only applies them with an ACPI
 * antenna gain table (rtw89_can_apply_ant_gain).
 */
static int
rtwb_fw_elm_handle(struct rtwb_softc *sc, const uint8_t *elm, uint32_t id,
    uint32_t size)
{
	switch (id) {
	case RTW89_FW_ELEMENT_ID_BB_REG:
	case RTW89_FW_ELEMENT_ID_BB_GAIN:
	case RTW89_FW_ELEMENT_ID_RADIO_A:
	case RTW89_FW_ELEMENT_ID_RADIO_B:
	case RTW89_FW_ELEMENT_ID_RADIO_C:
	case RTW89_FW_ELEMENT_ID_RADIO_D:
	case RTW89_FW_ELEMENT_ID_RF_NCTL:
		return rtwb_fw_elm_phy_tbl(sc, elm, id, size);
	case RTW89_FW_ELEMENT_ID_TXPWR_BYRATE:
		return rtwb_fw_elm_txpwr(sc, elm, RTWB_TXPWR_BYRATE);
	case RTW89_FW_ELEMENT_ID_TXPWR_LMT_2GHZ:
		return rtwb_fw_elm_txpwr(sc, elm, RTWB_TXPWR_LMT_2GHZ);
	case RTW89_FW_ELEMENT_ID_TXPWR_LMT_5GHZ:
		return rtwb_fw_elm_txpwr(sc, elm, RTWB_TXPWR_LMT_5GHZ);
	case RTW89_FW_ELEMENT_ID_TXPWR_LMT_RU_2GHZ:
		return rtwb_fw_elm_txpwr(sc, elm, RTWB_TXPWR_LMT_RU_2GHZ);
	case RTW89_FW_ELEMENT_ID_TXPWR_LMT_RU_5GHZ:
		return rtwb_fw_elm_txpwr(sc, elm, RTWB_TXPWR_LMT_RU_5GHZ);
	case RTW89_FW_ELEMENT_ID_TX_SHAPE_LMT:
		return rtwb_fw_elm_txpwr(sc, elm, RTWB_TXPWR_TX_SHAPE_LMT);
	case RTW89_FW_ELEMENT_ID_TX_SHAPE_LMT_RU:
		return rtwb_fw_elm_txpwr(sc, elm, RTWB_TXPWR_TX_SHAPE_LMT_RU);
	case RTW89_FW_ELEMENT_ID_TXPWR_TRK:
		return rtwb_fw_elm_txpwr_trk(sc, elm, size);
	case RTW89_FW_ELEMENT_ID_REGD:
		return rtwb_fw_elm_regd(sc, elm);
	default:
		return 1;
	}
}

/*
 * rtw89_fw_recognize_elements: walk the 16-byte aligned elements after
 * the firmware images. Needs the efuse RFE type, so it runs after the
 * efuse is parsed. The file buffer is malloc(9)-aligned, so the register
 * pairs are 32-bit aligned.
 *
 * rtw89 tolerates missing elements on this chip (it is in transition) by
 * falling back to built-in tables. rtwb has none of those tables and
 * requires every element, plus a TXPWR element usable for our RFE type.
 */
int
rtwb_fw_recognize_elements(struct rtwb_softc *sc)
{
	/* The BB gain table is added: rtwb has no built-in fallback. */
	const uint32_t needed = RTW89_AX_GEN_DEF_NEEDED_FW_ELEMENTS_NO_6GHZ |
	    BIT(RTW89_FW_ELEMENT_ID_BB_GAIN);
	struct rtwb_fw *fw = &sc->sc_fw;
	const uint8_t *elm;
	uint32_t found = 0, id, size;
	size_t offset;
	int error = 0, i;

	if (sc->sc_txpwr == NULL)
		sc->sc_txpwr = malloc(sizeof(*sc->sc_txpwr), M_DEVBUF,
		    M_WAITOK | M_ZERO);

	offset = roundup(rtwb_mfw_get_size(sc), RTW89_FW_ELEMENT_ALIGN);
	while (offset + RTWB_FW_ELM_HDR_SIZE < fw->filesize) {
		elm = fw->file + offset;
		id = rtwb_le32(elm);
		size = rtwb_le32(elm + 4);
		if (size > fw->filesize - offset - RTWB_FW_ELM_HDR_SIZE) {
			printf("%s: firmware element size exceeds\n",
			    DEVNAME(sc));
			break;
		}
		error = rtwb_fw_elm_handle(sc, elm, id, size);
		if (error == 0)
			found |= 1U << id;
		else if (error != 1)
			goto fail;
		offset = roundup(offset + RTWB_FW_ELM_HDR_SIZE + size,
		    RTW89_FW_ELEMENT_ALIGN);
	}

	error = ENOENT;
	if ((found & needed) != needed) {
		printf("%s: firmware elements 0x%08x are missing\n",
		    DEVNAME(sc), needed & ~found);
		goto fail;
	}
	for (i = 0; i < RTWB_TXPWR_CONF_NUM; i++) {
		if (sc->sc_txpwr->conf[i].data == NULL) {
			printf("%s: no TX power table %d for RFE type %u\n",
			    DEVNAME(sc), i, sc->sc_efuse.rfe_type);
			goto fail;
		}
	}
	DPRINTF(("%s: PHY tables: BB %u, gain %u, radio A %u, radio B %u, "
	    "NCTL %u\n", DEVNAME(sc), fw->elm.bb_tbl.n_regs,
	    fw->elm.bb_gain.n_regs, fw->elm.rf_radio[0].n_regs,
	    fw->elm.rf_radio[1].n_regs, fw->elm.rf_nctl.n_regs));
	return 0;

fail:
	memset(&fw->elm, 0, sizeof(fw->elm));
	rtwb_txpwr_free(sc);
	return error;
}

/* request_firmware + rtw89_fw_recognize (normal firmware only) */
int
rtwb_fw_load(struct rtwb_softc *sc)
{
	struct rtwb_fw *fw = &sc->sc_fw;
	int error;

	if (fw->file != NULL)
		return 0;

	error = loadfirmware(RTWB_FW_NAME, &fw->file, &fw->filesize);
	if (error) {
		printf("%s: could not read firmware %s (%d)\n", DEVNAME(sc),
		    RTWB_FW_NAME, error);
		return error;
	}

	/* rtw89_fw_recognize tries the CE variant first. */
	error = rtwb_mfw_recognize(sc, RTW89_FW_NORMAL_CE);
	if (error == ENOENT)
		error = rtwb_mfw_recognize(sc, RTW89_FW_NORMAL);
	if (error == 0)
		error = rtwb_fw_hdr_parse(sc);
	if (error) {
		printf("%s: invalid firmware %s (%d)\n", DEVNAME(sc),
		    RTWB_FW_NAME, error);
		free(fw->file, M_DEVBUF, fw->filesize);
		fw->file = NULL;
		return error;
	}
	return 0;
}

/*
 * rtw89_fw_download_hdr: the image header goes first, with an H2C header
 * and the chunk size patched in (__rtw89_fw_download_tweak_hdr_v0).
 */
static int
rtwb_fw_download_hdr(struct rtwb_softc *sc)
{
	struct rtwb_fw *fw = &sc->sc_fw;
	uint8_t buf[H2C_HEADER_LEN + 256];
	uint32_t len = fw->hdr_len - fw->dyn_hdr_len, w7;
	uint32_t hdr0, hdr1;
	int error;

	if (len < RTWB_FW_HDR_SIZE || H2C_HEADER_LEN + len > sizeof(buf))
		return EINVAL;

	hdr0 = FIELD_PREP(H2C_HDR_DEL_TYPE, FWCMD_TYPE_H2C) |
	    FIELD_PREP(H2C_HDR_CAT, H2C_CAT_MAC) |
	    FIELD_PREP(H2C_HDR_CLASS, H2C_CL_MAC_FWDL) |
	    FIELD_PREP(H2C_HDR_FUNC, H2C_FUNC_MAC_FWHDR_DL) |
	    FIELD_PREP(H2C_HDR_H2C_SEQ, sc->sc_h2c_seq);
	hdr1 = FIELD_PREP(H2C_HDR_TOTAL_LEN, len + H2C_HEADER_LEN);
	htolem32((uint32_t *)&buf[0], hdr0);
	htolem32((uint32_t *)&buf[4], hdr1);

	memcpy(buf + H2C_HEADER_LEN, fw->img, len);
	w7 = rtwb_le32(buf + H2C_HEADER_LEN + 28);
	w7 = (w7 & ~FW_HDR_W7_PART_SIZE) |
	    FIELD_PREP(FW_HDR_W7_PART_SIZE, fw->part_size);
	htolem32((uint32_t *)&buf[H2C_HEADER_LEN + 28], w7);

	if ((error = rtwb_pci_h2c_tx(sc, buf, H2C_HEADER_LEN + len, 0)) != 0)
		return error;

	if (rtwb_mac_fwdl_check_path_ready(sc, 0)) {
		printf("%s: firmware download path not ready\n", DEVNAME(sc));
		return ETIMEDOUT;
	}
	rtwb_write32(sc, R_AX_HALT_H2C_CTRL, 0);
	rtwb_write32(sc, R_AX_HALT_C2H_CTRL, 0);
	return 0;
}

/* __rtw89_fw_download_main: each section in part_size chunks, no header. */
static int
rtwb_fw_download_sections(struct rtwb_softc *sc)
{
	struct rtwb_fw *fw = &sc->sc_fw;
	const struct rtwb_fw_section *sec;
	const uint8_t *p;
	uint32_t resid, n;
	int i, error;

	for (i = 0; i < fw->nsections; i++) {
		sec = &fw->sections[i];
		p = sec->addr;
		for (resid = sec->len; resid > 0; resid -= n, p += n) {
			n = MIN(resid, fw->part_size);
			if ((error = rtwb_pci_h2c_tx(sc, p, n, 1)) != 0) {
				printf("%s: firmware section %d: H2C failed "
				    "(%d)\n", DEVNAME(sc), i, error);
				return error;
			}
		}
	}
	return 0;
}

/* rtw89_fw_check_rdy(RTW89_FWDL_CHECK_FREERTOS_DONE) */
static int
rtwb_fw_check_rdy(struct rtwb_softc *sc)
{
	uint32_t v;
	int sts;

	if (rtwb_poll32(sc, R_AX_WCPU_FW_CTRL, B_AX_WCPU_FWDL_STS_MASK,
	    FIELD_PREP(B_AX_WCPU_FWDL_STS_MASK, RTW89_FWDL_WCPU_FW_INIT_RDY),
	    1, FWDL_WAIT_CNT, &v) == 0) {
		sc->sc_flags |= RTWB_F_FW_RDY;
		return 0;
	}

	sts = FIELD_GET(B_AX_WCPU_FWDL_STS_MASK, v);
	switch (sts) {
	case RTW89_FWDL_CHECKSUM_FAIL:
		printf("%s: firmware checksum failure\n", DEVNAME(sc));
		return EINVAL;
	case RTW89_FWDL_SECURITY_FAIL:
		printf("%s: firmware security failure\n", DEVNAME(sc));
		return EINVAL;
	case RTW89_FWDL_CV_NOT_MATCH:
		printf("%s: firmware does not match chip cut\n", DEVNAME(sc));
		return EINVAL;
	default:
		printf("%s: unexpected firmware status %d\n", DEVNAME(sc), sts);
		return EBUSY;
	}
}

/* __rtw89_fw_download, normal firmware, AX generation. */
static int
rtwb_fw_download_once(struct rtwb_softc *sc)
{
	int error;

	rtwb_mac_disable_cpu(sc);
	if ((error = rtwb_mac_enable_cpu(sc, 0, 1)) != 0)
		return error;

	if (rtwb_mac_fwdl_check_path_ready(sc, 1)) {
		printf("%s: H2C path not ready\n", DEVNAME(sc));
		error = ETIMEDOUT;
		goto fail;
	}
	if ((error = rtwb_fw_download_hdr(sc)) != 0)
		goto fail;
	if ((error = rtwb_fw_download_sections(sc)) != 0)
		goto fail;

	sc->sc_h2c_seq = 0;
	sc->sc_h2c_counter = 0;
	sc->sc_c2h_counter = 0;
	sc->sc_rpwm_seq_num = RPWM_SEQ_NUM_MAX;
	sc->sc_cpwm_seq_num = CPWM_SEQ_NUM_MAX;
	delay(5000);
	if ((error = rtwb_fw_check_rdy(sc)) != 0)
		goto fail;
	return 0;

fail:
	/* rtw89_fw_dl_fail_dump, read-only part */
	printf("%s: firmware download failed: 0x1e0 = 0x%08x, 0x%x = 0x%08x\n",
	    DEVNAME(sc), rtwb_read32(sc, R_AX_WCPU_FW_CTRL), R_AX_BOOT_DBG,
	    rtwb_read32(sc, R_AX_BOOT_DBG));
	return error;
}

/* rtw89_fw_download: up to five attempts. */
int
rtwb_fw_download(struct rtwb_softc *sc)
{
	int i, error;

	/*
	 * Secure-boot parts need a signature selected by efuse data and a
	 * patched section length. This chip is not one; refuse rather than
	 * send a firmware image the boot ROM would reject.
	 */
	if (sc->sc_fw_sec.secure_boot) {
		printf("%s: secure boot not supported\n", DEVNAME(sc));
		return ENOTSUP;
	}

	for (i = 0; i < 5; i++) {
		if ((error = rtwb_fw_download_once(sc)) == 0)
			return 0;
	}
	return error;
}

/*
 * With RTWB_DEBUG and the interface's debug flag, log each H2C and C2H
 * message as 32-bit little-endian words (tools/rtwbt/h2clog.py).
 */
void
rtwb_fw_dump_msg(struct rtwb_softc *sc, const char *kind, const uint8_t *buf,
    size_t len)
{
#ifdef RTWB_DEBUG
	uint8_t w[4];
	size_t i, j;
	uint32_t hdr0;
	int sec_key = 0;

	if (!(sc->sc_ic.ic_if.if_flags & IFF_DEBUG))
		return;
	/* Never print keys: SEC_UPD has them in payload words 2-5. */
	if (strcmp(kind, "h2c") == 0 && len >= H2C_HEADER_LEN + H2C_SEC_CAM_LEN) {
		hdr0 = lemtoh32((const uint32_t *)buf);
		sec_key = FIELD_GET(H2C_HDR_CAT, hdr0) == H2C_CAT_MAC &&
		    FIELD_GET(H2C_HDR_CLASS, hdr0) == H2C_CL_MAC_SEC_CAM &&
		    FIELD_GET(H2C_HDR_FUNC, hdr0) == H2C_FUNC_MAC_SEC_UPD;
	}
	printf("%s: %s %zu", DEVNAME(sc), kind, len);
	for (i = 0; i < len; i += 4) {
		for (j = 0; j < 4; j++)
			w[j] = i + j < len ? buf[i + j] : 0;
		if (sec_key && i >= H2C_HEADER_LEN + 8 &&
		    i < H2C_HEADER_LEN + 24)
			memset(w, 0, sizeof(w));
		printf(" %08x", w[0] | w[1] << 8 | w[2] << 16 |
		    (uint32_t)w[3] << 24);
	}
	printf("\n");
#endif
}

/*
 * Send a firmware command over the H2C DMA queue: rtw89_h2c_pkt_set_hdr
 * followed by rtw89_h2c_tx. rack/dack ask the firmware to acknowledge
 * receipt/completion; on AX every fourth command requests a receive ack.
 */
int
rtwb_fw_h2c_send(struct rtwb_softc *sc, uint8_t cat, uint8_t class,
    uint8_t func, int rack, int dack, const void *payload, size_t len)
{
	uint8_t *buf;
	size_t buflen = H2C_HEADER_LEN + len;
	uint32_t hdr0, hdr1;
	int error, s;

	buf = malloc(buflen, M_DEVBUF, M_NOWAIT);
	if (buf == NULL)
		return ENOMEM;

	/*
	 * The RX path sends commands too (rtwb_fw_h2c_rssi_offload), so
	 * the sequence number and the ring are only touched at IPL_NET.
	 */
	s = splnet();
	if (sc->sc_h2c_seq % 4 == 0)
		rack = 1;
	hdr0 = FIELD_PREP(H2C_HDR_DEL_TYPE, FWCMD_TYPE_H2C) |
	    FIELD_PREP(H2C_HDR_CAT, cat) |
	    FIELD_PREP(H2C_HDR_CLASS, class) |
	    FIELD_PREP(H2C_HDR_FUNC, func) |
	    FIELD_PREP(H2C_HDR_H2C_SEQ, sc->sc_h2c_seq);
	hdr1 = FIELD_PREP(H2C_HDR_TOTAL_LEN, buflen) |
	    (rack ? H2C_HDR_REC_ACK : 0) |
	    (dack ? H2C_HDR_DONE_ACK : 0);
	htolem32((uint32_t *)&buf[0], hdr0);
	htolem32((uint32_t *)&buf[4], hdr1);
	memcpy(buf + H2C_HEADER_LEN, payload, len);
	sc->sc_h2c_seq++;

	/* rtw89_h2c_tx drops commands while the chip is powered off. */
	error = 0;
	if (sc->sc_flags & RTWB_F_POWERON) {
		rtwb_fw_dump_msg(sc, "h2c", buf, buflen);
		error = rtwb_pci_h2c_tx(sc, buf, buflen, 0);
	}
	splx(s);
	if (error)
		printf("%s: failed to send H2C %u/%u/%u (%d)\n", DEVNAME(sc),
		    cat, class, func, error);
	explicit_bzero(buf, buflen);	/* may hold a key (SEC_UPD) */
	free(buf, M_DEVBUF, buflen);
	return error;
}

/*
 * rtw89_h2c_tx_and_wait on rtwdev->mac.fw_ofld_wait: send a firmware
 * offload command and sleep until the event completing `cond' arrives
 * (rtwb_fw_complete_cond, from the interrupt handler), for at most
 * RTW89_WAIT_FOR_COND_TIMEOUT (100 ms). Callers hold sc_ioctl_rwl, so
 * there is one waiter at a time.
 */
static int
rtwb_fw_h2c_send_wait(struct rtwb_softc *sc, uint8_t func,
    const void *payload, size_t len, u_int cond)
{
	struct rtwb_wait_info *wait = &sc->sc_fw_ofld_wait;
	int error, s;

	rw_assert_wrlock(&sc->sc_ioctl_rwl);

	s = splnet();
	wait->cond = cond;
	wait->done = 0;
	error = rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FW_OFLD, func,
	    1, 1, payload, len);
	if (error == 0 && !wait->done)
		tsleep_nsec(wait, 0, "rtwbofld", MSEC_TO_NSEC(100));
	if (error == 0 && !wait->done)
		error = ETIMEDOUT;
	wait->cond = RTW89_WAIT_COND_IDLE;
	splx(s);

	if (error)
		return error;
	return wait->err ? EFAULT : 0;
}

/* rtw89_complete_cond on rtwdev->mac.fw_ofld_wait; called at IPL_NET. */
void
rtwb_fw_complete_cond(struct rtwb_softc *sc, u_int cond, int err)
{
	struct rtwb_wait_info *wait = &sc->sc_fw_ofld_wait;

	if (wait->cond != cond)
		return;
	wait->cond = RTW89_WAIT_COND_IDLE;
	wait->err = err;
	wait->done = 1;
	wakeup(wait);
}

/* RTW89_SET_FWCMD_PACKET_OFLD_{PKT_IDX,PKT_OP,PKT_LENGTH} */
#define RTWB_FWCMD_PACKET_OFLD_PKT_IDX		GENMASK(7, 0)
#define RTWB_FWCMD_PACKET_OFLD_PKT_OP		GENMASK(10, 8)
#define RTWB_FWCMD_PACKET_OFLD_PKT_LENGTH	GENMASK(31, 16)

/* rtw89_fw_h2c_del_pkt_offload */
int
rtwb_fw_h2c_del_pkt_offload(struct rtwb_softc *sc, uint8_t id)
{
	uint32_t cmd;
	int error;

	cmd = htole32(FIELD_PREP(RTWB_FWCMD_PACKET_OFLD_PKT_IDX, id) |
	    FIELD_PREP(RTWB_FWCMD_PACKET_OFLD_PKT_OP, RTW89_PKT_OFLD_OP_DEL));
	error = rtwb_fw_h2c_send_wait(sc, H2C_FUNC_PACKET_OFLD, &cmd,
	    H2C_LEN_PKT_OFLD,
	    RTW89_FW_OFLD_WAIT_COND_PKT_OFLD(id, RTW89_PKT_OFLD_OP_DEL));
	if (error) {
		DPRINTF(("%s: failed to del pkt ofld: id %u, error %d\n",
		    DEVNAME(sc), id, error));
		return error;
	}

	clrbit(sc->sc_pkt_offload, id);
	return 0;
}

/* __rtw89_fw_h2c_add_pkt_offload */
static int
rtwb_fw_h2c_add_pkt_offload_once(struct rtwb_softc *sc, uint8_t *id,
    const uint8_t *pkt, size_t pkt_len)
{
	size_t len = H2C_LEN_PKT_OFLD + pkt_len;
	uint8_t *buf;
	uint32_t cmd;
	u_int alloc_id;
	int error;

	/* rtw89_core_acquire_bit_map */
	for (alloc_id = 0; alloc_id < RTW89_MAX_PKT_OFLD_NUM; alloc_id++)
		if (isclr(sc->sc_pkt_offload, alloc_id))
			break;
	if (alloc_id == RTW89_MAX_PKT_OFLD_NUM)
		return ENOSPC;
	setbit(sc->sc_pkt_offload, alloc_id);
	*id = alloc_id;

	cmd = htole32(FIELD_PREP(RTWB_FWCMD_PACKET_OFLD_PKT_IDX, alloc_id) |
	    FIELD_PREP(RTWB_FWCMD_PACKET_OFLD_PKT_OP, RTW89_PKT_OFLD_OP_ADD) |
	    FIELD_PREP(RTWB_FWCMD_PACKET_OFLD_PKT_LENGTH, pkt_len));
	buf = malloc(len, M_DEVBUF, M_WAITOK);
	memcpy(buf, &cmd, sizeof(cmd));
	memcpy(buf + H2C_LEN_PKT_OFLD, pkt, pkt_len);
	error = rtwb_fw_h2c_send_wait(sc, H2C_FUNC_PACKET_OFLD, buf, len,
	    RTW89_FW_OFLD_WAIT_COND_PKT_OFLD(alloc_id, RTW89_PKT_OFLD_OP_ADD));
	free(buf, M_DEVBUF, len);
	if (error) {
		DPRINTF(("%s: failed to add pkt ofld: id %u, error %d\n",
		    DEVNAME(sc), alloc_id, error));
		/*
		 * Firmware may consider that it has added this entry
		 * successfully even though the H2C return timeout.
		 * Send a delete H2C command to drop it, and thus the
		 * next add on the same id won't be rejected as duplicate.
		 */
		rtwb_fw_h2c_del_pkt_offload(sc, alloc_id);
		clrbit(sc->sc_pkt_offload, alloc_id);
		return EAGAIN;
	}

	return 0;
}

/* rtw89_fw_h2c_add_pkt_offload */
int
rtwb_fw_h2c_add_pkt_offload(struct rtwb_softc *sc, uint8_t *id,
    const uint8_t *pkt, size_t pkt_len)
{
	int error;

	error = rtwb_fw_h2c_add_pkt_offload_once(sc, id, pkt, pkt_len);
	if (error == EAGAIN)
		error = rtwb_fw_h2c_add_pkt_offload_once(sc, id, pkt, pkt_len);
	return error;
}

/* rtw89_fw_h2c_scan_list_offload_ax (no extra operating channel) */
int
rtwb_fw_h2c_scan_list_offload(struct rtwb_softc *sc,
    const struct rtwb_mac_chinfo *chans, int ch_num)
{
	size_t len = 4 + ch_num * RTW89_MAC_CHINFO_SIZE;
	const struct rtwb_mac_chinfo *ch_info;
	uint8_t *buf;
	uint32_t *elem;
	int error, i;

	/* struct rtw89_h2c_chinfo */
	buf = malloc(len, M_DEVBUF, M_WAITOK | M_ZERO);
	buf[0] = ch_num;
	buf[1] = RTW89_MAC_CHINFO_SIZE / 4;	/* in unit of 4 bytes */
	for (i = 0; i < ch_num; i++) {
		ch_info = &chans[i];
		elem = (uint32_t *)&buf[4 + i * RTW89_MAC_CHINFO_SIZE];
		elem[0] = htole32(
		    FIELD_PREP(RTW89_H2C_CHINFO_W0_PERIOD, ch_info->period) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W0_DWELL, ch_info->dwell_time) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W0_CENTER_CH,
		    ch_info->central_ch) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W0_PRI_CH, ch_info->pri_ch));
		elem[1] = htole32(
		    FIELD_PREP(RTW89_H2C_CHINFO_W1_BW, ch_info->bw) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W1_ACTION,
		    ch_info->notify_action) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W1_NUM_PKT, ch_info->num_pkt) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W1_TX, ch_info->tx_pkt) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W1_PAUSE_DATA,
		    ch_info->pause_data) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W1_BAND, ch_info->ch_band) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W1_PKT_ID, ch_info->probe_id) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W1_DFS, ch_info->dfs_ch) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W1_TX_NULL, ch_info->tx_null) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W1_RANDOM,
		    ch_info->rand_seq_num));
		elem[2] = htole32(
		    FIELD_PREP(RTW89_H2C_CHINFO_W2_PKT0, ch_info->pkt_id[0]) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W2_PKT1, ch_info->pkt_id[1]) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W2_PKT2, ch_info->pkt_id[2]) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W2_PKT3, ch_info->pkt_id[3]));
		elem[3] = htole32(
		    FIELD_PREP(RTW89_H2C_CHINFO_W3_PKT4, ch_info->pkt_id[4]) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W3_PKT5, ch_info->pkt_id[5]) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W3_PKT6, ch_info->pkt_id[6]) |
		    FIELD_PREP(RTW89_H2C_CHINFO_W3_PKT7, ch_info->pkt_id[7]));
	}

	error = rtwb_fw_h2c_send_wait(sc, H2C_FUNC_ADD_SCANOFLD_CH, buf, len,
	    RTW89_SCANOFLD_WAIT_COND_ADD_CH);
	free(buf, M_DEVBUF, len);
	return error;
}

/*
 * rtw89_fw_h2c_scan_offload_ax with rtw89_hw_scan_offload's options for
 * a vif that is not connected: no target (operating) channel, no delay,
 * scan once (struct rtw89_scan_option zeroed but for `enable').
 */
int
rtwb_fw_h2c_scan_offload(struct rtwb_softc *sc, int enable)
{
	const struct rtwb_vif *vif = &sc->sc_vif;
	uint32_t h2c[7] = { 0 };	/* struct rtw89_h2c_scanofld */

	h2c[0] = htole32(FIELD_PREP(RTW89_H2C_SCANOFLD_W0_MACID, vif->mac_id) |
	    FIELD_PREP(RTW89_H2C_SCANOFLD_W0_PORT_ID, vif->port) |
	    FIELD_PREP(RTW89_H2C_SCANOFLD_W0_BAND, vif->mac_idx) |
	    FIELD_PREP(RTW89_H2C_SCANOFLD_W0_OPERATION, enable));
	h2c[1] = htole32(RTW89_H2C_SCANOFLD_W1_NOTIFY_END |
	    FIELD_PREP(RTW89_H2C_SCANOFLD_W1_TARGET_CH_MODE, 0) |
	    FIELD_PREP(RTW89_H2C_SCANOFLD_W1_START_MODE,
	    RTW89_SCAN_IMMEDIATE) |
	    FIELD_PREP(RTW89_H2C_SCANOFLD_W1_SCAN_TYPE, RTW89_SCAN_ONCE));
	/* norm_pd, slow_pd and the TSF are 0. */

	return rtwb_fw_h2c_send_wait(sc, H2C_FUNC_SCANOFLD, h2c, sizeof(h2c),
	    enable ? RTW89_SCANOFLD_WAIT_COND_START :
	    RTW89_SCANOFLD_WAIT_COND_STOP);
}

/* rtw89_fw_h2c_set_ofld_cfg */
int
rtwb_fw_h2c_set_ofld_cfg(struct rtwb_softc *sc)
{
	static const uint8_t cfg[] = {
		0x09, 0x00, 0x00, 0x00, 0x5e, 0x00, 0x00, 0x00
	};

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FW_OFLD,
	    H2C_FUNC_OFLD_CFG, 0, 1, cfg, sizeof(cfg));
}

/* rtw89_fw_h2c_rf_reg: one page of RF register values for the firmware. */
int
rtwb_fw_h2c_rf_reg(struct rtwb_softc *sc, const struct rtwb_rf_reg_info *info,
    uint16_t len, uint8_t page)
{
	uint8_t class = info->rf_path == RF_PATH_A ?
	    H2C_CL_OUTSRC_RF_REG_A : H2C_CL_OUTSRC_RF_REG_B;

	return rtwb_fw_h2c_send(sc, H2C_CAT_OUTSRC, class, page, 0, 0,
	    info->h2c[page], len);
}

/*
 * Register-based firmware messages (rtw89_fw_msg_reg): four 32-bit words
 * each way, for use before the DMA C2H path is running.
 */
#define RTWB_H2CREG_NUM		4
#define RTWB_C2HREG_NUM		4

/* rtw89_fw_write_h2c_reg */
static int
rtwb_fw_write_h2c_reg(struct rtwb_softc *sc, uint8_t func, int content_len,
    uint32_t *w)
{
	static const uint32_t regs[RTWB_H2CREG_NUM] = {
		R_AX_H2CREG_DATA0, R_AX_H2CREG_DATA1, R_AX_H2CREG_DATA2,
		R_AX_H2CREG_DATA3
	};
	int i, len;

	for (i = 0; rtwb_read8(sc, R_AX_H2CREG_CTRL) != 0; i++) {
		if (i == 5) {
			printf("%s: firmware does not process H2C registers\n",
			    DEVNAME(sc));
			return ETIMEDOUT;
		}
		delay(1000);
	}

	len = howmany(content_len + RTW89_H2CREG_HDR_LEN, sizeof(uint32_t));
	w[0] = (w[0] & ~(RTW89_H2CREG_HDR_FUNC_MASK | RTW89_H2CREG_HDR_LEN_MASK)) |
	    FIELD_PREP(RTW89_H2CREG_HDR_FUNC_MASK, func) |
	    FIELD_PREP(RTW89_H2CREG_HDR_LEN_MASK, len);
	for (i = 0; i < RTWB_H2CREG_NUM; i++)
		rtwb_write32(sc, regs[i], w[i]);

	sc->sc_h2c_counter++;
	rtwb_write8(sc, R_AX_UDM1 + 1, (rtwb_read8(sc, R_AX_UDM1 + 1) &
	    ~(B_AX_UDM1_HALMAC_H2C_DEQ_CNT_MASK >> 8)) |
	    FIELD_PREP(B_AX_UDM1_HALMAC_H2C_DEQ_CNT_MASK >> 8,
	    sc->sc_h2c_counter));
	rtwb_write8(sc, R_AX_H2CREG_CTRL, B_AX_H2CREG_TRIGGER);
	return 0;
}

/* rtw89_fw_read_c2h_reg: returns the C2H function id in *func. */
static int
rtwb_fw_read_c2h_reg(struct rtwb_softc *sc, uint8_t *func, uint32_t *w)
{
	static const uint32_t regs[RTWB_C2HREG_NUM] = {
		R_AX_C2HREG_DATA0, R_AX_C2HREG_DATA1, R_AX_C2HREG_DATA2,
		R_AX_C2HREG_DATA3
	};
	int i;

	for (i = 0; rtwb_read8(sc, R_AX_C2HREG_CTRL) == 0; i++) {
		if (i == RTW89_C2H_TIMEOUT) {
			printf("%s: C2H register timeout\n", DEVNAME(sc));
			return ETIMEDOUT;
		}
		delay(1);
	}
	for (i = 0; i < RTWB_C2HREG_NUM; i++)
		w[i] = rtwb_read32(sc, regs[i]);
	rtwb_write8(sc, R_AX_C2HREG_CTRL, 0);
	*func = FIELD_GET(RTW89_C2HREG_HDR_FUNC_MASK, w[0]);

	sc->sc_c2h_counter++;
	rtwb_write8(sc, R_AX_UDM1 + 1, (rtwb_read8(sc, R_AX_UDM1 + 1) &
	    ~(B_AX_UDM1_HALMAC_C2H_ENQ_CNT_MASK >> 8)) |
	    FIELD_PREP(B_AX_UDM1_HALMAC_C2H_ENQ_CNT_MASK >> 8,
	    sc->sc_c2h_counter));
	return 0;
}

/*
 * rtw89_fw_msg_reg with both an H2C and a C2H message: send `h2c' and
 * return the firmware's reply in `c2h' and its function id in *c2h_func.
 */
int
rtwb_fw_msg_reg(struct rtwb_softc *sc, uint8_t h2c_func, int content_len,
    uint32_t *h2c, uint8_t *c2h_func, uint32_t *c2h)
{
	int error;

	error = rtwb_fw_write_h2c_reg(sc, h2c_func, content_len, h2c);
	if (error)
		return error;
	return rtwb_fw_read_c2h_reg(sc, c2h_func, c2h);
}

/*
 * rtw89_mac_setup_phycap (part 0 only on AX): ask the firmware for the
 * chip's spatial streams and antenna configuration.
 */
int
rtwb_fw_setup_phycap(struct rtwb_softc *sc)
{
	uint32_t h2c[RTWB_H2CREG_NUM] = { 0 }, c2h[RTWB_C2HREG_NUM];
	uint8_t func, tx_nss, rx_nss, tx_ant, rx_ant;
	int error;

	/* GET_FEATURE, part 0, no content on AX. */
	h2c[0] = FIELD_PREP(RTW89_H2CREG_GET_FEATURE_PART_NUM, 0);
	error = rtwb_fw_write_h2c_reg(sc, RTW89_FWCMD_H2CREG_FUNC_GET_FEATURE,
	    0, h2c);
	if (error == 0)
		error = rtwb_fw_read_c2h_reg(sc, &func, c2h);
	if (error == 0 && func != RTW89_FWCMD_C2HREG_FUNC_PHY_CAP)
		error = EINVAL;
	if (error) {
		printf("%s: could not read PHY capabilities (%d)\n",
		    DEVNAME(sc), error);
		return error;
	}

	tx_nss = FIELD_GET(RTW89_C2HREG_PHYCAP_W1_TX_NSS, c2h[1]);
	rx_nss = FIELD_GET(RTW89_C2HREG_PHYCAP_W0_RX_NSS, c2h[0]);
	tx_ant = FIELD_GET(RTW89_C2HREG_PHYCAP_W3_ANT_TX_NUM, c2h[3]);
	rx_ant = FIELD_GET(RTW89_C2HREG_PHYCAP_W3_ANT_RX_NUM, c2h[3]);

	/* rtw8852b_chip_info: two streams each way. */
	sc->sc_tx_nss = tx_nss ? MIN(tx_nss, 2) : 2;
	sc->sc_rx_nss = rx_nss ? MIN(rx_nss, 2) : 2;
	if (tx_ant == 1)
		sc->sc_antenna_tx = RF_B;
	if (rx_ant == 1)
		sc->sc_antenna_rx = RF_B;
	if (tx_nss == 1 && tx_ant == 2 && rx_ant == 2) {
		sc->sc_antenna_tx = RF_B;
		sc->sc_tx_path_div = 1;
	}
	DPRINTF(("%s: phycap: tx_nss %u/%u rx_nss %u/%u ant tx %u rx %u\n",
	    DEVNAME(sc), sc->sc_tx_nss, tx_nss, sc->sc_rx_nss, rx_nss,
	    tx_ant, rx_ant));
	return 0;
}

/*
 * rtw89_fw_h2c_fw_log(rtwdev, false): firmware log at level LOUD over
 * C2H, with no components selected. rtw89 selects components only when
 * the log is enabled through debugfs.
 */
int
rtwb_fw_h2c_fw_log(struct rtwb_softc *sc)
{
	uint32_t cfg[3];		/* H2C_LOG_CFG_LEN */

	/* SET_LOG_CFG_LEVEL, SET_LOG_CFG_PATH */
	cfg[0] = htole32(FIELD_PREP(GENMASK(7, 0), RTW89_FW_LOG_LEVEL_LOUD) |
	    FIELD_PREP(GENMASK(15, 8), BIT(RTW89_FW_LOG_LEVEL_C2H)));
	cfg[1] = 0;			/* SET_LOG_CFG_COMP */
	cfg[2] = 0;			/* SET_LOG_CFG_COMP_EXT */

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_FW_INFO,
	    H2C_FUNC_LOG_CFG, 0, 0, cfg, sizeof(cfg));
}

/*
 * Firmware events (C2H) received on the RX queue: rtw89_fw_c2h_irqsafe
 * handles the few that must be handled at once in interrupt context and
 * queues the rest for rtw89_fw_c2h_work.
 */

struct rtwb_c2h_attr {			/* struct rtw89_fw_c2h_attr */
	uint8_t		category;
	uint8_t		class;
	uint8_t		func;
	uint16_t	len;
};

/*
 * rtw89_fw_c2h_parse_attr. Unlike rtw89, checks that the header and the
 * length it claims fit in the received data.
 */
static int
rtwb_fw_c2h_parse_attr(struct mbuf *m, struct rtwb_c2h_attr *attr)
{
	const uint32_t *hdr = mtod(m, const uint32_t *);
	uint32_t w0, w1;

	if (m->m_len < RTW89_C2H_HEADER_LEN)
		return EINVAL;
	w0 = lemtoh32(&hdr[0]);
	w1 = lemtoh32(&hdr[1]);
	attr->category = FIELD_GET(RTW89_C2H_HDR_W0_CATEGORY, w0);
	attr->class = FIELD_GET(RTW89_C2H_HDR_W0_CLASS, w0);
	attr->func = FIELD_GET(RTW89_C2H_HDR_W0_FUNC, w0);
	attr->len = FIELD_GET(RTW89_C2H_HDR_W1_LEN, w1);
	if (attr->len > m->m_len)
		return EINVAL;
	return 0;
}

/* rtw89_mac_c2h_chk_atomic */
static int
rtwb_mac_c2h_chk_atomic(uint8_t class, uint8_t func)
{
	switch (class) {
	default:
		return 0;
	case RTW89_MAC_C2H_CLASS_INFO:
		return func == RTW89_MAC_C2H_FUNC_REC_ACK ||
		    func == RTW89_MAC_C2H_FUNC_DONE_ACK;
	case RTW89_MAC_C2H_CLASS_OFLD:
		/*
		 * Scan offload responses also have an atomic part
		 * (rtwb_scan_c2h_scanofld_rsp_atomic, called by
		 * rtwb_fw_c2h_irqsafe).
		 */
		return func == RTW89_MAC_C2H_FUNC_PKT_OFLD_RSP;
	case RTW89_MAC_C2H_CLASS_MCC:
	case RTW89_MAC_C2H_CLASS_MISC:
	case RTW89_MAC_C2H_CLASS_MLO:
	case RTW89_MAC_C2H_CLASS_MRC:
	case RTW89_MAC_C2H_CLASS_WOW:
		return 1;
	case RTW89_MAC_C2H_CLASS_AP:
		return func == RTW89_MAC_C2H_FUNC_PWR_INT_NOTIFY;
	}
}

/* rtw89_phy_c2h_chk_atomic */
static int
rtwb_phy_c2h_chk_atomic(uint8_t class, uint8_t func)
{
	switch (class) {
	case RTW89_PHY_C2H_RFK_LOG:
		switch (func) {
		case RTW89_PHY_C2H_RFK_LOG_FUNC_IQK:
		case RTW89_PHY_C2H_RFK_LOG_FUNC_DPK:
		case RTW89_PHY_C2H_RFK_LOG_FUNC_DACK:
		case RTW89_PHY_C2H_RFK_LOG_FUNC_RXDCK:
		case RTW89_PHY_C2H_RFK_LOG_FUNC_TSSI:
		case RTW89_PHY_C2H_RFK_LOG_FUNC_TXGAPK:
		case RTW89_PHY_C2H_RFK_LOG_FUNC_TXIQK:
			return 1;
		default:
			return 0;
		}
	case RTW89_PHY_C2H_RFK_REPORT:
		return func == RTW89_PHY_C2H_RFK_REPORT_FUNC_STATE;
	default:
		return 0;
	}
}

/* rtw89_fw_c2h_chk_atomic */
static int
rtwb_fw_c2h_chk_atomic(const struct rtwb_c2h_attr *attr)
{
	switch (attr->category) {
	case RTW89_C2H_CAT_MAC:
		return rtwb_mac_c2h_chk_atomic(attr->class, attr->func);
	case RTW89_C2H_CAT_OUTSRC:
		return rtwb_phy_c2h_chk_atomic(attr->class, attr->func);
	default:
		return 0;
	}
}

/* Word 2 of an ack, after the C2H header (struct rtw89_c2h_*_ack). */
#define RTWB_C2H_ACK_W2(buf)	\
	lemtoh32((const uint32_t *)((buf) + RTW89_C2H_HEADER_LEN))

/*
 * rtw89_mac_c2h_rec_ack: the firmware has received an H2C sent with
 * H2C_HDR_REC_ACK. rtw89 uses it to count scan offload commands, which
 * makes the scan events of earlier requests obsolete.
 */
static void
rtwb_mac_c2h_rec_ack(struct rtwb_softc *sc, const uint8_t *buf, uint32_t len)
{
	uint32_t w2;

	if (len < RTW89_C2H_HEADER_LEN + 4)
		return;
	sc->sc_stats.c2h_rec_ack++;
	w2 = RTWB_C2H_ACK_W2(buf);
	DPRINTF(("%s: C2H rev ack recv, cat: %u, class: %u, func: %u, "
	    "seq: %u\n", DEVNAME(sc), FIELD_GET(RTW89_C2H_REV_ACK_W2_CAT, w2),
	    FIELD_GET(RTW89_C2H_REV_ACK_W2_CLASS, w2),
	    FIELD_GET(RTW89_C2H_REV_ACK_W2_FUNC, w2),
	    FIELD_GET(RTW89_C2H_REV_ACK_W2_H2C_SEQ, w2)));

	if (FIELD_GET(RTW89_C2H_REV_ACK_W2_CAT, w2) == H2C_CAT_MAC &&
	    FIELD_GET(RTW89_C2H_REV_ACK_W2_CLASS, w2) == H2C_CL_MAC_FW_OFLD &&
	    FIELD_GET(RTW89_C2H_REV_ACK_W2_FUNC, w2) == H2C_FUNC_SCANOFLD)
		sc->sc_scan.seq++;
}

/*
 * rtw89_mac_c2h_done_ack: the firmware has executed an H2C sent with
 * H2C_HDR_DONE_ACK, which completes the wait for a firmware offload
 * command. (IPS, the other user in rtw89, is not ported.)
 */
static void
rtwb_mac_c2h_done_ack(struct rtwb_softc *sc, const uint8_t *buf,
    uint32_t len)
{
	uint32_t w2;
	uint8_t h2c_return;
	u_int cond;

	if (len < RTW89_C2H_HEADER_LEN + 4)
		return;
	sc->sc_stats.c2h_done_ack++;
	w2 = RTWB_C2H_ACK_W2(buf);
	h2c_return = FIELD_GET(RTW89_C2H_DONE_ACK_W2_H2C_RETURN, w2);
	DPRINTF(("%s: C2H done ack recv, cat: %u, class: %u, func: %u, "
	    "ret: %u, seq: %u\n", DEVNAME(sc),
	    FIELD_GET(RTW89_C2H_DONE_ACK_W2_CAT, w2),
	    FIELD_GET(RTW89_C2H_DONE_ACK_W2_CLASS, w2),
	    FIELD_GET(RTW89_C2H_DONE_ACK_W2_FUNC, w2), h2c_return,
	    FIELD_GET(RTW89_C2H_DONE_ACK_W2_H2C_SEQ, w2)));

	if (FIELD_GET(RTW89_C2H_DONE_ACK_W2_CAT, w2) != H2C_CAT_MAC ||
	    FIELD_GET(RTW89_C2H_DONE_ACK_W2_CLASS, w2) != H2C_CL_MAC_FW_OFLD)
		return;

	switch (FIELD_GET(RTW89_C2H_DONE_ACK_W2_FUNC, w2)) {
	case H2C_FUNC_ADD_SCANOFLD_CH:
		cond = RTW89_SCANOFLD_WAIT_COND_ADD_CH;
		h2c_return &= RTW89_C2H_SCAN_DONE_ACK_RETURN;
		break;
	case H2C_FUNC_SCANOFLD:
		cond = RTW89_SCANOFLD_WAIT_COND_START;
		break;
	default:
		return;
	}
	rtwb_fw_complete_cond(sc, cond, h2c_return != 0);
}

/* rtw89_mac_c2h_pkt_ofld_rsp */
static void
rtwb_mac_c2h_pkt_ofld_rsp(struct rtwb_softc *sc, const uint8_t *buf,
    uint32_t len)
{
	uint32_t w2;
	uint16_t pkt_len;
	uint8_t pkt_id, pkt_op;

	if (len < RTW89_C2H_HEADER_LEN + 4)
		return;
	w2 = RTWB_C2H_ACK_W2(buf);
	pkt_len = FIELD_GET(RTW89_C2H_PKT_OFLD_RSP_W2_PTK_LEN, w2);
	pkt_id = FIELD_GET(RTW89_C2H_PKT_OFLD_RSP_W2_PTK_ID, w2);
	pkt_op = FIELD_GET(RTW89_C2H_PKT_OFLD_RSP_W2_PTK_OP, w2);

	rtwb_fw_complete_cond(sc, RTW89_FW_OFLD_WAIT_COND_PKT_OFLD(pkt_id,
	    pkt_op), pkt_len == 0);
}

/*
 * rtw89_fw_log_dump. Formatted logs need the format dictionary, which
 * rtw89 only loads when the log is enabled through debugfs; like rtw89
 * without it, they are dropped. Plain logs are printed.
 */
static void
rtwb_fw_log_dump(struct rtwb_softc *sc, const uint8_t *buf, uint32_t len)
{
	sc->sc_stats.c2h_log++;
	if (len < RTW89_C2H_HEADER_LEN) {
		printf("%s: c2h log length is wrong!\n", DEVNAME(sc));
		return;
	}
	buf += RTW89_C2H_HEADER_LEN;
	len -= RTW89_C2H_HEADER_LEN;

	if (len >= RTW89_C2H_FW_FORMATTED_LOG_MIN_LEN &&
	    (buf[0] | (buf[1] << 8)) == RTW89_C2H_FW_LOG_SIGNATURE)
		return;
	printf("%s: C2H log: %.*s\n", DEVNAME(sc), (int)len, buf);
}

/*
 * rtw89_mac_c2h_bcn_fltr_rpt. Of the reports, only beacon loss leads to
 * action; signal reports feed mac80211's CQM, which net80211 lacks. On
 * beacon loss mac80211 probes the AP (ieee80211_beacon_loss); rtwb does
 * what OpenBSD drivers do on a firmware beacon miss: send a directed
 * probe request, after which net80211's management timer moves to SCAN
 * unless the AP answers. Then the filter is set up again, as in rtw89.
 */
static void
rtwb_mac_c2h_bcn_fltr_rpt(struct rtwb_softc *sc, const uint8_t *buf,
    uint32_t len)
{
	struct ieee80211com *ic = &sc->sc_ic;
	uint32_t w2;

	if (len < RTW89_C2H_HEADER_LEN + 4)
		return;
	w2 = lemtoh32((const uint32_t *)(buf + RTW89_C2H_HEADER_LEN));
	if (!sc->sc_sta.assoc ||
	    FIELD_GET(RTW89_C2H_MAC_BCNFLTR_RPT_W2_MACID, w2) !=
	    sc->sc_vif.mac_id ||
	    FIELD_GET(RTW89_C2H_MAC_BCNFLTR_RPT_W2_TYPE, w2) !=
	    RTW89_BCN_FLTR_BEACON_LOSS)
		return;

	if (ic->ic_state == IEEE80211_S_RUN && ic->ic_mgt_timer == 0) {
		if (ic->ic_if.if_flags & IFF_DEBUG)
			printf("%s: receiving no beacons from %s; checking if "
			    "this AP is still responding to probe requests\n",
			    DEVNAME(sc), ether_sprintf(ic->ic_bss->ni_macaddr));
		IEEE80211_SEND_MGMT(ic, ic->ic_bss,
		    IEEE80211_FC0_SUBTYPE_PROBE_REQ, 0);
	}
	rtwb_fw_h2c_set_bcn_fltr_cfg(sc, 1);
}

/* rtw89_mac_c2h_handle, for the handlers ported so far. */
static void
rtwb_mac_c2h_handle(struct rtwb_softc *sc, const uint8_t *buf, uint32_t len,
    uint8_t class, uint8_t func)
{
	switch (class) {
	case RTW89_MAC_C2H_CLASS_INFO:
		switch (func) {
		case RTW89_MAC_C2H_FUNC_REC_ACK:
			rtwb_mac_c2h_rec_ack(sc, buf, len);
			return;
		case RTW89_MAC_C2H_FUNC_DONE_ACK:
			rtwb_mac_c2h_done_ack(sc, buf, len);
			return;
		case RTW89_MAC_C2H_FUNC_C2H_LOG:
			rtwb_fw_log_dump(sc, buf, len);
			return;
		case RTW89_MAC_C2H_FUNC_BCN_CNT:
			return;		/* rtw89_mac_c2h_bcn_cnt is empty */
		}
		break;
	case RTW89_MAC_C2H_CLASS_OFLD:
		switch (func) {
		case RTW89_MAC_C2H_FUNC_PKT_OFLD_RSP:
			rtwb_mac_c2h_pkt_ofld_rsp(sc, buf, len);
			return;
		case RTW89_MAC_C2H_FUNC_SCANOFLD_RSP:
			rtwb_scan_c2h_scanofld_rsp(sc, buf, len);
			return;
		case RTW89_MAC_C2H_FUNC_MACID_PAUSE:
			return;		/* rtw89_mac_c2h_macid_pause is empty */
		case RTW89_MAC_C2H_FUNC_BCNFLTR_RPT:
			rtwb_mac_c2h_bcn_fltr_rpt(sc, buf, len);
			return;
		}
		break;
	case RTW89_MAC_C2H_CLASS_FWDBG:
	case RTW89_MAC_C2H_CLASS_ROLE:
		sc->sc_stats.c2h_other++;
		return;
	}
	sc->sc_stats.c2h_other++;
	DPRINTF(("%s: MAC c2h class %u func %u not supported\n", DEVNAME(sc),
	    class, func));
}

/*
 * rtw89_fw_c2h_cmd_handle. Of the PHY events (rtw89_phy_c2h_handle) only
 * the rate adaptation status report is handled; the TX history and the
 * calibration and DM reports are not used.
 */
static void
rtwb_fw_c2h_cmd_handle(struct rtwb_softc *sc, struct mbuf *m,
    const struct rtwb_c2h_attr *attr)
{
	const uint8_t *buf = mtod(m, const uint8_t *);

	if (!(sc->sc_flags & RTWB_F_RUNNING)) {
		sc->sc_stats.c2h_drop++;
		return;
	}

	switch (attr->category) {
	case RTW89_C2H_CAT_TEST:
		break;
	case RTW89_C2H_CAT_MAC:
		rtwb_mac_c2h_handle(sc, buf, attr->len, attr->class,
		    attr->func);
		break;
	case RTW89_C2H_CAT_OUTSRC:
		if (attr->class >= RTW89_PHY_C2H_CLASS_BTC_MIN &&
		    attr->class <= RTW89_PHY_C2H_CLASS_BTC_MAX) {
			sc->sc_stats.c2h_btc++;
			rtwb_coex_c2h_handle(sc, buf, attr->len, attr->class,
			    attr->func);
		} else if (attr->class == RTW89_PHY_C2H_CLASS_RA &&
		    attr->func == RTW89_PHY_C2H_FUNC_STS_RPT) {
			rtwb_phy_c2h_ra_rpt(sc, buf, attr->len);
		} else if (attr->class == RTW89_PHY_C2H_CLASS_DM &&
		    attr->func == RTW89_PHY_C2H_DM_FUNC_LOWRT_RTY) {
			/* rtw89_phy_c2h_lowrt_rty does nothing. */
		} else {
			sc->sc_stats.c2h_other++;
			DPRINTF(("%s: PHY c2h class %u func %u not "
			    "supported\n", DEVNAME(sc), attr->class,
			    attr->func));
		}
		break;
	}
}

/* rtw89_fw_c2h_irqsafe; consumes the mbuf. */
void
rtwb_fw_c2h_irqsafe(struct rtwb_softc *sc, struct mbuf *m)
{
	struct rtwb_c2h_attr attr;

	if (m->m_len == m->m_pkthdr.len)
		rtwb_fw_dump_msg(sc, "c2h", mtod(m, uint8_t *), m->m_len);

	if (rtwb_fw_c2h_parse_attr(m, &attr) != 0) {
		sc->sc_stats.rx_err++;
		m_freem(m);
		return;
	}
	if (!rtwb_fw_c2h_chk_atomic(&attr)) {
		if (attr.category == RTW89_C2H_CAT_MAC &&
		    attr.class == RTW89_MAC_C2H_CLASS_OFLD &&
		    attr.func == RTW89_MAC_C2H_FUNC_SCANOFLD_RSP)
			rtwb_scan_c2h_scanofld_rsp_atomic(sc, m, attr.len);
		if (mq_enqueue(&sc->sc_c2h_queue, m) == 0)
			task_add(sc->sc_taskq, &sc->sc_c2h_task);
		return;
	}
	rtwb_fw_c2h_cmd_handle(sc, m, &attr);
	m_freem(m);
}

/*
 * rtw89_fw_c2h_work. rtw89 handles these events under the wiphy lock;
 * here that is sc_ioctl_rwl, since coex reruns and scan events change the
 * same state as the ioctl paths.
 */
void
rtwb_fw_c2h_work(void *arg)
{
	struct rtwb_softc *sc = arg;
	struct rtwb_c2h_attr attr;
	struct mbuf_list ml;
	struct mbuf *m;
	int s;

	rw_enter_write(&sc->sc_ioctl_rwl);
	mq_delist(&sc->sc_c2h_queue, &ml);
	if (!(sc->sc_flags & RTWB_F_RUNNING)) {
		ml_purge(&ml);
		goto out;
	}
	s = splnet();
	while ((m = ml_dequeue(&ml)) != NULL) {
		/* rtwb_fw_c2h_irqsafe validated the header. */
		rtwb_fw_c2h_parse_attr(m, &attr);
		rtwb_fw_c2h_cmd_handle(sc, m, &attr);
		m_freem(m);
	}
	splx(s);
out:
	rw_exit(&sc->sc_ioctl_rwl);
}

/*
 * rtw89_fw_c2h_purge_obsoleted_scan_events: drop queued scan events of
 * scan requests before the current one (rtwb_scan_c2h_scanofld_rsp_atomic
 * stamped each with the request count). Called at IPL_NET.
 */
void
rtwb_fw_c2h_purge_obsoleted_scan_events(struct rtwb_softc *sc)
{
	struct rtwb_c2h_attr attr;
	struct mbuf_list ml, keep;
	struct mbuf *m;

	mq_delist(&sc->sc_c2h_queue, &ml);
	ml_init(&keep);
	while ((m = ml_dequeue(&ml)) != NULL) {
		rtwb_fw_c2h_parse_attr(m, &attr);
		if (attr.category == RTW89_C2H_CAT_MAC &&
		    attr.class == RTW89_MAC_C2H_CLASS_OFLD &&
		    attr.func == RTW89_MAC_C2H_FUNC_SCANOFLD_RSP &&
		    RTWB_C2H_SCAN_SEQ(m) != sc->sc_scan.seq) {
			DPRINTF(("%s: purge obsoleted scan event with seq=%u "
			    "(cur=%u)\n", DEVNAME(sc), RTWB_C2H_SCAN_SEQ(m),
			    sc->sc_scan.seq));
			m_freem(m);
			continue;
		}
		ml_enqueue(&keep, m);
	}
	mq_enlist(&sc->sc_c2h_queue, &keep);
}

/* rtw89_fw_h2c_macid_pause (struct rtw89_fw_macid_pause_grp) */
int
rtwb_fw_h2c_macid_pause(struct rtwb_softc *sc, uint8_t sh, uint8_t grp,
    int pause)
{
	uint32_t h2c[8] = { 0 };	/* pause_grp[4], mask_grp[4] */

	/* The 8852B firmware lacks MACID_PAUSE_SLEEP. */
	h2c[4 + grp] = htole32(BIT(sh));
	if (pause)
		h2c[grp] = htole32(BIT(sh));

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FW_OFLD,
	    H2C_FUNC_MAC_MACID_PAUSE, 1, 0, h2c, sizeof(h2c));
}

/* rtw89_fw_h2c_role_maintain, for the vif itself (no station). */
int
rtwb_fw_h2c_role_maintain(struct rtwb_softc *sc, uint8_t upd_mode)
{
	const struct rtwb_vif *vif = &sc->sc_vif;
	uint32_t w0;

	w0 = FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_MACID, vif->mac_id) |
	    FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_SELF_ROLE, vif->self_role) |
	    FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_UPD_MODE, upd_mode) |
	    FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_WIFI_ROLE, vif->wifi_role) |
	    FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_BAND, vif->mac_idx) |
	    FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_PORT, vif->port);
	w0 = htole32(w0);

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_MEDIA_RPT,
	    H2C_FUNC_MAC_FWROLE_MAINTAIN, 0, 1, &w0, sizeof(w0));
}

/*
 * rtw89_fw_h2c_join_info (AX format). A station's link has the vif's MAC
 * ID; the WMM index is 0 with one vif, and the HE fields other than the
 * trigger flag are 0, as in rtw89.
 */
int
rtwb_fw_h2c_join_info(struct rtwb_softc *sc, int dis_conn)
{
	const struct rtwb_vif *vif = &sc->sc_vif;
	uint32_t w0;

	w0 = FIELD_PREP(RTW89_H2C_JOININFO_W0_MACID, vif->mac_id) |
	    FIELD_PREP(RTW89_H2C_JOININFO_W0_OP, dis_conn ? 1 : 0) |
	    FIELD_PREP(RTW89_H2C_JOININFO_W0_BAND, vif->mac_idx) |
	    FIELD_PREP(RTW89_H2C_JOININFO_W0_TGR, vif->trigger) |
	    FIELD_PREP(RTW89_H2C_JOININFO_W0_PORT_ID, vif->port) |
	    FIELD_PREP(RTW89_H2C_JOININFO_W0_NET_TYPE, vif->net_type) |
	    FIELD_PREP(RTW89_H2C_JOININFO_W0_WIFI_ROLE, vif->wifi_role) |
	    FIELD_PREP(RTW89_H2C_JOININFO_W0_SELF_ROLE, vif->self_role);
	w0 = htole32(w0);

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_MEDIA_RPT,
	    H2C_FUNC_MAC_JOININFO, 0, 1, &w0, sizeof(w0));
}

/* rtw89_cam_addr_hash */
static uint8_t
rtwb_cam_addr_hash(uint8_t start, const uint8_t *addr)
{
	uint8_t hash = 0;
	int i;

	for (i = start; i < ETHER_ADDR_LEN; i++)
		hash ^= addr[i];
	return hash;
}

/*
 * rtw89_fw_h2c_cam (struct rtw89_h2c_addr_cam_v0, as on all AX chips) with
 * rtw89_cam_fill_addr_cam_info and rtw89_cam_fill_bssid_cam_info. The
 * transmitter address is the BSSID, which is also the address of the AP
 * once it is a station (link_sta->addr), and the MAC ID is the vif's in
 * both cases. The security entries are the keys rtwb_cam.c attached; the
 * address mask, beacon hit rules and wake-on-LAN are 0.
 */
int
rtwb_fw_h2c_cam(struct rtwb_softc *sc)
{
	const struct rtwb_vif *vif = &sc->sc_vif;
	const struct rtwb_addr_cam_entry *addr_cam = &vif->addr_cam;
	const struct rtwb_bssid_cam_entry *bssid_cam = &vif->bssid_cam;
	const uint8_t *sma = vif->mac_addr, *tma = vif->bssid;
	uint32_t h2c[15] = { 0 };
	int i;

	h2c[1] = FIELD_PREP(ADDR_CAM_W1_IDX, addr_cam->addr_cam_idx) |
	    FIELD_PREP(ADDR_CAM_W1_OFFSET, addr_cam->offset) |
	    FIELD_PREP(ADDR_CAM_W1_LEN, addr_cam->len);
	h2c[2] = FIELD_PREP(ADDR_CAM_W2_VALID, addr_cam->valid ? 1 : 0) |
	    FIELD_PREP(ADDR_CAM_W2_NET_TYPE, vif->net_type) |
	    FIELD_PREP(ADDR_CAM_W2_BB_SEL, vif->phy_idx) |
	    FIELD_PREP(ADDR_CAM_W2_MASK_SEL, RTW89_NO_MSK) |
	    FIELD_PREP(ADDR_CAM_W2_SMA_HASH, rtwb_cam_addr_hash(0, sma)) |
	    FIELD_PREP(ADDR_CAM_W2_TMA_HASH, rtwb_cam_addr_hash(0, tma));
	h2c[3] = FIELD_PREP(ADDR_CAM_W3_BSSID_CAM_IDX,
	    addr_cam->bssid_cam_idx);
	h2c[4] = FIELD_PREP(ADDR_CAM_W4_SMA0, sma[0]) |
	    FIELD_PREP(ADDR_CAM_W4_SMA1, sma[1]) |
	    FIELD_PREP(ADDR_CAM_W4_SMA2, sma[2]) |
	    FIELD_PREP(ADDR_CAM_W4_SMA3, sma[3]);
	h2c[5] = FIELD_PREP(ADDR_CAM_W5_SMA4, sma[4]) |
	    FIELD_PREP(ADDR_CAM_W5_SMA5, sma[5]) |
	    FIELD_PREP(ADDR_CAM_W5_TMA0, tma[0]) |
	    FIELD_PREP(ADDR_CAM_W5_TMA1, tma[1]);
	h2c[6] = FIELD_PREP(ADDR_CAM_W6_TMA2, tma[2]) |
	    FIELD_PREP(ADDR_CAM_W6_TMA3, tma[3]) |
	    FIELD_PREP(ADDR_CAM_W6_TMA4, tma[4]) |
	    FIELD_PREP(ADDR_CAM_W6_TMA5, tma[5]);
	h2c[8] = FIELD_PREP(ADDR_CAM_W8_PORT_INT, vif->port) |
	    FIELD_PREP(ADDR_CAM_W8_TSF_SYNC, vif->port) |
	    FIELD_PREP(ADDR_CAM_W8_TF_TRS, vif->trigger) |
	    FIELD_PREP(ADDR_CAM_W8_MACID, vif->mac_id);
	if (vif->net_type == RTW89_NET_TYPE_INFRA)
		h2c[9] = FIELD_PREP(ADDR_CAM_W9_AID12, vif->aid & 0xfff);
	h2c[9] |= FIELD_PREP(ADDR_CAM_W9_SEC_ENT_MODE, addr_cam->sec_ent_mode) |
	    FIELD_PREP(ADDR_CAM_W9_SEC_ENT0_KEYID, addr_cam->sec_ent_keyid[0]) |
	    FIELD_PREP(ADDR_CAM_W9_SEC_ENT1_KEYID, addr_cam->sec_ent_keyid[1]) |
	    FIELD_PREP(ADDR_CAM_W9_SEC_ENT2_KEYID, addr_cam->sec_ent_keyid[2]) |
	    FIELD_PREP(ADDR_CAM_W9_SEC_ENT3_KEYID, addr_cam->sec_ent_keyid[3]) |
	    FIELD_PREP(ADDR_CAM_W9_SEC_ENT4_KEYID, addr_cam->sec_ent_keyid[4]) |
	    FIELD_PREP(ADDR_CAM_W9_SEC_ENT5_KEYID, addr_cam->sec_ent_keyid[5]) |
	    FIELD_PREP(ADDR_CAM_W9_SEC_ENT6_KEYID, addr_cam->sec_ent_keyid[6]);
	h2c[10] = FIELD_PREP(ADDR_CAM_W10_SEC_ENT_VALID, addr_cam->sec_cam_map) |
	    FIELD_PREP(ADDR_CAM_W10_SEC_ENT0, addr_cam->sec_ent[0]) |
	    FIELD_PREP(ADDR_CAM_W10_SEC_ENT1, addr_cam->sec_ent[1]) |
	    FIELD_PREP(ADDR_CAM_W10_SEC_ENT2, addr_cam->sec_ent[2]);
	h2c[11] = FIELD_PREP(ADDR_CAM_W11_SEC_ENT3, addr_cam->sec_ent[3]) |
	    FIELD_PREP(ADDR_CAM_W11_SEC_ENT4, addr_cam->sec_ent[4]) |
	    FIELD_PREP(ADDR_CAM_W11_SEC_ENT5, addr_cam->sec_ent[5]) |
	    FIELD_PREP(ADDR_CAM_W11_SEC_ENT6, addr_cam->sec_ent[6]);

	/* rtw89_cam_fill_bssid_cam_info: not a nontransmitted BSSID */
	h2c[12] = FIELD_PREP(ADDR_CAM_W12_BSSID_IDX, bssid_cam->bssid_cam_idx) |
	    FIELD_PREP(ADDR_CAM_W12_BSSID_OFFSET, bssid_cam->offset) |
	    FIELD_PREP(ADDR_CAM_W12_BSSID_LEN, bssid_cam->len);
	h2c[13] = FIELD_PREP(ADDR_CAM_W13_BSSID_VALID, bssid_cam->valid ? 1 : 0) |
	    FIELD_PREP(ADDR_CAM_W13_BSSID_MASK, RTW89_BSSID_MATCH_ALL) |
	    FIELD_PREP(ADDR_CAM_W13_BSSID_BB_SEL, bssid_cam->phy_idx) |
	    FIELD_PREP(ADDR_CAM_W13_BSSID_BSS_COLOR, vif->bss_color) |
	    FIELD_PREP(ADDR_CAM_W13_BSSID_BSSID0, bssid_cam->bssid[0]) |
	    FIELD_PREP(ADDR_CAM_W13_BSSID_BSSID1, bssid_cam->bssid[1]);
	h2c[14] = FIELD_PREP(ADDR_CAM_W14_BSSID_BSSID2, bssid_cam->bssid[2]) |
	    FIELD_PREP(ADDR_CAM_W14_BSSID_BSSID3, bssid_cam->bssid[3]) |
	    FIELD_PREP(ADDR_CAM_W14_BSSID_BSSID4, bssid_cam->bssid[4]) |
	    FIELD_PREP(ADDR_CAM_W14_BSSID_BSSID5, bssid_cam->bssid[5]);

	for (i = 0; i < nitems(h2c); i++)
		h2c[i] = htole32(h2c[i]);

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_ADDR_CAM_UPDATE,
	    H2C_FUNC_MAC_ADDR_CAM_UPD, 0, 1, h2c, sizeof(h2c));
}

/*
 * rtw89_cam_send_sec_key_cmd with rtw89_cam_get_sec_key_cmd: write a key
 * to its security CAM entry. 128-bit keys only, so no extended key and
 * one command; SPP A-MSDUs are off (spp_mode 0).
 */
int
rtwb_fw_h2c_sec_key(struct rtwb_softc *sc, const struct rtwb_key *key)
{
	uint32_t h2c[H2C_SEC_CAM_LEN / 4] = { 0 };
	int error, i;

	h2c[0] = FIELD_PREP(GENMASK(7, 0), key->sec_cam_idx) |
	    FIELD_PREP(GENMASK(15, 8), 0) |		/* offset */
	    FIELD_PREP(GENMASK(23, 16), RTWB_SEC_CAM_LEN);
	h2c[1] = FIELD_PREP(GENMASK(3, 0), key->type);	/* ext_key, spp 0 */
	for (i = 0; i < 4; i++)
		h2c[2 + i] = key->key[4 * i] | key->key[4 * i + 1] << 8 |
		    key->key[4 * i + 2] << 16 |
		    (uint32_t)key->key[4 * i + 3] << 24;
	for (i = 0; i < nitems(h2c); i++)
		h2c[i] = htole32(h2c[i]);

	error = rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_SEC_CAM,
	    H2C_FUNC_MAC_SEC_UPD, 1, 0, h2c, sizeof(h2c));
	explicit_bzero(h2c, sizeof(h2c));
	return error;
}

/*
 * CMAC control table fields (SET_CMC_TBL_*): word w holds the value and
 * word w + 8 the mask of the fields the firmware should update.
 */
#define H2C_CMC_TBL_LEN		68
#define CMC_TBL_SET(tbl, w, mask, val)	do {			\
	(tbl)[(w)] |= FIELD_PREP((mask), (val));		\
	(tbl)[(w) + 8] |= (mask);				\
} while (0)

/*
 * rtw89_fw_h2c_default_cmac_tbl, for the vif itself (H2C_FUNC_MAC_
 * CCTLINFO_UD), with __rtw89_fw_h2c_set_tx_path. PCIe has no TX reports
 * on the management queue (hci.tx_rpt_enabled).
 */
int
rtwb_fw_h2c_default_cmac_tbl(struct rtwb_softc *sc)
{
	uint32_t tbl[H2C_CMC_TBL_LEN / 4] = { 0 };
	uint8_t ntx_path, map_b;
	int i;

	ntx_path = sc->sc_antenna_tx ? sc->sc_antenna_tx : RF_AB;
	map_b = ntx_path == RF_AB ? 1 : 0;

	tbl[0] = FIELD_PREP(GENMASK(6, 0), sc->sc_vif.mac_id) | BIT(7);
	CMC_TBL_SET(tbl, 5, GENMASK(11, 9), 0);		/* TXPWR_MODE */
	CMC_TBL_SET(tbl, 6, GENMASK(19, 16), ntx_path);	/* NTX_PATH_EN */
	CMC_TBL_SET(tbl, 6, GENMASK(21, 20), 0);	/* PATH_MAP_A */
	CMC_TBL_SET(tbl, 6, GENMASK(23, 22), map_b);	/* PATH_MAP_B */
	CMC_TBL_SET(tbl, 6, GENMASK(25, 24), 0);	/* PATH_MAP_C */
	CMC_TBL_SET(tbl, 6, GENMASK(27, 26), 0);	/* PATH_MAP_D */
	CMC_TBL_SET(tbl, 6, BIT(28), 0);		/* ANTSEL_A */
	CMC_TBL_SET(tbl, 6, BIT(29), 0);		/* ANTSEL_B */
	CMC_TBL_SET(tbl, 6, BIT(30), 0);		/* ANTSEL_C */
	CMC_TBL_SET(tbl, 6, BIT(31), 0);		/* ANTSEL_D */
	CMC_TBL_SET(tbl, 1, BIT(21), 0);		/* MGQ_RPT_EN */
	CMC_TBL_SET(tbl, 7, GENMASK(19, 18), 0);	/* DOPPLER_CTRL */
	CMC_TBL_SET(tbl, 7, GENMASK(27, 24), 0);	/* TXPWR_TOLERENCE */

	for (i = 0; i < nitems(tbl); i++)
		tbl[i] = htole32(tbl[i]);

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FR_EXCHG,
	    H2C_FUNC_MAC_CCTLINFO_UD, 0, 1, tbl, sizeof(tbl));
}

/*
 * rtw89_fw_h2c_rf_ntfy_mcc (struct rtw89_fw_h2c_rf_get_mccch; the v0
 * format is for the 8852C only).
 */
int
rtwb_fw_h2c_rf_ntfy_mcc(struct rtwb_softc *sc)
{
	const struct rtwb_rfk_mcc_info *mcc = &sc->sc_rfk.mcc;
	uint32_t h2c[5];

	h2c[0] = htole32(mcc->ch[0]);		/* ch_0_0 */
	h2c[1] = htole32(mcc->ch[0]);		/* ch_0_1 */
	h2c[2] = htole32(mcc->ch[1]);		/* ch_1_0 */
	h2c[3] = htole32(mcc->ch[1]);		/* ch_1_1 */
	h2c[4] = htole32(mcc->ch[mcc->table_idx]);

	return rtwb_fw_h2c_send(sc, H2C_CAT_OUTSRC, H2C_CL_OUTSRC_RF_FW_NOTIFY,
	    H2C_FUNC_OUTSRC_RF_GET_MCCCH, 0, 0, h2c, sizeof(h2c));
}

/* enum rtw89_pe_duration */
#define RTWB_PE_DURATION_0	0
#define RTWB_PE_DURATION_8	1
#define RTWB_PE_DURATION_16	2

/*
 * __get_sta_he_pkt_padding: the packet extension the AP needs after our
 * HE PPDUs, per bandwidth (RTW89_CHANNEL_WIDTH_20 to _160): its nominal
 * packet padding, or what its PPE thresholds ask for at the spatial
 * streams we transmit.
 */
static void
rtwb_fw_get_sta_he_pkt_padding(struct rtwb_softc *sc, uint8_t pads[4])
{
	const struct rtwb_sta *sta = &sc->sc_sta;
	const uint8_t *ppe_thres = sta->he_ppe_thres;
	uint8_t nss = MIN(sta->rx_nss, sc->sc_tx_nss) - 1;
	uint8_t ru_bitmap, ppe16, ppe8, pad, idx, sh;
	uint16_t ppe;
	u_int n;
	int i;

	if (!(sta->he_phy_cap[6] & RTWB_HE_PHY6_PPE_THRESHOLD_PRESENT)) {
		pad = (sta->he_phy_cap[9] &
		    RTWB_HE_PHY9_NOMINAL_PKT_PADDING_MASK) >>
		    RTWB_HE_PHY9_NOMINAL_PKT_PADDING_SHIFT;
		for (i = 0; i < 4; i++)
			pads[i] = pad;
		return;
	}

	ru_bitmap = (ppe_thres[0] & RTWB_HE_PPE_THRES_RU_INDEX_MASK) >>
	    RTWB_HE_PPE_THRES_RU_INDEX_SHIFT;
	n = 7 + rtwb_hweight8(ru_bitmap) * RTWB_HE_PPE_THRES_INFO_PPET_SIZE *
	    2 * nss;

	for (i = 0; i < 4; i++) {
		if (!(ru_bitmap & (1 << i))) {
			pads[i] = 1;
			continue;
		}

		idx = n >> 3;
		sh = n & 7;
		n += RTWB_HE_PPE_THRES_INFO_PPET_SIZE * 2;

		/* Past the field the bytes are 0, as in mac80211's copy. */
		ppe = ppe_thres[idx] | (idx + 1 < RTWB_HE_PPE_THRES_MAX_LEN ?
		    ppe_thres[idx + 1] << 8 : 0);
		ppe16 = (ppe >> sh) & RTWB_HE_PPE_THRES_NSS_MASK;
		sh += RTWB_HE_PPE_THRES_INFO_PPET_SIZE;
		ppe8 = (ppe >> sh) & RTWB_HE_PPE_THRES_NSS_MASK;

		if (ppe16 != 7 && ppe8 == 7)
			pads[i] = RTWB_PE_DURATION_16;
		else if (ppe8 != 7)
			pads[i] = RTWB_PE_DURATION_8;
		else
			pads[i] = RTWB_PE_DURATION_0;
	}
}

/*
 * rtw89_fw_h2c_assoc_cmac_tbl (H2C_FUNC_MAC_CCTLINFO_UD) for the AP of a
 * station, at association and at disconnection. Without P2P the lowest
 * RTS retry rate is the band's lowest rate.
 */
int
rtwb_fw_h2c_assoc_cmac_tbl(struct rtwb_softc *sc)
{
	uint32_t tbl[H2C_CMC_TBL_LEN / 4] = { 0 };
	uint8_t pads[4] = { 0 };
	uint16_t lowest_rate;
	int i;

	if (sc->sc_sta.he)
		rtwb_fw_get_sta_he_pkt_padding(sc, pads);

	if (sc->sc_chan.band_type == RTW89_BAND_2G)
		lowest_rate = RTW89_HW_RATE_CCK1;
	else
		lowest_rate = RTW89_HW_RATE_OFDM6;

	tbl[0] = FIELD_PREP(GENMASK(6, 0), sc->sc_sta.mac_id) | BIT(7);
	CMC_TBL_SET(tbl, 1, BIT(25), 1);		/* DISRTSFB */
	CMC_TBL_SET(tbl, 1, BIT(26), 1);		/* DISDATAFB */
	CMC_TBL_SET(tbl, 2, GENMASK(31, 28), lowest_rate); /* RTS_RTY_LOWEST_RATE */
	CMC_TBL_SET(tbl, 2, BIT(11), 0);		/* RTS_TXCNT_LMT_SEL */
	CMC_TBL_SET(tbl, 3, BIT(6), 0);			/* DATA_TXCNT_LMT_SEL */
	CMC_TBL_SET(tbl, 7, BIT(17), 1);		/* ULDL: station */
	CMC_TBL_SET(tbl, 5, GENMASK(2, 0), sc->sc_vif.port); /* MULTI_PORT_ID */
	CMC_TBL_SET(tbl, 7, GENMASK(21, 20),		/* NOMINAL_PKT_PADDING */
	    pads[RTW89_CHANNEL_WIDTH_20]);
	CMC_TBL_SET(tbl, 7, GENMASK(23, 22),		/* NOMINAL_PKT_PADDING40 */
	    pads[RTW89_CHANNEL_WIDTH_40]);
	CMC_TBL_SET(tbl, 7, GENMASK(31, 30),		/* NOMINAL_PKT_PADDING80 */
	    pads[RTW89_CHANNEL_WIDTH_80]);
	CMC_TBL_SET(tbl, 8, GENMASK(29, 28),		/* NOMINAL_PKT_PADDING160 */
	    pads[RTW89_CHANNEL_WIDTH_160]);
	CMC_TBL_SET(tbl, 6, BIT(13), sc->sc_sta.he);	/* BSR_QUEUE_SIZE_FORMAT */

	for (i = 0; i < nitems(tbl); i++)
		tbl[i] = htole32(tbl[i]);

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FR_EXCHG,
	    H2C_FUNC_MAC_CCTLINFO_UD, 0, 1, tbl, sizeof(tbl));
}

/* rtw89_fw_h2c_ra (struct rtw89_h2c_ra, the AX format) */
int
rtwb_fw_h2c_ra(struct rtwb_softc *sc, const struct rtwb_ra_info *ra, int csi)
{
	uint32_t h2c[4];

	h2c[0] = FIELD_PREP(RTW89_H2C_RA_W0_MODE, ra->mode_ctrl) |
	    FIELD_PREP(RTW89_H2C_RA_W0_BW_CAP, ra->bw_cap) |
	    FIELD_PREP(RTW89_H2C_RA_W0_MACID, ra->macid) |
	    FIELD_PREP(RTW89_H2C_RA_W0_DCM, ra->dcm_cap) |
	    FIELD_PREP(RTW89_H2C_RA_W0_ER, ra->er_cap) |
	    FIELD_PREP(RTW89_H2C_RA_W0_INIT_RATE_LV, ra->init_rate_lv) |
	    FIELD_PREP(RTW89_H2C_RA_W0_UPD_ALL, ra->upd_all) |
	    FIELD_PREP(RTW89_H2C_RA_W0_SGI, ra->en_sgi) |
	    FIELD_PREP(RTW89_H2C_RA_W0_LDPC, ra->ldpc_cap) |
	    FIELD_PREP(RTW89_H2C_RA_W0_STBC, ra->stbc_cap) |
	    FIELD_PREP(RTW89_H2C_RA_W0_SS_NUM, ra->ss_num) |
	    FIELD_PREP(RTW89_H2C_RA_W0_GILTF, ra->giltf) |
	    FIELD_PREP(RTW89_H2C_RA_W0_UPD_BW_NSS_MASK, ra->upd_bw_nss_mask) |
	    FIELD_PREP(RTW89_H2C_RA_W0_UPD_MASK, ra->upd_mask);
	h2c[1] = FIELD_PREP(RTW89_H2C_RA_W1_RAMASK_LO32,
	    (uint32_t)ra->ra_mask);
	h2c[2] = FIELD_PREP(RTW89_H2C_RA_W2_RAMASK_HI32,
	    (uint32_t)(ra->ra_mask >> 32));
	h2c[3] = FIELD_PREP(RTW89_H2C_RA_W3_FIX_GILTF_EN, ra->fix_giltf_en) |
	    FIELD_PREP(RTW89_H2C_RA_W3_FIX_GILTF, ra->fix_giltf);

	if (csi) {
		h2c[2] |= FIELD_PREP(RTW89_H2C_RA_W2_BFEE_CSI_CTL, 1);
		h2c[3] |= FIELD_PREP(RTW89_H2C_RA_W3_BAND_NUM, ra->band_num) |
		    FIELD_PREP(RTW89_H2C_RA_W3_CR_TBL_SEL, ra->cr_tbl_sel) |
		    FIELD_PREP(RTW89_H2C_RA_W3_FIXED_CSI_RATE_EN,
		    ra->fixed_csi_rate_en) |
		    FIELD_PREP(RTW89_H2C_RA_W3_RA_CSI_RATE_EN,
		    ra->ra_csi_rate_en) |
		    FIELD_PREP(RTW89_H2C_RA_W3_FIXED_CSI_MCS_SS_IDX,
		    ra->csi_mcs_ss_idx) |
		    FIELD_PREP(RTW89_H2C_RA_W3_FIXED_CSI_MODE, ra->csi_mode) |
		    FIELD_PREP(RTW89_H2C_RA_W3_FIXED_CSI_GI_LTF,
		    ra->csi_gi_ltf) |
		    FIELD_PREP(RTW89_H2C_RA_W3_FIXED_CSI_BW, ra->csi_bw);
	}

	h2c[0] = htole32(h2c[0]);
	h2c[1] = htole32(h2c[1]);
	h2c[2] = htole32(h2c[2]);
	h2c[3] = htole32(h2c[3]);

	return rtwb_fw_h2c_send(sc, H2C_CAT_OUTSRC, H2C_CL_OUTSRC_RA,
	    H2C_FUNC_OUTSRC_RA_MACIDCFG, 0, 0, h2c, sizeof(h2c));
}

/*
 * rtw89_fw_h2c_lps_parm: enter (LEGACY) or leave (ACTIVE) leisure power
 * save; leaving asks for a done ack.
 */
int
rtwb_fw_h2c_lps_parm(struct rtwb_softc *sc, uint8_t macid, uint8_t psmode,
    uint8_t lastrpwm)
{
	uint32_t h2c[H2C_LPS_PARM_LEN / 4];

	h2c[0] = htole32(FIELD_PREP(RTW89_H2C_LPS_PARM_W0_MACID, macid) |
	    FIELD_PREP(RTW89_H2C_LPS_PARM_W0_PSMODE, psmode) |
	    FIELD_PREP(RTW89_H2C_LPS_PARM_W0_RLBM, 1) |
	    FIELD_PREP(RTW89_H2C_LPS_PARM_W0_SMARTPS, 1) |
	    FIELD_PREP(RTW89_H2C_LPS_PARM_W0_AWAKEINTERVAL, 1));
	h2c[1] = htole32(FIELD_PREP(RTW89_H2C_LPS_PARM_W1_LASTRPWM, lastrpwm));

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_PS,
	    H2C_FUNC_MAC_LPS_PARM, 0, psmode == RTW89_MAC_AX_PS_MODE_ACTIVE,
	    h2c, sizeof(h2c));
}

/* rtw89_fw_h2c_tp_offload: the link's throughput, every track period. */
int
rtwb_fw_h2c_tp_offload(struct rtwb_softc *sc)
{
	struct rtwb_traffic_stats *stats = &sc->sc_tfc;
	uint32_t h2c;

	if (sc->sc_vif.net_type != RTW89_NET_TYPE_INFRA)
		return EINVAL;

	h2c = htole32(FIELD_PREP(RTW89_H2C_OFLD_W0_MAC_ID, sc->sc_vif.mac_id) |
	    FIELD_PREP(RTW89_H2C_OFLD_W0_TX_TP, stats->tx_throughput) |
	    FIELD_PREP(RTW89_H2C_OFLD_W0_RX_TP, stats->rx_throughput));

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FW_OFLD,
	    H2C_FUNC_OFLD_TP, 0, 1, &h2c, sizeof(h2c));
}

/*
 * rtw89_fw_h2c_set_bcn_fltr_cfg: have the firmware watch our AP's
 * beacons (connect) or stop (!connect). It reports beacon loss after
 * RTW89_BCN_LOSS_CNT missed beacons (firmware 0.29.29.15 and later has
 * RTW89_FW_FEATURE_BEACON_LOSS_COUNT_V1, a 7-bit count), and the signal
 * against mac80211's default CQM threshold. The firmware rejects RSSI
 * and throughput offloads while this is off.
 */
int
rtwb_fw_h2c_set_bcn_fltr_cfg(struct rtwb_softc *sc, int connect)
{
	uint32_t h2c;
	uint8_t cnt = RTW89_BCN_LOSS_CNT;

	if (sc->sc_vif.net_type != RTW89_NET_TYPE_INFRA)
		return EINVAL;

	connect = !!connect;
	h2c = htole32(FIELD_PREP(RTW89_H2C_BCNFLTR_W0_MON_RSSI, connect) |
	    FIELD_PREP(RTW89_H2C_BCNFLTR_W0_MON_BCN, connect) |
	    FIELD_PREP(RTW89_H2C_BCNFLTR_W0_MON_EN, connect) |
	    FIELD_PREP(RTW89_H2C_BCNFLTR_W0_MODE,
	    RTW89_BCN_FLTR_OFFLOAD_MODE_DEFAULT) |
	    FIELD_PREP(RTW89_H2C_BCNFLTR_W0_BCN_LOSS_CNT_H3, cnt >> 4) |
	    FIELD_PREP(RTW89_H2C_BCNFLTR_W0_BCN_LOSS_CNT_L4, cnt & 0xf) |
	    FIELD_PREP(RTW89_H2C_BCNFLTR_W0_RSSI_HYST, RTW89_DEFAULT_CQM_HYST) |
	    FIELD_PREP(RTW89_H2C_BCNFLTR_W0_RSSI_THRESHOLD,
	    RTW89_DEFAULT_CQM_THOLD + MAX_RSSI) |
	    FIELD_PREP(RTW89_H2C_BCNFLTR_W0_MAC_ID, sc->sc_vif.mac_id));

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FW_OFLD,
	    H2C_FUNC_CFG_BCNFLTR, 0, 1, &h2c, sizeof(h2c));
}

/*
 * rtw89_fw_h2c_rssi_offload: the signal of a beacon from our AP, sent
 * from the RX path for each one (firmware 0.29.29.7 and later has
 * RTW89_FW_FEATURE_BEACON_FILTER). rssi_avg is the PHY status' value,
 * in RSSI_FACTOR units.
 */
int
rtwb_fw_h2c_rssi_offload(struct rtwb_softc *sc, uint8_t mac_id,
    uint8_t rssi_avg)
{
	uint32_t h2c[2];

	h2c[0] = htole32(FIELD_PREP(RTW89_H2C_OFLD_RSSI_W0_MACID, mac_id) |
	    FIELD_PREP(RTW89_H2C_OFLD_RSSI_W0_NUM, 1));
	h2c[1] = htole32(FIELD_PREP(RTW89_H2C_OFLD_RSSI_W1_VAL,
	    (uint8_t)(rssi_avg >> RSSI_FACTOR)));

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FW_OFLD,
	    H2C_FUNC_OFLD_RSSI, 0, 1, h2c, sizeof(h2c));
}

/* rtw89_fw_h2c_set_edca: one access category's parameters (USR_EDCA). */
int
rtwb_fw_h2c_set_edca(struct rtwb_softc *sc, uint8_t ac, uint32_t val)
{
	uint32_t h2c[3] = { 0 };	/* H2C_EDCA_LEN */

	h2c[0] = htole32(FIELD_PREP(GENMASK(1, 0), 0) |	/* SEL */
	    FIELD_PREP(BIT(3), sc->sc_vif.mac_idx) |		/* BAND */
	    FIELD_PREP(BIT(4), 0) |				/* WMM */
	    FIELD_PREP(GENMASK(6, 5), ac));			/* AC */
	h2c[1] = htole32(val);					/* PARAM */

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FW_OFLD,
	    H2C_FUNC_USR_EDCA, 0, 1, h2c, sizeof(h2c));
}

/*
 * rtw89_fw_h2c_ba_cam (RTW89_BACAM_V0) with
 * rtw89_core_acquire_sta_ba_entry and rtw89_core_release_sta_ba_entry.
 * Without a static entry the hardware still creates a dynamic one, so
 * running out of entries is not an error.
 */
int
rtwb_fw_h2c_ba_cam(struct rtwb_softc *sc, int valid, uint8_t tid,
    uint16_t ssn, uint16_t buf_size)
{
	struct rtwb_sta *sta = &sc->sc_sta;
	struct rtwb_ba_cam_entry *entry;
	uint32_t h2c[2] = { 0 };	/* struct rtw89_h2c_ba_cam */
	int idx;

	if (valid) {
		for (idx = 0; idx < RTWB_BACAM_NUM; idx++)
			if (!sta->ba_cam[idx].used)
				break;
		/*
		 * Allocate a static BA CAM to tid=0/5, so replace the
		 * existing one if BA CAM is full. Hardware will process
		 * the original tid automatically.
		 */
		if (idx == RTWB_BACAM_NUM) {
			if (tid != 0 && tid != 5)
				return 0;
			for (idx = 0; idx < RTWB_BACAM_NUM; idx++)
				if (sta->ba_cam[idx].tid != 0 &&
				    sta->ba_cam[idx].tid != 5)
					break;
			if (idx == RTWB_BACAM_NUM)
				return 0;
		}
		sta->ba_cam[idx].used = 1;
		sta->ba_cam[idx].tid = tid;
	} else {
		for (idx = 0; idx < RTWB_BACAM_NUM; idx++)
			if (sta->ba_cam[idx].used && sta->ba_cam[idx].tid == tid)
				break;
		if (idx == RTWB_BACAM_NUM)
			return 0;
		sta->ba_cam[idx].used = 0;
	}
	entry = &sta->ba_cam[idx];

	h2c[0] = FIELD_PREP(RTW89_H2C_BA_CAM_W0_MACID, sta->mac_id) |
	    FIELD_PREP(RTW89_H2C_BA_CAM_W0_ENTRY_IDX, idx);
	if (valid) {
		h2c[0] |= FIELD_PREP(RTW89_H2C_BA_CAM_W0_VALID, 1) |
		    FIELD_PREP(RTW89_H2C_BA_CAM_W0_TID, entry->tid) |
		    FIELD_PREP(RTW89_H2C_BA_CAM_W0_BMAP_SIZE,
		    buf_size > 64 ? 4 : 0) |
		    /* If init req is set, hw will set the ssn */
		    FIELD_PREP(RTW89_H2C_BA_CAM_W0_INIT_REQ, 1) |
		    FIELD_PREP(RTW89_H2C_BA_CAM_W0_SSN, ssn);
	}
	h2c[0] = htole32(h2c[0]);

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_BA_CAM,
	    H2C_FUNC_MAC_BA_CAM, 0, 1, h2c, sizeof(h2c));
}

/*
 * rtw89_fw_h2c_general_pkt with rtw89_fw_h2c_add_general_pkt: hand the
 * firmware the PS-Poll, null and QoS null frames mac80211 would build
 * (ieee80211_pspoll_get, ieee80211_nullfunc_get), for its own use.
 */
int
rtwb_fw_h2c_general_pkt(struct rtwb_softc *sc, struct ieee80211_node *ni)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct rtwb_sta *sta = &sc->sc_sta;
	uint8_t ids[3] = { 0xff, 0xff, 0xff };	/* H2C_GENERAL_PKT_ID_UND */
	uint8_t pkt[sizeof(struct ieee80211_qosframe)];
	struct ieee80211_frame *wh = (struct ieee80211_frame *)pkt;
	uint32_t h2c[2];
	size_t len;
	int i;

	for (i = 0; i < nitems(ids); i++) {
		memset(pkt, 0, sizeof(pkt));
		switch (i) {
		case 0:		/* ieee80211_pspoll_get */
			wh->i_fc[0] = IEEE80211_FC0_VERSION_0 |
			    IEEE80211_FC0_TYPE_CTL |
			    IEEE80211_FC0_SUBTYPE_PS_POLL;
			/* AID with the two MSBs set to 1 */
			htolem16((uint16_t *)wh->i_dur, sc->sc_vif.aid | 0xc000);
			IEEE80211_ADDR_COPY(wh->i_addr1, ni->ni_bssid);
			IEEE80211_ADDR_COPY(wh->i_addr2, ic->ic_myaddr);
			len = sizeof(struct ieee80211_frame_pspoll);
			break;
		case 1:		/* ieee80211_nullfunc_get, !qos */
		case 2:		/* ieee80211_nullfunc_get, qos */
			wh->i_fc[0] = IEEE80211_FC0_VERSION_0 |
			    IEEE80211_FC0_TYPE_DATA | (i == 1 ?
			    IEEE80211_FC0_SUBTYPE_NODATA :
			    (IEEE80211_FC0_SUBTYPE_QOS |
			    IEEE80211_FC0_SUBTYPE_NODATA));
			wh->i_fc[1] = IEEE80211_FC1_DIR_TODS;
			IEEE80211_ADDR_COPY(wh->i_addr1, ni->ni_bssid);
			IEEE80211_ADDR_COPY(wh->i_addr2, ic->ic_myaddr);
			IEEE80211_ADDR_COPY(wh->i_addr3, ni->ni_bssid);
			len = sizeof(struct ieee80211_frame);
			if (i == 2) {
				/* TID 7 (IEEE80211_AC_VO) */
				((struct ieee80211_qosframe *)wh)->i_qos[0] = 7;
				len = sizeof(struct ieee80211_qosframe);
			}
			break;
		}
		if (rtwb_fw_h2c_add_pkt_offload(sc, &ids[i], pkt, len) == 0)
			sta->general_pkt[sta->general_pkt_num++] = ids[i];
		else
			ids[i] = 0xff;
	}

	h2c[0] = htole32(FIELD_PREP(GENMASK(7, 0), sta->mac_id) |	/* MACID */
	    FIELD_PREP(GENMASK(15, 8), 0xff) |		/* PROBRSP_ID */
	    FIELD_PREP(GENMASK(23, 16), ids[0]) |	/* PSPOLL_ID */
	    FIELD_PREP(GENMASK(31, 24), ids[1]));	/* NULL_ID */
	h2c[1] = htole32(FIELD_PREP(GENMASK(7, 0), ids[2]) | /* QOS_NULL_ID */
	    FIELD_PREP(GENMASK(15, 8), 0xff));		/* CTS2SELF_ID */

	return rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_FW_INFO,
	    H2C_FUNC_MAC_GENERAL_PKT, 0, 1, h2c, 6);	/* H2C_GENERAL_PKT_LEN */
}

/* rtw89_fw_release_general_pkt_list_vif, notifying the firmware */
void
rtwb_fw_release_general_pkt_list(struct rtwb_softc *sc)
{
	struct rtwb_sta *sta = &sc->sc_sta;
	int i;

	for (i = 0; i < sta->general_pkt_num; i++)
		rtwb_fw_h2c_del_pkt_offload(sc, sta->general_pkt[i]);
	sta->general_pkt_num = 0;
}

/*
 * rtw89_mac_pkt_drop_sta with rtw89_fw_h2c_pkt_drop: drop what the
 * station's MAC ID still has queued, per access category.
 */
void
rtwb_fw_pkt_drop_sta(struct rtwb_softc *sc)
{
	static const uint8_t sels[] = {
		RTW89_PKT_DROP_SEL_MACID_BE_ONCE,
		RTW89_PKT_DROP_SEL_MACID_BK_ONCE,
		RTW89_PKT_DROP_SEL_MACID_VI_ONCE,
		RTW89_PKT_DROP_SEL_MACID_VO_ONCE,
	};
	const struct rtwb_vif *vif = &sc->sc_vif;
	uint32_t h2c[6];		/* H2C_PKT_DROP_LEN */
	int i;

	for (i = 0; i < nitems(sels); i++) {
		memset(h2c, 0, sizeof(h2c));
		h2c[0] = htole32(FIELD_PREP(GENMASK(7, 0), sels[i]) |	/* SEL */
		    FIELD_PREP(GENMASK(15, 8), sc->sc_sta.mac_id) |	/* MACID */
		    FIELD_PREP(GENMASK(23, 16), vif->mac_idx) |		/* BAND */
		    FIELD_PREP(GENMASK(31, 24), vif->port));		/* PORT */
		/* MBSSID 0; ROLE_A_INFO_TF_TRS */
		h2c[1] = htole32(FIELD_PREP(GENMASK(15, 8), vif->trigger));
		rtwb_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FW_OFLD,
		    H2C_FUNC_PKT_DROP, 0, 0, h2c, sizeof(h2c));
	}
}
