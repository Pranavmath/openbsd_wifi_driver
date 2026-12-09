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
 * Hardware keys: the security CAM half of rtw89 cam.c, and the net80211
 * key hooks in place of rtw89_ops_set_key.
 *
 * The 8852B encrypts and decrypts CCMP in hardware. As in rtw89 it does
 * not build the CCMP header (hw_sec_hdr is false), so the driver inserts
 * it and the hardware appends the MIC; on receive the hardware leaves
 * both in place and net80211 checks the packet number. Management frames
 * are never encrypted by the hardware (hw_mgmt_tx_encrypt is false), and
 * TKIP is software only (hw_tkip_crypto is false). With management frame
 * protection, unicast management frames are decrypted with the pairwise
 * key; the IGTK (BIP) goes to the chip as in rtw89, but net80211 checks
 * the BIP of group-addressed frames in software, as mac80211 does.
 *
 * Every key is also loaded for net80211's software crypto, as mac80211
 * keeps its own copy of the keys it hands to rtw89. The hardware takes
 * over a key once the key task has written it to the chip, which needs
 * the firmware and so process context; until then, and for frames the
 * hardware did not decrypt, software does the work. So keys take effect
 * as soon as net80211 sets them, without the deferred port opening
 * (EBUSY) of iwx(4).
 *
 * One vif in station mode: all keys go to the vif's address CAM entry
 * (rtw89_get_addr_cam_of), in RTW89_ADDR_CAM_SEC_NORMAL mode.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#include <sys/task.h>
#include <sys/timeout.h>

#include <machine/bus.h>

#include <net/if.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>

#include <net80211/ieee80211_var.h>

#include <dev/pci/pcivar.h>

#include <dev/pci/if_rtwbreg.h>
#include <dev/pci/if_rtwbvar.h>

/* The slot of a key in sc_keys, or -1 for keys the hardware never gets. */
static int
rtwb_cam_key_slot(const struct ieee80211_key *k)
{
	switch (k->k_cipher) {
	case IEEE80211_CIPHER_CCMP:
		if (!(k->k_flags & IEEE80211_KEY_GROUP))
			return 0;
		return k->k_id < IEEE80211_WEP_NKID ? 1 + k->k_id : -1;
	case IEEE80211_CIPHER_BIP:
		return k->k_id >= IEEE80211_WEP_NKID &&
		    k->k_id < IEEE80211_GROUP_NKID ? 1 + k->k_id : -1;
	default:
		return -1;
	}
}

/* The hardware's copy of k, if it is in the security CAM and current. */
const struct rtwb_key *
rtwb_cam_hw_key(struct rtwb_softc *sc, const struct ieee80211_key *k)
{
	const struct rtwb_key *key;
	int slot;

	if ((slot = rtwb_cam_key_slot(k)) < 0)
		return NULL;
	key = &sc->sc_keys[slot];
	if (key->k != k || !key->hw_valid || key->hw_gen != key->gen)
		return NULL;
	return key;
}

/*
 * net80211's ic_set_key, called at IPL_NET, often from the receive path.
 * The software copy is set up here; the hardware's by the key task.
 */
int
rtwb_set_key(struct ieee80211com *ic, struct ieee80211_node *ni,
    struct ieee80211_key *k)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;
	struct rtwb_key *key;
	int error, s, slot;

	if ((error = ieee80211_set_key(ic, ni, k)) != 0)
		return error;
	if (ic->ic_opmode != IEEE80211_M_STA ||
	    (slot = rtwb_cam_key_slot(k)) < 0)
		return 0;

	s = splnet();
	key = &sc->sc_keys[slot];
	key->k = k;
	key->gen++;
	key->type = k->k_cipher == IEEE80211_CIPHER_BIP ?
	    RTW89_SEC_KEY_TYPE_BIP_CCMP128 : RTW89_SEC_KEY_TYPE_CCMP128;
	key->keyidx = k->k_id;
	memcpy(key->key, k->k_key, sizeof(key->key));
	task_add(sc->sc_taskq, &sc->sc_key_task);
	splx(s);
	return 0;
}

/* net80211's ic_delete_key; k is cleared on return. */
void
rtwb_delete_key(struct ieee80211com *ic, struct ieee80211_node *ni,
    struct ieee80211_key *k)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;
	struct rtwb_key *key;
	int s, slot;

	s = splnet();
	if ((slot = rtwb_cam_key_slot(k)) >= 0 &&
	    (key = &sc->sc_keys[slot])->k == k) {
		key->k = NULL;
		key->gen++;
		explicit_bzero(key->key, sizeof(key->key));
		task_add(sc->sc_taskq, &sc->sc_key_task);
	}
	splx(s);
	ieee80211_delete_key(ic, ni, k);
}

/* rtw89_cam_get_avail_sec_cam, for a 128-bit key */
static int
rtwb_cam_get_avail_sec_cam(struct rtwb_softc *sc, uint8_t *idx)
{
	int i;

	for (i = 0; i < RTWB_SEC_CAM_NUM; i++) {
		if (!(sc->sc_sec_cam_map[i / 32] & (1U << (i % 32)))) {
			sc->sc_sec_cam_map[i / 32] |= 1U << (i % 32);
			*idx = i;
			return 0;
		}
	}
	return EBUSY;
}

static void
rtwb_cam_release_sec_cam(struct rtwb_softc *sc, uint8_t idx)
{
	sc->sc_sec_cam_map[idx / 32] &= ~(1U << (idx % 32));
}

/*
 * rtw89_cam_get_addr_cam_key_idx in RTW89_ADDR_CAM_SEC_NORMAL mode:
 * entries 0-1 take pairwise keys, 2-4 group keys and 5-6 BIP keys.
 */
static int
rtwb_cam_get_addr_cam_key_idx(const struct rtwb_addr_cam_entry *addr_cam,
    const struct rtwb_key *key, int pairwise, uint8_t *slot)
{
	int i, first, last;

	if (key->type == RTW89_SEC_KEY_TYPE_BIP_CCMP128) {
		first = 5;
		last = 6;
	} else if (pairwise) {
		first = 0;
		last = 1;
	} else {
		first = 2;
		last = 4;
	}

	for (i = first; i <= last; i++) {
		if (!(addr_cam->sec_cam_map & (1 << i))) {
			*slot = i;
			return 0;
		}
	}
	return EBUSY;
}

/* rtwsta->tid_rx_stats reset (rtw89_core_tid_rx_stats_reset) */
static void
rtwb_cam_tid_rx_stats_reset(struct rtwb_softc *sc)
{
	struct rtwb_sta *sta = &sc->sc_sta;
	int tid;

	for (tid = 0; tid < IEEE80211_NUM_TID; tid++) {
		if (!(sta->rx_pn_started & (1 << tid)))
			continue;
		sta->rx_last_pn[tid] = -1;
		sta->rx_last_sn[tid] = RTWB_SN_MASK;
	}
}

/*
 * rtw89_cam_sec_key_add, rtw89_cam_sec_key_install and
 * __rtw89_cam_attach_sec_cam: write the key to a free security CAM entry,
 * then point an entry of the address CAM at it. The 8852B has no DCTL
 * security CAM command (h2c_dctl_sec_cam is NULL).
 */
static int
rtwb_cam_sec_key_add(struct rtwb_softc *sc, struct rtwb_key *key,
    int pairwise)
{
	struct rtwb_addr_cam_entry *addr_cam = &sc->sc_vif.addr_cam;
	uint8_t idx, slot;
	int error;

	if ((error = rtwb_cam_get_avail_sec_cam(sc, &idx)) != 0) {
		printf("%s: no available sec cam\n", DEVNAME(sc));
		return error;
	}
	key->sec_cam_idx = idx;
	if ((error = rtwb_fw_h2c_sec_key(sc, key)) != 0)
		goto release;

	if ((error = rtwb_cam_get_addr_cam_key_idx(addr_cam, key, pairwise,
	    &slot)) != 0) {
		printf("%s: failed to get addr cam key idx\n", DEVNAME(sc));
		goto release;
	}
	addr_cam->sec_ent_keyid[slot] = key->keyidx;
	addr_cam->sec_ent[slot] = idx;
	addr_cam->sec_cam_map |= 1 << slot;
	if ((error = rtwb_fw_h2c_cam(sc)) != 0) {
		addr_cam->sec_cam_map &= ~(1 << slot);
		goto release;
	}

	key->addr_cam_slot = slot;
	key->hw_valid = 1;
	key->hw_gen = key->gen;
	if (pairwise)	/* rtw89_ops_set_key */
		rtwb_cam_tid_rx_stats_reset(sc);
	return 0;

release:
	rtwb_cam_release_sec_cam(sc, idx);
	return error;
}

/*
 * rtw89_cam_sec_key_del and __rtw89_cam_detach_sec_cam: clear the
 * address CAM entries pointing at the key (which disables it; the
 * security CAM entry itself is not rewritten) and free the entry. As in
 * rtw89, the cleared entries keep their old contents.
 */
static void
rtwb_cam_sec_key_del(struct rtwb_softc *sc, struct rtwb_key *key,
    int inform_fw)
{
	struct rtwb_addr_cam_entry *addr_cam = &sc->sc_vif.addr_cam;
	int i;

	for (i = 0; i < RTWB_SEC_CAM_IN_ADDR_CAM; i++)
		if ((addr_cam->sec_cam_map & (1 << i)) &&
		    addr_cam->sec_ent[i] == key->sec_cam_idx)
			addr_cam->sec_cam_map &= ~(1 << i);
	if (inform_fw)
		rtwb_fw_h2c_cam(sc);
	rtwb_cam_release_sec_cam(sc, key->sec_cam_idx);
	key->hw_valid = 0;
}

/*
 * Bring the security CAM in line with the keys net80211 holds, in slot
 * order (pairwise key first, as mac80211 installs them). Only while
 * associated: rtwb_bss_leave takes all keys down when the BSS is left.
 */
void
rtwb_key_task(void *arg)
{
	struct rtwb_softc *sc = arg;
	struct ieee80211com *ic = &sc->sc_ic;
	struct rtwb_key *key;
	int flushed = 0, i, s;

	rw_enter_write(&sc->sc_ioctl_rwl);
	s = splnet();
	if (!(ic->ic_if.if_flags & IFF_RUNNING) || !sc->sc_sta.assoc)
		goto out;
	rtwb_leave_ps_mode(sc);	/* rtw89_ops_set_key */

	for (i = 0; i < RTWB_NKEYS; i++) {
		key = &sc->sc_keys[i];
		if (key->hw_valid && key->hw_gen != key->gen) {
			/* DISABLE_KEY: frames already queued go out first */
			if (!flushed) {
				rtwb_pci_flush_queues(sc);
				rtwb_mac_flush_txq(sc);
				flushed = 1;
			}
			rtwb_cam_sec_key_del(sc, key, 1);
		}
		if (key->k == NULL || key->hw_valid)
			continue;
		/* rtw89_ops_set_key, SET_KEY */
		rtwb_coex_ntfy_specific_packet(sc, BTC_PKT_EAPOL_END);
		if (rtwb_cam_sec_key_add(sc, key, i == 0) != 0)
			printf("%s: failed to add key to sec cam\n",
			    DEVNAME(sc));
	}
out:
	splx(s);
	rw_exit_write(&sc->sc_ioctl_rwl);
}

/*
 * Take keys out of the hardware and forget what net80211 had set (it
 * deletes its keys itself): the pairwise key, as mac80211 does when the
 * station goes away (DISABLE_KEY, after the flush), or the group keys,
 * which mac80211 frees with the vif's keys once the BSS is left. Without
 * inform_fw (the chip is going down) the firmware is not told. Called at
 * IPL_NET.
 */
void
rtwb_cam_reset_keys(struct rtwb_softc *sc, int group, int inform_fw)
{
	struct rtwb_key *key;
	int i;

	task_del(sc->sc_taskq, &sc->sc_key_task);
	for (i = group ? 1 : 0; i < (group ? RTWB_NKEYS : 1); i++) {
		key = &sc->sc_keys[i];
		if (key->hw_valid)
			rtwb_cam_sec_key_del(sc, key, inform_fw);
		explicit_bzero(key, sizeof(*key));
	}
}
