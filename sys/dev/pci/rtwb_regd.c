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
 * Regulatory domain: which regulation's TX power limits apply (rtw89
 * regd.c), the part of Linux cfg80211 (net/wireless/reg.c, sme.c) that
 * decides the country rtw89 is told about, and the channel list.
 *
 * rtw89 takes the country programmed in the efuse if there is one, and
 * then ignores everything else. Otherwise it follows cfg80211: the world
 * domain "00" (regulation WW) until a station connects to an AP whose
 * beacon carries a Country element; cfg80211 then switches to that
 * country, provided it knows it, and back to "00" on disconnection. The
 * country maps to a regulation per band through the REGD firmware
 * element (rtw89_regd_find_reg_by_name); unknown countries map to WW.
 *
 * OpenBSD has no regulatory database and net80211 does not look at the
 * Country element, so rtwb does cfg80211's part itself: net80211 hands
 * every management frame to rtwb_recv_mgmt (if_rtwb.c), which passes the
 * Country element of the AP's first beacon or probe response after
 * association to rtwb_regd_hint_country_ie.
 *
 * rtw89's ACPI _DSM policies (UK rules, UNII-4, 6 GHz, TAS) are not
 * evaluated: the laptop's card node has no rtw89 _DSM, and without one
 * rtw89 applies the defaults used here (UK follows ETSI limits; UNII-4
 * only for the US, which only matters with per-country channel lists).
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

/* include/linux/ieee80211.h */
#define IEEE80211_COUNTRY_IE_MIN_LEN	6

/* rtw89_ww_regd */
static const struct rtwb_regd rtwb_ww_regd = {
	"00", { RTW89_WW, RTW89_WW, RTW89_WW }
};

/* rtw89_regd_string */
static const char * const rtwb_regd_string[] = {
	[RTW89_WW] = "WW",
	[RTW89_ETSI] = "ETSI",
	[RTW89_FCC] = "FCC",
	[RTW89_MKK] = "MKK",
	[RTW89_NA] = "NA",
	[RTW89_IC] = "IC",
	[RTW89_KCC] = "KCC",
	[RTW89_ACMA] = "ACMA",
	[RTW89_NCC] = "NCC",
	[RTW89_MEXICO] = "MEXICO",
	[RTW89_CHILE] = "CHILE",
	[RTW89_UKRAINE] = "UKRAINE",
	[RTW89_CN] = "CN",
	[RTW89_QATAR] = "QATAR",
	[RTW89_UK] = "UK",
	[RTW89_THAILAND] = "THAILAND",
};
CTASSERT(nitems(rtwb_regd_string) == RTW89_REGD_NUM);

/*
 * The countries cfg80211 can switch to: those of the regulatory database
 * Linux loads (regulatory.db of wireless-regdb 2025.10.07, as used by the
 * Linux reference). reg_process_hint_country_ie ignores a Country
 * element naming any other country (reg_query_database fails), so rtw89
 * then stays at WW even if its own map knows the country.
 */
static const char rtwb_regdb_alpha2[][3] = {
	"AD", "AE", "AF", "AI", "AL", "AM", "AN", "AR", "AS", "AT", "AU", "AW",
	"AZ", "BA", "BB", "BD", "BE", "BF", "BG", "BH", "BL", "BM", "BN", "BO",
	"BR", "BS", "BT", "BW", "BY", "BZ", "CA", "CF", "CH", "CI", "CL", "CN",
	"CO", "CR", "CU", "CX", "CY", "CZ", "DE", "DK", "DM", "DO", "DZ", "EC",
	"EE", "EG", "ES", "ET", "FI", "FM", "FR", "GB", "GD", "GE", "GF", "GH",
	"GL", "GP", "GR", "GT", "GU", "GY", "HK", "HN", "HR", "HT", "HU", "ID",
	"IE", "IL", "IN", "IR", "IS", "IT", "JM", "JO", "JP", "KE", "KH", "KN",
	"KP", "KR", "KW", "KY", "KZ", "LB", "LC", "LI", "LK", "LS", "LT", "LU",
	"LV", "MA", "MC", "MD", "ME", "MF", "MH", "MK", "MN", "MO", "MP", "MQ",
	"MR", "MT", "MU", "MV", "MW", "MX", "MY", "NA", "NG", "NI", "NL", "NO",
	"NP", "NZ", "OM", "PA", "PE", "PF", "PG", "PH", "PK", "PL", "PM", "PR",
	"PT", "PW", "PY", "QA", "RE", "RO", "RS", "RU", "RW", "SA", "SE", "SG",
	"SI", "SK", "SN", "SR", "SV", "SX", "SY", "TC", "TD", "TG", "TH", "TN",
	"TR", "TT", "TW", "TZ", "UA", "UG", "US", "UY", "UZ", "VC", "VE", "VI",
	"VN", "VU", "WF", "WS", "YE", "YT", "ZA", "ZW"
};

/*
 * cfg80211's world regulatory domain below 6 GHz (net/wireless/reg.c
 * world_regdom; the "00" entry of regulatory.db has the same rules).
 * Frequencies in MHz.
 */
#define RTWB_RRF_NO_OFDM	0x01	/* NL80211_RRF_NO_OFDM */
#define RTWB_RRF_DFS		0x02	/* NL80211_RRF_DFS */
#define RTWB_RRF_NO_IR		0x04	/* NL80211_RRF_NO_IR */
#define RTWB_RRF_AUTO_BW	0x08	/* NL80211_RRF_AUTO_BW */

static const struct rtwb_reg_rule {
	uint16_t	start_freq;
	uint16_t	end_freq;
	uint16_t	max_bw;		/* MHz */
	int		flags;
} rtwb_world_regdom[] = {
	/* IEEE 802.11b/g, channels 1..11 */
	{ 2412 - 10, 2462 + 10, 40, 0 },
	/* IEEE 802.11b/g, channels 12..13 */
	{ 2467 - 10, 2472 + 10, 20, RTWB_RRF_NO_IR | RTWB_RRF_AUTO_BW },
	/* IEEE 802.11 channel 14 - Only JP enables this and for 802.11b only */
	{ 2484 - 10, 2484 + 10, 20, RTWB_RRF_NO_IR | RTWB_RRF_NO_OFDM },
	/* IEEE 802.11a, channel 36..48 */
	{ 5180 - 10, 5240 + 10, 80, RTWB_RRF_NO_IR | RTWB_RRF_AUTO_BW },
	/* IEEE 802.11a, channel 52..64 - DFS required */
	{ 5260 - 10, 5320 + 10, 80,
	    RTWB_RRF_NO_IR | RTWB_RRF_AUTO_BW | RTWB_RRF_DFS },
	/* IEEE 802.11a, channel 100..144 - DFS required */
	{ 5500 - 10, 5720 + 10, 160, RTWB_RRF_NO_IR | RTWB_RRF_DFS },
	/* IEEE 802.11a, channel 149..165 */
	{ 5745 - 10, 5825 + 10, 80, RTWB_RRF_NO_IR },
};

/* The channels rtw89 registers (rtw89_channels_2ghz, rtw89_channels_5ghz). */
static const uint8_t rtwb_channels_5ghz[] = {
	36, 40, 44, 48, 52, 56, 60, 64,
	100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
	149, 153, 157, 161, 165,
	169, 173, 177		/* UNII-4 (support_unii4) */
};
#define RTWB_CHANNELS_2GHZ_NUM	14	/* channels 1-14 */

/* rtw89_regd_find_reg_by_name */
static const struct rtwb_regd *
rtwb_regd_find_reg_by_name(struct rtwb_softc *sc, const char *alpha2)
{
	struct rtwb_txpwr_info *txp = sc->sc_txpwr;
	u_int i;

	for (i = 0; i < txp->regd_nr; i++) {
		if (memcmp(txp->regd_map[i].alpha2, alpha2, 2) == 0)
			return &txp->regd_map[i];
	}
	return &rtwb_ww_regd;
}

/* rtw89_regd_get_string */
const char *
rtwb_regd_get_string(uint8_t regd)
{
	if (regd >= RTW89_REGD_NUM)
		return "(unknown)";
	return rtwb_regd_string[regd];
}

/*
 * rtw89_regd_setup and rtw89_regd_init_hint. The country map is the REGD
 * firmware element, which rtwb requires (rtwb_fw_recognize_elements).
 * rtw89_regd_setup_reg_rules keeps its default, a PCIe device follows the
 * ETSI limits for the UK, as there is no rtw89 _DSM (see above).
 */
void
rtwb_regd_init(struct rtwb_softc *sc)
{
	struct rtwb_txpwr_info *txp = sc->sc_txpwr;
	const char *cc = (const char *)sc->sc_efuse.country_code;
	const struct rtwb_regd *chip_regd;

	txp->txpwr_uk_follow_etsi = 1;

	chip_regd = rtwb_regd_find_reg_by_name(sc, cc);
	if (chip_regd != &rtwb_ww_regd) {
		/* Country elements are ignored from now on. */
		txp->regd = chip_regd;
		txp->programmed = 1;
		DPRINTF(("%s: efuse country code: %s: mapping txregd to "
		    "{2g: %d, 5g: %d, 6g: %d}\n", DEVNAME(sc),
		    chip_regd->alpha2, chip_regd->txpwr_regd[RTW89_BAND_2G],
		    chip_regd->txpwr_regd[RTW89_BAND_5G],
		    chip_regd->txpwr_regd[RTW89_BAND_6G]));
		return;
	}

	txp->regd = &rtwb_ww_regd;
	DPRINTF(("%s: worldwide roaming chip, follow the setting of stack: "
	    "%s: mapping txregd to {2g: %d, 5g: %d, 6g: %d}\n", DEVNAME(sc),
	    txp->regd->alpha2, txp->regd->txpwr_regd[RTW89_BAND_2G],
	    txp->regd->txpwr_regd[RTW89_BAND_5G],
	    txp->regd->txpwr_regd[RTW89_BAND_6G]));
}

/* rtw89_regd_get */
uint8_t
rtwb_regd_get(struct rtwb_softc *sc, uint8_t band)
{
	struct rtwb_txpwr_info *txp = sc->sc_txpwr;
	uint8_t txpwr_regd = txp->regd->txpwr_regd[band];

	if (txp->txpwr_uk_follow_etsi && txpwr_regd == RTW89_UK)
		return RTW89_ETSI;

	return txpwr_regd;
}

/*
 * rtw89_regd_notifier: cfg80211 reports a new country. The UNII-4, 6 GHz,
 * TAS and antenna gain policies change nothing on the 8852B here: rtwb's
 * channel list is the world one, and there is no 6 GHz, TAS or antenna
 * gain table.
 */
static void
rtwb_regd_notifier(struct rtwb_softc *sc, const char *alpha2)
{
	struct rtwb_txpwr_info *txp = sc->sc_txpwr;

	rw_assert_wrlock(&sc->sc_ioctl_rwl);

	rtwb_leave_ps_mode(sc);

	if (!txp->programmed) {
		/* rtw89_regd_notifier_apply */
		txp->regd = rtwb_regd_find_reg_by_name(sc, alpha2);
		DPRINTF(("%s: get from stack, alpha2: %s: mapping txregd to "
		    "{2g: %d, 5g: %d, 6g: %d}\n", DEVNAME(sc),
		    txp->regd->alpha2, txp->regd->txpwr_regd[RTW89_BAND_2G],
		    txp->regd->txpwr_regd[RTW89_BAND_5G],
		    txp->regd->txpwr_regd[RTW89_BAND_6G]));
	}

	rtwb_core_set_chip_txpwr(sc);
}

/*
 * cfg80211 processes regulatory hints in a work queue
 * (reg_process_pending_hints); rtwb does so on its task queue, which may
 * wait for sc_ioctl_rwl. Only the latest hint matters.
 */
void
rtwb_regd_task(void *arg)
{
	struct rtwb_softc *sc = arg;
	char alpha2[3];
	int s;

	rw_enter_write(&sc->sc_ioctl_rwl);
	s = splnet();
	memcpy(alpha2, sc->sc_regd_hint, sizeof(alpha2));
	splx(s);
	rtwb_regd_notifier(sc, alpha2);
	rw_exit_write(&sc->sc_ioctl_rwl);
}

static void
rtwb_regd_hint(struct rtwb_softc *sc, const char *alpha2)
{
	int s = splnet();

	memcpy(sc->sc_regd_hint, alpha2, 2);
	sc->sc_regd_hint[2] = '\0';
	task_add(sc->sc_taskq, &sc->sc_regd_task);
	splx(s);
}

/*
 * regulatory_hint_country_ie with reg_process_hint_country_ie, for the
 * Country element `ie' (element ID and length included) of the BSS the
 * station has just associated with (cfg80211's __cfg80211_connect_result).
 * Called at IPL_NET, once per association; that also stands for
 * cfg80211 ignoring further Country elements until the station
 * disconnects.
 *
 * With the country in the efuse, Country elements are ignored
 * (REGULATORY_COUNTRY_IE_IGNORE). A country that the regulatory database
 * lacks is ignored, which also covers is_an_alpha2(). The environment
 * (third octet) does not matter to rtw89.
 */
void
rtwb_regd_hint_country_ie(struct rtwb_softc *sc, const uint8_t *ie)
{
	const char *alpha2 = (const char *)&ie[2];
	uint8_t len = ie[1];
	u_int i;

	/* IE len must be evenly divisible by 2 */
	if (len & 0x01 || len < IEEE80211_COUNTRY_IE_MIN_LEN)
		return;

	if (sc->sc_txpwr->programmed)
		return;

	for (i = 0; i < nitems(rtwb_regdb_alpha2); i++) {
		if (memcmp(rtwb_regdb_alpha2[i], alpha2, 2) == 0)
			break;
	}
	if (i == nitems(rtwb_regdb_alpha2)) {
		DPRINTF(("%s: country %c%c not in the regulatory database\n",
		    DEVNAME(sc), alpha2[0], alpha2[1]));
		return;
	}

	rtwb_regd_hint(sc, alpha2);
}

/*
 * regulatory_hint_disconnect: the station left its BSS, so cfg80211
 * restores the world domain (restore_regulatory_settings). Nothing to
 * restore with the country in the efuse. Called at IPL_NET.
 */
void
rtwb_regd_hint_disconnect(struct rtwb_softc *sc)
{
	if (sc->sc_txpwr->programmed)
		return;

	rtwb_regd_hint(sc, rtwb_ww_regd.alpha2);
}

/*
 * reg_get_max_bandwidth for an AUTO_BW rule: the span of the rules that
 * overlap or adjoin it, in either direction, whatever their flags.
 */
static u_int
rtwb_regd_max_bw(const struct rtwb_reg_rule *rule)
{
	u_int idx = rule - rtwb_world_regdom, no, start, end;

	if (!(rule->flags & RTWB_RRF_AUTO_BW))
		return rule->max_bw;

	start = rule->start_freq;
	for (no = idx; no > 0 &&
	    rtwb_world_regdom[no - 1].end_freq >= start; no--)
		start = rtwb_world_regdom[no - 1].start_freq;
	end = rule->end_freq;
	for (no = idx; no + 1 < nitems(rtwb_world_regdom) &&
	    rtwb_world_regdom[no + 1].start_freq <= end; no++)
		end = rtwb_world_regdom[no + 1].end_freq;
	return end - start;
}

/*
 * The channel list: rtw89's channels as cfg80211 enables them in the
 * world domain (handle_channel: a 20 MHz channel needs a rule that holds
 * all of it, the first such rule applies, a channel without one is
 * disabled). That leaves out UNII-4 (channels 169-177), which rtw89's
 * UNII-4 policy would also block in the world domain
 * (rtw89_regd_apply_policy_unii4).
 *
 * NO-IR channels (no initiating radiation, so passive scanning only) and
 * DFS channels, which are NO-IR here as well, become passive channels;
 * NO-OFDM leaves only CCK. HT needs OFDM, VHT is for 5 GHz, and HE goes
 * with HT.
 *
 * The rule's maximum bandwidth allows 40 MHz (HT40) and, on 5 GHz, 80 MHz
 * channels (handle_channel's NO_HT40 and NO_80MHZ flags). Which secondary
 * channel a 40 MHz channel may use, and which 80 MHz channels exist,
 * net80211 checks against the 802.11 operating classes
 * (ieee80211_setup_htop, ieee80211_setup_vhtop); rtwb_bss_chan
 * (if_rtwb.c) checks that each of their 20 MHz channels is enabled and
 * allows the width, as cfg80211_chandef_usable does.
 */
void
rtwb_regd_setup_channels(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	const struct rtwb_reg_rule *rule;
	struct ieee80211_channel *c;
	uint8_t chans[RTWB_CHANNELS_2GHZ_NUM + nitems(rtwb_channels_5ghz)];
	u_int i, j, chan, flags, freq, max_bw;

	for (i = 0; i < RTWB_CHANNELS_2GHZ_NUM; i++)
		chans[i] = i + 1;
	memcpy(&chans[RTWB_CHANNELS_2GHZ_NUM], rtwb_channels_5ghz,
	    sizeof(rtwb_channels_5ghz));

	for (i = 0; i < nitems(chans); i++) {
		chan = chans[i];
		flags = chan <= 14 ? IEEE80211_CHAN_2GHZ : IEEE80211_CHAN_5GHZ;
		freq = ieee80211_ieee2mhz(chan, flags);

		for (j = 0; j < nitems(rtwb_world_regdom); j++) {
			rule = &rtwb_world_regdom[j];
			if (freq - 10 >= rule->start_freq &&
			    freq + 10 <= rule->end_freq)
				break;
		}
		if (j == nitems(rtwb_world_regdom))
			continue;

		if (chan > 14)
			flags = IEEE80211_CHAN_A | IEEE80211_CHAN_HT |
			    IEEE80211_CHAN_VHT;
		else if (rule->flags & RTWB_RRF_NO_OFDM)
			flags = IEEE80211_CHAN_B;
		else
			flags = IEEE80211_CHAN_B | IEEE80211_CHAN_G |
			    IEEE80211_CHAN_HT;
		if (rule->flags & (RTWB_RRF_NO_IR | RTWB_RRF_DFS))
			flags |= IEEE80211_CHAN_PASSIVE;
		max_bw = rtwb_regd_max_bw(rule);
		if ((flags & IEEE80211_CHAN_HT) && max_bw >= 40)
			flags |= IEEE80211_CHAN_40MHZ;

		c = &ic->ic_channels[chan];
		c->ic_freq = freq;
		c->ic_flags = flags;
		c->ic_xflags = 0;
		if ((flags & IEEE80211_CHAN_VHT) && max_bw >= 80)
			c->ic_xflags |= IEEE80211_CHANX_80MHZ;
		/* rtw89 has HE capabilities in both bands */
		if (flags & IEEE80211_CHAN_HT)
			c->ic_xflags |= IEEE80211_CHANX_HE;
	}
}
