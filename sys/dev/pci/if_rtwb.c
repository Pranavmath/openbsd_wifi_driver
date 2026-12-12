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
 * Driver for the Realtek RTL8852BE PCIe 802.11ax adapter.
 *
 * The chip-specific logic is ported from the Linux rtw89 driver; function
 * comments name the rtw89 function a piece of code corresponds to.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/mbuf.h>
#include <sys/rwlock.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/task.h>

#include <machine/bus.h>
#include <machine/intr.h>

#include <net/if.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>

#include <net80211/ieee80211_var.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/pci/pcidevs.h>

#include <dev/pci/if_rtwbreg.h>
#include <dev/pci/if_rtwbvar.h>

int	rtwb_match(struct device *, void *, void *);
void	rtwb_attach(struct device *, struct device *, void *);
void	rtwb_attachhook(struct device *);
int	rtwb_activate(struct device *, int);
void	rtwb_ifattach(struct rtwb_softc *);
int	rtwb_ioctl(struct ifnet *, u_long, caddr_t);
void	rtwb_watchdog(struct ifnet *);
int	rtwb_media_change(struct ifnet *);
int	rtwb_init(struct ifnet *);
void	rtwb_stop(struct ifnet *);
void	rtwb_set_ieee_channel(struct rtwb_softc *, struct ieee80211_channel *);
#ifdef RTWB_DEBUG
void	rtwb_monitor_width(struct rtwb_softc *, struct rtwb_chan *);
#endif
void	rtwb_bss_chan(struct rtwb_softc *, struct ieee80211_node *, int,
	    struct rtwb_chan *);
int	rtwb_bss_rechan(struct rtwb_softc *);
void	rtwb_updatechan(struct ieee80211com *);
void	rtwb_chan_task(void *);
int	rtwb_newstate(struct ieee80211com *, enum ieee80211_state, int);
void	rtwb_newstate_task(void *);
void	rtwb_scan(struct rtwb_softc *);
void	rtwb_bss_join(struct rtwb_softc *);
void	rtwb_sta_set_caps(struct rtwb_softc *, struct ieee80211_node *);
int	rtwb_core_sta_link_assoc(struct rtwb_softc *, struct ieee80211_node *);
void	rtwb_bss_assoc(struct rtwb_softc *);
void	rtwb_bss_leave(struct rtwb_softc *, enum ieee80211_state);
void	rtwb_updateedca(struct ieee80211com *);
void	rtwb_updateslot(struct ieee80211com *);
void	rtwb_conf_tx_ac(struct rtwb_softc *, uint8_t, uint8_t, uint8_t,
	    uint8_t, uint16_t, int);
void	rtwb_set_wmm_default(struct rtwb_softc *, int, int, int);
int	rtwb_bss_use_11b(struct rtwb_softc *, struct ieee80211_node *);
void	rtwb_conf_tx_task(void *);
int	rtwb_ampdu_rx_start(struct ieee80211com *, struct ieee80211_node *,
	    uint8_t);
void	rtwb_ampdu_rx_stop(struct ieee80211com *, struct ieee80211_node *,
	    uint8_t);
int	rtwb_ampdu_tx_start(struct ieee80211com *, struct ieee80211_node *,
	    uint8_t);
void	rtwb_ampdu_tx_stop(struct ieee80211com *, struct ieee80211_node *,
	    uint8_t);
void	rtwb_ba_task(void *);
void	rtwb_recv_mgmt(struct ieee80211com *, struct mbuf *,
	    struct ieee80211_node *, struct ieee80211_rxinfo *, int);
void	rtwb_track_timeout(void *);
void	rtwb_track_task(void *);
void	rtwb_print_link_stats(struct rtwb_softc *);
int	rtwb_core_start(struct rtwb_softc *);
void	rtwb_core_stop(struct rtwb_softc *);

const struct cfattach rtwb_ca = {
	sizeof(struct rtwb_softc), rtwb_match, rtwb_attach, NULL,
	rtwb_activate
};

struct cfdriver rtwb_cd = {
	NULL, "rtwb", DV_IFNET
};

static const struct pci_matchid rtwb_devices[] = {
	{ PCI_VENDOR_REALTEK, PCI_PRODUCT_REALTEK_RTL8852BE },
};

int
rtwb_match(struct device *parent, void *match, void *aux)
{
	return pci_matchbyid(aux, rtwb_devices, nitems(rtwb_devices));
}

void
rtwb_attach(struct device *parent, struct device *self, void *aux)
{
	struct rtwb_softc *sc = (struct rtwb_softc *)self;
	struct pci_attach_args *pa = aux;
	pci_intr_handle_t ih;
	const char *intrstr;
	pcireg_t memtype, reg;

	sc->sc_pc = pa->pa_pc;
	sc->sc_tag = pa->pa_tag;
	sc->sc_dmat = pa->pa_dmat;	/* 32-bit DMA, as rtw89 in our setup */
	rw_init(&sc->sc_ioctl_rwl, "rtwbioc");
	mq_init(&sc->sc_c2h_queue, RTWB_RXBD_NUM, IPL_NET);
	task_set(&sc->sc_c2h_task, rtwb_fw_c2h_work, sc);
	timeout_set(&sc->sc_track_to, rtwb_track_timeout, sc);
	timeout_set(&sc->sc_track_ps_to, rtwb_track_ps_timeout, sc);
	task_set(&sc->sc_track_ps_task, rtwb_track_ps_task, sc);
	mtx_init(&sc->sc_rpwm_mtx, IPL_NET);
	task_set(&sc->sc_track_task, rtwb_track_task, sc);
	timeout_set(&sc->sc_cfo_to, rtwb_dm_cfo_timeout, sc);
	task_set(&sc->sc_cfo_task, rtwb_dm_cfo_track_task, sc);
	task_set(&sc->sc_regd_task, rtwb_regd_task, sc);
	task_set(&sc->sc_newstate_task, rtwb_newstate_task, sc);
	task_set(&sc->sc_conf_tx_task, rtwb_conf_tx_task, sc);
	task_set(&sc->sc_ba_task, rtwb_ba_task, sc);
	task_set(&sc->sc_chan_task, rtwb_chan_task, sc);
	task_set(&sc->sc_key_task, rtwb_key_task, sc);

	/* Registers live in BAR 2 (rtw89_pci_setup_mapping). */
	memtype = pci_mapreg_type(pa->pa_pc, pa->pa_tag, PCI_MAPREG_START + 0x08);
	if (pci_mapreg_map(pa, PCI_MAPREG_START + 0x08, memtype, 0,
	    &sc->sc_st, &sc->sc_sh, NULL, &sc->sc_sz, 0)) {
		printf(": can't map registers\n");
		return;
	}

	/* rtw89_pci_claim_device: enable bus mastering. */
	reg = pci_conf_read(sc->sc_pc, sc->sc_tag, PCI_COMMAND_STATUS_REG);
	reg |= PCI_COMMAND_MASTER_ENABLE;
	pci_conf_write(sc->sc_pc, sc->sc_tag, PCI_COMMAND_STATUS_REG, reg);

	/*
	 * rtw89_pci_request_irq: MSI, else INTx. The chip keeps its
	 * interrupts masked until the interface is brought up.
	 */
	if (pci_intr_map_msi(pa, &ih) != 0 && pci_intr_map(pa, &ih) != 0) {
		printf(": can't map interrupt\n");
		return;
	}
	intrstr = pci_intr_string(sc->sc_pc, ih);
	sc->sc_ih = pci_intr_establish(sc->sc_pc, ih, IPL_NET, rtwb_pci_intr,
	    sc, DEVNAME(sc));
	if (sc->sc_ih == NULL) {
		printf(": can't establish interrupt");
		if (intrstr != NULL)
			printf(" at %s", intrstr);
		printf("\n");
		return;
	}
	printf(": %s\n", intrstr);
	rtwb_pci_config_intr_mask(sc);

	sc->sc_taskq = taskq_create(DEVNAME(sc), 1, IPL_NET, 0);
	if (sc->sc_taskq == NULL) {
		printf("%s: can't create task queue\n", DEVNAME(sc));
		return;
	}

	/* rtw89_core_init */
	sc->sc_rx_fltr = DEFAULT_AX_RX_FLTR;
	/* rtw89_entity_init: rtw89_config_default_chandef */
	rtwb_chan_create(&sc->sc_chan, 1, 1, RTW89_BAND_2G,
	    RTW89_CHANNEL_WIDTH_20);
	rtwb_sar_init(sc);

	/* rtw89_pci_setup_resource: DMA rings are allocated once, here. */
	if (rtwb_pci_alloc(sc) != 0)
		return;

	/* Chip bring-up needs firmware from the root filesystem. */
	config_mountroot(self, rtwb_attachhook);
}

/*
 * rtw89_chip_info_setup: power up once to read the efuse and the PHY
 * capabilities, then power down until the interface is brought up.
 */
void
rtwb_attachhook(struct device *self)
{
	struct rtwb_softc *sc = (struct rtwb_softc *)self;
	int error;

	rtwb_read_chip_ver(sc);

	error = rtwb_mac_pwr_on(sc);
	if (error) {
		printf("%s: failed to power on (%d)\n", DEVNAME(sc), error);
		return;
	}

	if ((error = rtwb_fw_load(sc)) != 0)
		goto out;

	/* rtw89_chip_efuse_info_setup */
	if ((error = rtwb_mac_partial_init(sc)) != 0)
		goto out;
	if ((error = rtwb_efuse_parse(sc)) == 0)
		error = rtwb_fw_setup_phycap(sc);
	rtwb_pci_mac_pre_deinit(sc);

	/* rtw89_fw_recognize_elements, rtw89_core_setup_rfe_parms */
	if (error == 0)
		error = rtwb_fw_recognize_elements(sc);
	if (error == 0)
		error = rtwb_txpwr_init(sc);
	/* rtw89_core_register_hw: rtw89_regd_setup, rtw89_regd_init_hint */
	if (error == 0)
		rtwb_regd_init(sc);

out:
	rtwb_mac_pwr_off(sc);
	if (error)
		return;

	sc->sc_flags |= RTWB_F_PROBE_DONE;
	rtwb_ps_update_mode(sc);	/* rtw89_core_init */
	/* rtw89_core_register_hw: rtw89_btc_init */
	rtwb_coex_init(sc);

	printf("%s: CV %u, ACV %u, RFE %u, %uT%uR, firmware %u.%u.%u.%u, "
	    "address %s\n", DEVNAME(sc), sc->sc_cv, sc->sc_acv,
	    sc->sc_efuse.rfe_type, sc->sc_tx_nss, sc->sc_rx_nss,
	    sc->sc_fw.ver[0], sc->sc_fw.ver[1], sc->sc_fw.ver[2],
	    sc->sc_fw.ver[3], ether_sprintf(sc->sc_efuse.addr));

	rtwb_ifattach(sc);
}

/*
 * Suspend and resume. Without WoWLAN, mac80211 suspends rtw89 by
 * disconnecting and stopping the chip, as on interface down, and resumes
 * by starting it again and reconnecting; rtw89's PCI suspend and resume
 * handlers keep the PCIe registers across the sleep. So: QUIESCE is
 * `ifconfig down' (a deauth to the AP, then the chip powers off),
 * SUSPEND and RESUME are rtw89_pci_suspend/_resume, and WAKEUP brings
 * an interface that was up back up, which scans and reconnects. The
 * chip is always powered off across the sleep, whether or not the
 * platform cuts its power.
 */
int
rtwb_activate(struct device *self, int act)
{
	struct rtwb_softc *sc = (struct rtwb_softc *)self;
	struct ifnet *ifp = &sc->sc_ic.ic_if;
	int s, error;

	if (!(sc->sc_flags & RTWB_F_PROBE_DONE))
		return 0;

	switch (act) {
	case DVACT_QUIESCE:
		rw_enter_write(&sc->sc_ioctl_rwl);
		s = splnet();
		if (ifp->if_flags & IFF_RUNNING)
			rtwb_stop(ifp);
		/* Until WAKEUP, `ifconfig up' only sets IFF_UP. */
		sc->sc_flags |= RTWB_F_SUSPENDED;
		splx(s);
		rw_exit_write(&sc->sc_ioctl_rwl);
		/* Tasks that run from now on find the interface down. */
		taskq_barrier(sc->sc_taskq);
		break;
	case DVACT_SUSPEND:
		rtwb_pci_suspend(sc);
		sc->sc_flags |= RTWB_F_PCI_SUSPENDED;
		break;
	case DVACT_RESUME:
		rtwb_pci_resume(sc);
		sc->sc_flags &= ~RTWB_F_PCI_SUSPENDED;
		break;
	case DVACT_WAKEUP:
		rw_enter_write(&sc->sc_ioctl_rwl);
		s = splnet();
		/*
		 * If a device after us failed to suspend, the kernel skips
		 * RESUME but still sends WAKEUP.
		 */
		if (sc->sc_flags & RTWB_F_PCI_SUSPENDED) {
			rtwb_pci_resume(sc);
			sc->sc_flags &= ~RTWB_F_PCI_SUSPENDED;
		}
		sc->sc_flags &= ~RTWB_F_SUSPENDED;
		if ((ifp->if_flags & (IFF_UP | IFF_RUNNING)) == IFF_UP &&
		    (error = rtwb_init(ifp)) != 0)
			printf("%s: could not start after resume (%d)\n",
			    DEVNAME(sc), error);
		splx(s);
		rw_exit_write(&sc->sc_ioctl_rwl);
		break;
	}
	return 0;
}

/*
 * HE PHY capabilities byte 0, the channel widths, for a band: rtw89 has
 * a set of HE capabilities per band, net80211 only one (rtwb_bss_join
 * sets it for the BSS's band).
 */
uint8_t
rtwb_he_phy_cap0(int band)
{
	return band == RTW89_BAND_2G ?
	    IEEE80211_HE_PHYCAP0_CHAN_WIDTH_40_IN_2G :
	    IEEE80211_HE_PHYCAP0_CHAN_WIDTH_40_80_IN_5G;
}

/*
 * ieee80211_get_adjusted_he_cap: DCM up to the RU of the connection's
 * width limit, which for this chip (40 MHz HT, VHT 80 MHz) is 40 MHz on
 * 2 GHz and 80 MHz on 5 GHz. The other adjustments are for limits below
 * 40 MHz or of 160 MHz, which do not occur.
 */
static uint8_t
rtwb_he_phy_cap8(int band)
{
	/* HE_ER_SU_PPDU_4XLTF_AND_08_US_GI, HE_ER_SU_1XLTF_AND_08_US_GI */
	return 0x01 | 0x10 | (band == RTW89_BAND_2G ?
	    RTWB_HE_PHY8_DCM_MAX_RU_484 : RTWB_HE_PHY8_DCM_MAX_RU_996);
}

/*
 * rtw89_init_he_cap for a station: no 160 MHz, no PPE thresholds. As
 * net80211 has no names for most of the bits, they are listed here.
 */
static void
rtwb_init_he_cap(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	uint8_t *mac = ic->ic_he_mac_cap, *phy = ic->ic_he_phy_cap;
	uint16_t mcs_map = 0;
	int i;

	/* HTC_HE */
	mac[0] = 0x01;
	/* TF_MAC_PAD_DUR_16US */
	mac[1] = 0x08;
	/* ALL_ACK, BSR */
	mac[2] = 0x02 | 0x08;
	/* MAX_AMPDU_LEN_EXP_EXT_2 */
	mac[3] = 0x10;
	/* OPS, AMSDU_IN_AMPDU */
	mac[4] = 0x20 | 0x40;
	/* HT_VHT_TRIG_FRAME_RX */
	mac[5] = 0x80;

	phy[0] = rtwb_he_phy_cap0(RTW89_BAND_5G);
	/* DEVICE_CLASS_A, LDPC_CODING_IN_PAYLOAD, HE_LTF_AND_GI_..._0_8US */
	phy[1] = 0x10 | RTWB_HE_PHY1_LDPC_CODING_IN_PAYLOAD | 0x40;
	/* NDP_4x_LTF_AND_3_2US, STBC_TX/RX_UNDER_80MHZ, DOPPLER_TX */
	phy[2] = 0x02 | 0x04 | RTWB_HE_PHY2_STBC_RX_UNDER_80MHZ | 0x10;
	/* DCM_MAX_CONST_RX_16_QAM, DCM_MAX_CONST_TX_16_QAM, DCM_MAX_TX_NSS_2 */
	phy[3] = RTWB_HE_PHY3_DCM_MAX_CONST_RX_16_QAM | 0x03 | 0x04;
	/* SU_BEAMFORMEE, BEAMFORMEE_MAX_STS_UNDER_80MHZ_4 */
	phy[4] = 0x01 | 0x0c;
	/* NG16_SU_FEEDBACK, NG16_MU_FEEDBACK; not on the first cut */
	phy[5] = sc->sc_cv == RTWB_CHIP_CAV ? 0 : 0x40 | 0x80;
	/*
	 * CODEBOOK_SIZE_42_SU, CODEBOOK_SIZE_75_MU, TRIG_SU_BEAMFORMING_FB,
	 * PARTIAL_BW_EXT_RANGE
	 */
	phy[6] = 0x01 | 0x02 | 0x04 | RTWB_HE_PHY6_PARTIAL_BW_EXT_RANGE;
	/* POWER_BOOST_FACTOR_SUPP, HE_SU_MU_PPDU_4XLTF_AND_08_US_GI, MAX_NC_1 */
	phy[7] = 0x02 | 0x04 | 0x08;
	/*
	 * HE_ER_SU_PPDU_4XLTF_AND_08_US_GI, HE_ER_SU_1XLTF_AND_08_US_GI,
	 * DCM_MAX_RU_996 (rtwb_he_phy_cap8)
	 */
	phy[8] = rtwb_he_phy_cap8(RTW89_BAND_5G);
	/*
	 * LONGER_THAN_16_SIGB_OFDM_SYM, TX/RX_1024_QAM_LESS_THAN_242_TONE_RU,
	 * RX_FULL_BW_SU_USING_MU_WITH_COMP_SIGB, _NON_COMP_SIGB, nominal
	 * packet padding 16 us
	 */
	phy[9] = 0x01 | 0x04 | 0x08 | 0x10 | 0x20 |
	    (2 << RTWB_HE_PHY9_NOMINAL_PKT_PADDING_SHIFT);
	phy[10] = 0;

	for (i = 1; i <= IEEE80211_HE_NUM_SS; i++)
		mcs_map |= (i <= sc->sc_rx_nss ? IEEE80211_HE_MCS_0_11 :
		    IEEE80211_HE_MCS_SS_NOT_SUPP) <<
		    IEEE80211_HE_MCS_FOR_SS_SHIFT(i);
	ic->ic_he_rxmcs_80 = ic->ic_he_txmcs_80 = mcs_map;
	ic->ic_he_rxmcs_160 = ic->ic_he_txmcs_160 = 0;
	ic->ic_he_rxmcs_80p80 = ic->ic_he_txmcs_80p80 = 0;
}

/*
 * Network interface; monitor mode receives only.
 *
 * The HT, VHT and HE capabilities are rtw89's (rtw89_init_ht_cap,
 * rtw89_init_vht_cap, rtw89_init_he_cap) as far as net80211 has them,
 * without MCS 32 (40 MHz duplicate), which net80211 would offer as a
 * fixed media rate.
 */
void
rtwb_ifattach(struct rtwb_softc *sc)
{
	static const uint16_t ht_highest[] = { 150, 300, 450, 600 };
	static const uint16_t vht_highest_bw80[] = { 433, 867, 1300, 1733 };
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	int i;

	ic->ic_phytype = IEEE80211_T_OFDM;
	ic->ic_opmode = IEEE80211_M_STA;
	ic->ic_state = IEEE80211_S_INIT;
	ic->ic_caps = IEEE80211_C_MONITOR | IEEE80211_C_SHPREAMBLE |
	    IEEE80211_C_SHSLOT | IEEE80211_C_QOS | IEEE80211_C_TX_AMPDU |
	    IEEE80211_C_SCANALL |	/* firmware scans all channels */
	    IEEE80211_C_SCANALLBAND |	/* in both bands at once */
	    IEEE80211_C_PMGT | IEEE80211_C_RSN | IEEE80211_C_MFP;
	/* Power save on by default, as for mac80211 and iwx. */
	ic->ic_flags |= IEEE80211_F_PMGTON;
	IEEE80211_ADDR_COPY(ic->ic_myaddr, sc->sc_efuse.addr);

	/*
	 * SM power save disabled: mac80211 fills that in (SMPS off), and
	 * the field's 0 would mean static SM power save, which limits
	 * the AP to sending one spatial stream.
	 */
	ic->ic_htcaps = IEEE80211_HTCAP_LDPC | IEEE80211_HTCAP_SGI20 |
	    IEEE80211_HTCAP_CBW20_40 | IEEE80211_HTCAP_DSSSCCK40 |
	    IEEE80211_HTCAP_SGI40 | IEEE80211_HTCAP_TXSTBC | (1 << IEEE80211_HTCAP_RXSTBC_SHIFT) |
	    IEEE80211_HTCAP_AMSDU7935 |
	    (IEEE80211_HTCAP_SMPS_DIS << IEEE80211_HTCAP_SMPS_SHIFT);
	ic->ic_htxcaps = 0;
	ic->ic_txbfcaps = 0;
	ic->ic_aselcaps = 0;
	/* IEEE80211_HT_MAX_AMPDU_64K, IEEE80211_HT_MPDU_DENSITY_NONE */
	ic->ic_ampdu_params = IEEE80211_AMPDU_PARAM_SS_NONE | 0x3;
	for (i = 0; i < sc->sc_rx_nss; i++)
		ic->ic_sup_mcs[i] = 0xff;
	ic->ic_max_rxrate = ht_highest[sc->sc_rx_nss - 1];
	ic->ic_tx_mcs_set = IEEE80211_TX_MCS_SET_DEFINED;

	ic->ic_vhtcaps = IEEE80211_VHTCAP_MAX_MPDU_LENGTH_11454 |
	    IEEE80211_VHTCAP_SGI80 |
	    (1 << IEEE80211_VHTCAP_RX_STBC_SS_SHIFT) |
	    IEEE80211_VHTCAP_HTC_VHT | IEEE80211_VHTCAP_MAX_AMPDU_LEN_MASK |
	    IEEE80211_VHTCAP_TX_STBC | IEEE80211_VHTCAP_RX_LDPC |
	    IEEE80211_VHTCAP_MU_BEAMFORMEE | IEEE80211_VHTCAP_SU_BEAMFORMEE |
	    (3 << IEEE80211_VHTCAP_BEAMFORMEE_STS_SHIFT);
	ic->ic_vht_rxmcs = ic->ic_vht_txmcs = 0;
	for (i = 1; i <= IEEE80211_VHT_NUM_SS; i++) {
		ic->ic_vht_txmcs |= (i <= sc->sc_tx_nss ?
		    IEEE80211_VHT_MCS_0_9 : IEEE80211_VHT_MCS_SS_NOT_SUPP) <<
		    IEEE80211_VHT_MCS_FOR_SS_SHIFT(i);
		ic->ic_vht_rxmcs |= (i <= sc->sc_rx_nss ?
		    IEEE80211_VHT_MCS_0_9 : IEEE80211_VHT_MCS_SS_NOT_SUPP) <<
		    IEEE80211_VHT_MCS_FOR_SS_SHIFT(i);
	}
	ic->ic_vht_rx_max_lgi_mbit_s = vht_highest_bw80[sc->sc_rx_nss - 1];
	ic->ic_vht_tx_max_lgi_mbit_s = vht_highest_bw80[sc->sc_tx_nss - 1];

	rtwb_init_he_cap(sc);

	ic->ic_sup_rates[IEEE80211_MODE_11A] = ieee80211_std_rateset_11a;
	ic->ic_sup_rates[IEEE80211_MODE_11B] = ieee80211_std_rateset_11b;
	ic->ic_sup_rates[IEEE80211_MODE_11G] = ieee80211_std_rateset_11g;

	rtwb_regd_setup_channels(sc);

	ifp->if_softc = sc;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_ioctl = rtwb_ioctl;
	ifp->if_start = rtwb_start;
	ifp->if_watchdog = rtwb_watchdog;
	memcpy(ifp->if_xname, DEVNAME(sc), IFNAMSIZ);

	if_attach(ifp);
	ieee80211_ifattach(ifp);
	rtwb_rx_attach(sc);
	sc->sc_newstate = ic->ic_newstate;
	ic->ic_newstate = rtwb_newstate;
	sc->sc_recv_mgmt = ic->ic_recv_mgmt;
	ic->ic_recv_mgmt = rtwb_recv_mgmt;
	ic->ic_updateedca = rtwb_updateedca;
	ic->ic_updateslot = rtwb_updateslot;
	ic->ic_updatechan = rtwb_updatechan;
	ic->ic_ampdu_rx_start = rtwb_ampdu_rx_start;
	ic->ic_ampdu_rx_stop = rtwb_ampdu_rx_stop;
	ic->ic_ampdu_tx_start = rtwb_ampdu_tx_start;
	ic->ic_ampdu_tx_stop = rtwb_ampdu_tx_stop;
	ic->ic_set_key = rtwb_set_key;
	ic->ic_delete_key = rtwb_delete_key;
	ieee80211_media_init(ifp, rtwb_media_change, ieee80211_media_status);
	sc->sc_flags |= RTWB_F_ATTACHED;
}

/*
 * net80211's management timer: authentication and association time out
 * into SCAN, as do directed probes after beacon loss. mac80211 runs
 * these timers itself; rtw89 has no TX watchdog of its own.
 */
void
rtwb_watchdog(struct ifnet *ifp)
{
	ifp->if_timer = 0;
	ieee80211_watchdog(ifp);
}

int
rtwb_ioctl(struct ifnet *ifp, u_long cmd, caddr_t data)
{
	struct rtwb_softc *sc = ifp->if_softc;
	struct ieee80211com *ic = &sc->sc_ic;
	int s, error;

	error = rw_enter(&sc->sc_ioctl_rwl, RW_WRITE | RW_INTR);
	if (error)
		return error;
	s = splnet();

	switch (cmd) {
	case SIOCSIFADDR:
		ifp->if_flags |= IFF_UP;
		/* FALLTHROUGH */
	case SIOCSIFFLAGS:
		if (ifp->if_flags & IFF_UP) {
			if (!(ifp->if_flags & IFF_RUNNING))
				error = rtwb_init(ifp);
		} else {
			if (ifp->if_flags & IFF_RUNNING)
				rtwb_stop(ifp);
		}
		break;
	case SIOCS80211CHANNEL:
		/* A monitor-mode channel change only retunes. */
		error = ieee80211_ioctl(ifp, cmd, data);
		if (error == ENETRESET &&
		    ic->ic_opmode == IEEE80211_M_MONITOR &&
		    (ifp->if_flags & (IFF_UP | IFF_RUNNING)) ==
		    (IFF_UP | IFF_RUNNING)) {
			rtwb_set_ieee_channel(sc, ic->ic_ibss_chan);
			error = 0;
		}
		break;
	case SIOCS80211POWER:
		/* Power save changes take effect without a reset. */
		error = ieee80211_ioctl(ifp, cmd, data);
		if (error == ENETRESET) {
			if (ifp->if_flags & IFF_RUNNING)
				rtwb_recalc_lps(sc);
			error = 0;
		}
		break;
	default:
		error = ieee80211_ioctl(ifp, cmd, data);
	}

	if (error == ENETRESET) {
		error = 0;
		if ((ifp->if_flags & (IFF_UP | IFF_RUNNING)) ==
		    (IFF_UP | IFF_RUNNING)) {
			rtwb_stop(ifp);
			error = rtwb_init(ifp);
		}
	}

	splx(s);
	rw_exit(&sc->sc_ioctl_rwl);
	return error;
}

int
rtwb_media_change(struct ifnet *ifp)
{
	int error;

	error = ieee80211_media_change(ifp);
	if (error != ENETRESET)
		return error;

	/* Called from rtwb_ioctl(), with sc_ioctl_rwl held. */
	error = 0;
	if ((ifp->if_flags & (IFF_UP | IFF_RUNNING)) ==
	    (IFF_UP | IFF_RUNNING)) {
		rtwb_stop(ifp);
		error = rtwb_init(ifp);
	}
	return error;
}

/*
 * Tune to a net80211 channel at 20 MHz: what mac80211 asks rtw89 for
 * when the channel of a monitor interface changes.
 */
void
rtwb_set_ieee_channel(struct rtwb_softc *sc, struct ieee80211_channel *c)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct rtwb_chan chan;
	uint8_t ch, band;

	ch = ieee80211_chan2ieee(ic, c);
	band = IEEE80211_IS_CHAN_2GHZ(c) ? RTW89_BAND_2G : RTW89_BAND_5G;
	rtwb_chan_create(&chan, ch, ch, band, RTW89_CHANNEL_WIDTH_20);
#ifdef RTWB_DEBUG
	if (ic->ic_opmode == IEEE80211_M_MONITOR)
		rtwb_monitor_width(sc, &chan);
#endif
	rtwb_set_channel(sc, &chan);
	ic->ic_bss->ni_chan = c;
}

#ifdef RTWB_DEBUG
/*
 * Test hook for the wide channel paths, which mac80211 reaches with
 * `iw set channel N HT40+' or `iw set freq F 80 C' in monitor mode and
 * net80211 has no request for: with link0, monitor mode tunes 40 MHz
 * channels (secondary channel above where that exists); with link1,
 * 80 MHz channels. The flags take effect at the next channel change.
 */
void
rtwb_monitor_width(struct rtwb_softc *sc, struct rtwb_chan *chan)
{
	struct ifnet *ifp = &sc->sc_ic.ic_if;
	uint8_t pri = chan->primary_channel, center;

	if ((ifp->if_flags & IFF_LINK1) && chan->band_type == RTW89_BAND_5G &&
	    pri >= 36 && pri <= 161 && (pri < 64 || pri >= 100)) {
		center = pri >= 149 ? 155 : (pri - 36) / 16 * 16 + 42;
		rtwb_chan_create(chan, center, pri, chan->band_type,
		    RTW89_CHANNEL_WIDTH_80);
	} else if (ifp->if_flags & IFF_LINK0) {
		if (chan->band_type == RTW89_BAND_2G)
			center = pri <= 9 ? pri + 2 : pri - 2;
		else
			center = (pri / 4) % 2 ? pri + 2 : pri - 2;
		rtwb_chan_create(chan, center, pri, chan->band_type,
		    RTW89_CHANNEL_WIDTH_40);
	}
}
#endif

/* All 20 MHz channels of [lo, hi] (IEEE numbers) are enabled for width. */
static int
rtwb_chans_usable(struct ieee80211com *ic, u_int lo, u_int hi, int width)
{
	struct ieee80211_channel *c;
	u_int ch;

	if (lo < 1 || hi > IEEE80211_CHAN_MAX)
		return 0;
	for (ch = lo; ch <= hi; ch += 4) {
		c = &ic->ic_channels[ch];
		if (c->ic_flags == 0 ||
		    (width >= 40 && !IEEE80211_CHAN_40MHZ_ALLOWED(c)) ||
		    (width >= 80 && !IEEE80211_CHAN_80MHZ_ALLOWED(c)))
			return 0;
	}
	return 1;
}

/*
 * The BSS's channel as mac80211 chooses it (ieee80211_determine_chan_mode,
 * downgraded until cfg80211_chandef_usable): the AP's operating width
 * (HT and VHT Operation elements), as far as both sides support it and
 * the channel list allows it. mac80211 tunes it before authentication;
 * net80211 negotiates HT and VHT only on the association response, so
 * before that (negotiated 0) HT and VHT are expected wherever the AP
 * offers them and net80211 has them enabled, and rtwb_bss_assoc checks
 * the outcome.
 */
void
rtwb_bss_chan(struct rtwb_softc *sc, struct ieee80211_node *ni,
    int negotiated, struct rtwb_chan *chan)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_channel *c = ni->ni_chan;
	uint8_t pri, center, band, bw = RTW89_CHANNEL_WIDTH_20;
	uint8_t sco;
	int ht, vht;

	pri = center = ieee80211_chan2ieee(ic, c);
	band = IEEE80211_IS_CHAN_2GHZ(c) ? RTW89_BAND_2G : RTW89_BAND_5G;
	if (negotiated) {
		ht = (ni->ni_flags & IEEE80211_NODE_HT) != 0;
		vht = (ni->ni_flags & IEEE80211_NODE_VHT) != 0;
	} else {
		ht = (ic->ic_flags & IEEE80211_F_HTON) &&
		    ieee80211_node_supports_ht(ni);
		vht = ht && (ic->ic_flags & IEEE80211_F_VHTON) &&
		    IEEE80211_IS_CHAN_5GHZ(c) &&
		    ieee80211_node_supports_vht(ni);
	}

	sco = ni->ni_htop0 & IEEE80211_HTOP0_SCO_MASK;
	if (ht && IEEE80211_CHAN_40MHZ_ALLOWED(c) &&
	    ieee80211_node_supports_ht_chan40(ni) &&
	    (sco == IEEE80211_HTOP0_SCO_SCA || sco == IEEE80211_HTOP0_SCO_SCB)) {
		center = sco == IEEE80211_HTOP0_SCO_SCA ? pri + 2 : pri - 2;
		if (rtwb_chans_usable(ic, center - 2, center + 2, 40))
			bw = RTW89_CHANNEL_WIDTH_40;
		else
			center = pri;
	}
	if (bw == RTW89_CHANNEL_WIDTH_40 && vht &&
	    IEEE80211_CHAN_80MHZ_ALLOWED(c) &&
	    ieee80211_node_supports_vht_chan80(ni)) {
		uint8_t c80 = ni->ni_vht_chan_center_freq_idx0;

		/* The primary channel must be one of the four. */
		if ((pri + 2 == c80 || pri + 6 == c80 || pri == c80 + 2 ||
		    pri == c80 + 6) &&
		    rtwb_chans_usable(ic, c80 - 6, c80 + 6, 80)) {
			center = c80;
			bw = RTW89_CHANNEL_WIDTH_80;
		}
	}

	rtwb_chan_create(chan, center, pri, band, bw);
}

/*
 * The AP changed its HT operating width (net80211 compares each beacon's
 * HT Operation element): mac80211 retunes the channel context (rtw89
 * chanctx_ops_change: rtw89_set_channel) and updates the station's
 * bandwidth for rate adaptation (IEEE80211_RC_BW_CHANGED).
 */
void
rtwb_updatechan(struct ieee80211com *ic)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;

	task_add(sc->sc_taskq, &sc->sc_chan_task);
}

void
rtwb_chan_task(void *arg)
{
	struct rtwb_softc *sc = arg;
	struct ieee80211com *ic = &sc->sc_ic;

	rw_enter_write(&sc->sc_ioctl_rwl);
	if ((ic->ic_if.if_flags & IFF_RUNNING) &&
	    ic->ic_opmode == IEEE80211_M_STA &&
	    ic->ic_state == IEEE80211_S_RUN) {
		rtwb_leave_ps_mode(sc);	/* rtw89_ops_change_chanctx */
		if (rtwb_bss_rechan(sc))
			rtwb_phy_ra_bw_changed(sc);
	}
	rw_exit_write(&sc->sc_ioctl_rwl);
}

/* Retune if the BSS's channel changed; return whether it did. */
int
rtwb_bss_rechan(struct rtwb_softc *sc)
{
	struct rtwb_chan chan;

	rtwb_bss_chan(sc, sc->sc_ic.ic_bss, 1, &chan);
	if (chan.channel == sc->sc_chan.channel &&
	    chan.band_width == sc->sc_chan.band_width)
		return 0;
	DPRINTF(("%s: BSS channel %u: center %u, bandwidth %u\n",
	    DEVNAME(sc), chan.primary_channel, chan.channel,
	    chan.band_width));
	rtwb_set_channel(sc, &chan);
	return 1;
}

/*
 * Bring the interface up: start the chip (rtw89_ops_start), then add the
 * interface's firmware role (rtw89_ops_add_interface). A monitor
 * interface is tuned to its channel and goes to RUN. A station gets its
 * RX filter (mac80211's ieee80211_configure_filter), the channel without
 * a channel context, as on leaving idle power save before a scan
 * (rtw89_leave_ips), and starts scanning.
 */
int
rtwb_init(struct ifnet *ifp)
{
	struct rtwb_softc *sc = ifp->if_softc;
	struct ieee80211com *ic = &sc->sc_ic;
	int error;

	rw_assert_wrlock(&sc->sc_ioctl_rwl);

	/* Suspending: rtwb_activate starts the interface at WAKEUP. */
	if (sc->sc_flags & RTWB_F_SUSPENDED)
		return 0;

	/*
	 * Deviation from rtw89: no SAR caps, no start. This laptop's ACPI
	 * caps the TX power below the regulatory limits and Linux applies
	 * those caps; without them the chip would transmit louder than
	 * under Linux (rtwb_sar_init).
	 */
	if (sc->sc_sar == NULL) {
		printf("%s: not starting without ACPI SAR limits\n",
		    DEVNAME(sc));
		return ENXIO;
	}

	if ((error = rtwb_core_start(sc)) != 0) {
		printf("%s: could not start (%d)\n", DEVNAME(sc), error);
		return error;
	}

	/* __rtw89_ops_add_iface_link */
	if ((error = rtwb_mac_add_vif(sc)) != 0) {
		printf("%s: could not add interface (%d)\n", DEVNAME(sc),
		    error);
		rtwb_core_stop(sc);
		return error;
	}
	rtwb_coex_ntfy_role_info(sc, BTC_ROLE_START);
	sc->sc_pure_mon_vif = ic->ic_opmode == IEEE80211_M_MONITOR;

	ifq_clr_oactive(&ifp->if_snd);
	ifp->if_flags |= IFF_RUNNING;

	if (ic->ic_opmode == IEEE80211_M_MONITOR) {
		/*
		 * The order in which mac80211 opens a monitor interface:
		 * the channel is programmed before IEEE80211_CONF_MONITOR
		 * is set, then come the RX filter and rtw89_ops_config's
		 * IEEE80211_CONF_CHANGE_MONITOR.
		 */
		rtwb_set_ieee_channel(sc, ic->ic_ibss_chan);
		sc->sc_conf_monitor = 1;
		rtwb_mac_configure_filter(sc);
		rtwb_dm_physts_parsing_init(sc);
		ieee80211_new_state(ic, IEEE80211_S_RUN, -1);
	} else {
		/* ieee80211_do_open: no QoS yet, long slot, no channel */
		rtwb_set_wmm_default(sc, 0, 0, 0);
		rtwb_mac_configure_filter(sc);
		rtwb_set_default_channel(sc);
		ieee80211_begin_scan(ifp);
	}
	return 0;
}

static void
rtwb_leave_deauth_done(struct ieee80211com *ic, struct ieee80211_node *ni)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;

	sc->sc_deauth_sent = 1;
	wakeup(&sc->sc_deauth_sent);
}

/*
 * Tell the AP we leave before the chip goes down, as mac80211 does on
 * disconnect (a deauth, then the queue flush): wait, up to 500 ms, until
 * the deauth and the frames before it are done with, which is when
 * nothing holds the BSS node any more (iwx_mfp_leave). With management
 * frame protection the deauth is protected and the AP drops its security
 * association; without it, the AP keeps it and answers our next
 * association with an SA Query, then a deauth.
 */
static void
rtwb_leave_deauth(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_node *ni = ic->ic_bss;

	ic->ic_xflags |= IEEE80211_F_TX_MGMT_ONLY;	/* cleared by INIT */
	rtwb_leave_ps_mode(sc);
	sc->sc_deauth_sent = 0;
	ni->ni_unref_cb = rtwb_leave_deauth_done;
	if (IEEE80211_SEND_MGMT(ic, ni, IEEE80211_FC0_SUBTYPE_DEAUTH,
	    IEEE80211_REASON_AUTH_LEAVE) != 0) {
		ni->ni_unref_cb = NULL;
		return;
	}
	while (!sc->sc_deauth_sent) {
		if (tsleep_nsec(&sc->sc_deauth_sent, 0, "rtwblv",
		    MSEC_TO_NSEC(500)) == EWOULDBLOCK) {
			ni->ni_unref_cb = NULL;
			break;
		}
	}
}

/* Bring the interface down: stop the chip (rtw89_ops_stop). */
void
rtwb_stop(struct ifnet *ifp)
{
	struct rtwb_softc *sc = ifp->if_softc;
	struct ieee80211com *ic = &sc->sc_ic;
	int s = splnet();

	rw_assert_wrlock(&sc->sc_ioctl_rwl);

	if (ic->ic_opmode == IEEE80211_M_STA && ic->ic_state == IEEE80211_S_RUN)
		rtwb_leave_deauth(sc);
	ifp->if_flags &= ~IFF_RUNNING;
	ifq_clr_oactive(&ifp->if_snd);
	task_del(sc->sc_taskq, &sc->sc_newstate_task);
	task_del(sc->sc_taskq, &sc->sc_conf_tx_task);
	task_del(sc->sc_taskq, &sc->sc_ba_task);
	task_del(sc->sc_taskq, &sc->sc_chan_task);
	sc->sc_ba_start_tidmask = sc->sc_ba_stop_tidmask = 0;
	sc->sc_txba_start_tidmask = sc->sc_txba_stop_tidmask = 0;
	/* ieee80211_do_stop cancels a scan (rtw89_ops_cancel_hw_scan). */
	rtwb_scan_cancel_hw_scan(sc);
	if (ic->ic_opmode == IEEE80211_M_STA &&
	    ic->ic_state >= IEEE80211_S_AUTH)
		rtwb_bss_leave(sc, ic->ic_state);
	sc->sc_newstate(ic, IEEE80211_S_INIT, -1);

	/* rtw89_ops_remove_interface, then rtw89_ops_stop */
	sc->sc_conf_monitor = 0;
	sc->sc_pure_mon_vif = 0;
	rtwb_coex_ntfy_role_info(sc, BTC_ROLE_STOP);
	rtwb_mac_remove_vif(sc);
	rtwb_core_stop(sc);
	rtwb_cam_reset_keys(sc, 0, 0);
	rtwb_cam_reset_keys(sc, 1, 0);
	rtwb_rx_reset(sc);
	splx(s);
}

/*
 * net80211 state changes. A station's take the firmware, which sleeps,
 * so rtwb_newstate_task carries them out, as iwx does. In monitor mode
 * only INIT and RUN occur, and they need nothing of the chip.
 */
int
rtwb_newstate(struct ieee80211com *ic, enum ieee80211_state nstate, int arg)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;

	if (ic->ic_opmode == IEEE80211_M_MONITOR)
		return sc->sc_newstate(ic, nstate, arg);

	if (ic->ic_state == IEEE80211_S_RUN) {
		task_del(sc->sc_taskq, &sc->sc_conf_tx_task);
		task_del(sc->sc_taskq, &sc->sc_ba_task);
		task_del(sc->sc_taskq, &sc->sc_chan_task);
		sc->sc_ba_start_tidmask = sc->sc_ba_stop_tidmask = 0;
		sc->sc_txba_start_tidmask = sc->sc_txba_stop_tidmask = 0;
	}
	sc->sc_ns_nstate = nstate;
	sc->sc_ns_arg = arg;
	task_add(sc->sc_taskq, &sc->sc_newstate_task);
	return 0;
}

/*
 * A station's state change. Leaving a state undoes the connection as
 * far as it got; SCAN is a firmware scan.
 */
void
rtwb_newstate_task(void *arg)
{
	struct rtwb_softc *sc = arg;
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	enum ieee80211_state nstate, ostate;
	int s;

	rw_enter_write(&sc->sc_ioctl_rwl);
	s = splnet();
	if (!(ifp->if_flags & IFF_RUNNING))
		goto out;
	nstate = sc->sc_ns_nstate;
	ostate = ic->ic_state;

	rtwb_leave_ps_mode(sc);	/* rtw89_ops_sta_state, _bss_info_changed */
	if (nstate <= ostate && ostate >= IEEE80211_S_AUTH)
		rtwb_bss_leave(sc, ostate);

	switch (nstate) {
	case IEEE80211_S_SCAN:
		rtwb_scan(sc);
		goto out;
	case IEEE80211_S_AUTH:
		rtwb_bss_join(sc);
		break;
	case IEEE80211_S_RUN:
		rtwb_bss_assoc(sc);
		break;
	default:
		break;
	}
	sc->sc_newstate(ic, nstate, sc->sc_ns_arg);
	if (nstate == IEEE80211_S_RUN)
		rtwb_recalc_lps(sc);	/* BSS_CHANGED_PS */
out:
	splx(s);
	rw_exit_write(&sc->sc_ioctl_rwl);
}

/*
 * Enter SCAN, as iwx_scan does: net80211's own SCAN state handling would
 * scan in software. The scan reports its end with ieee80211_end_scan
 * (rtwb_scan_complete), which either chooses a BSS or asks for the next
 * scan.
 */
void
rtwb_scan(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	int error;

	if (sc->sc_scan.scanning)
		return;

	if ((error = rtwb_scan_hw_scan(sc)) != 0) {
		printf("%s: could not initiate scan (%d)\n", DEVNAME(sc),
		    error);
		return;
	}

	/*
	 * The current mode might have been fixed during association.
	 * Ensure all channels get scanned.
	 */
	if (IFM_MODE(ic->ic_media.ifm_cur->ifm_media) == IFM_AUTO)
		ieee80211_setmode(ic, IEEE80211_MODE_AUTO);

	if (ifp->if_flags & IFF_DEBUG)
		printf("%s: %s -> %s\n", ifp->if_xname,
		    ieee80211_state_name[ic->ic_state],
		    ieee80211_state_name[IEEE80211_S_SCAN]);
	ieee80211_set_link_state(ic, LINK_STATE_DOWN);
	ieee80211_node_cleanup(ic, ic->ic_bss);
	ic->ic_state = IEEE80211_S_SCAN;
}

/*
 * mac80211 connects with HE only to an AP that advertises it
 * (ieee80211_determine_chan_mode) and only then sends HE capabilities in
 * the association request; net80211 sends them on any HE channel, and an
 * AP without HE may refuse such a request (status 10). So for such an AP
 * HE is off (IEEE80211_F_HEON) until the connection ends, then back on
 * if the media mode still allows it (as ieee80211_media_change sets it).
 */
static void
rtwb_bss_he_select(struct rtwb_softc *sc, struct ieee80211_node *ni)
{
	struct ieee80211com *ic = &sc->sc_ic;

	if ((ic->ic_flags & IEEE80211_F_HEON) &&
	    !ieee80211_node_supports_he(ni)) {
		ic->ic_flags &= ~IEEE80211_F_HEON;
		sc->sc_he_off = 1;
	}
}

static void
rtwb_bss_he_restore(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	uint64_t mode = IFM_MODE(ic->ic_media.ifm_cur->ifm_media);

	if (!sc->sc_he_off)
		return;
	sc->sc_he_off = 0;
	if (mode == IFM_AUTO || mode == IFM_IEEE80211_11AX)
		ic->ic_flags |= IEEE80211_F_HEON;
}

/*
 * Joining the chosen BSS (net80211 AUTH), what mac80211 has rtw89 do
 * before the authentication frame goes out: the channel context gets
 * the BSS channel (rtw89_set_channel; rtwb_bss_chan), the BSSID
 * changes (rtw89_ops_link_info_changed, BSS_CHANGED_BSSID) and the AP
 * becomes a station (rtw89_ops_sta_add: rtw89_init_sta,
 * rtw89_core_sta_link_add). rtw89_reg_6ghz_recalc changes nothing
 * without 6 GHz.
 */
void
rtwb_bss_join(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_node *ni = ic->ic_bss;
	struct rtwb_vif *vif = &sc->sc_vif;
	struct rtwb_sta *sta = &sc->sc_sta;
	struct rtwb_chan chan;

	rtwb_bss_chan(sc, ni, 0, &chan);
	rtwb_set_channel(sc, &chan);
	/* the band's HE capabilities, for the association request */
	ic->ic_he_phy_cap[0] = rtwb_he_phy_cap0(chan.band_type);
	ic->ic_he_phy_cap[8] = rtwb_he_phy_cap8(chan.band_type);
	rtwb_bss_he_select(sc, ni);

	IEEE80211_ADDR_COPY(vif->bssid, ni->ni_bssid);
	IEEE80211_ADDR_COPY(vif->bssid_cam.bssid, vif->bssid);
	rtwb_fw_h2c_cam(sc);
	vif->beacon_int = ni->ni_intval;

	memset(sta, 0, sizeof(*sta));
	sta->mac_id = vif->mac_id;	/* rtw89_vif_get_main_macid */
	sta->mu_edca_count = -1;
	sta->added = 1;
	rtwb_coex_ntfy_role_info(sc, BTC_ROLE_MSTS_STA_CONN_START);
	rtwb_rfk_channel(sc);
	rtwb_dm_dig_suspend(sc);
}

/*
 * A peer's RX MCS map (VHT or HE: 2 bits per spatial stream, 3 for none)
 * limited to what we transmit, as mac80211 intersects them
 * (ieee80211_vht_cap_ie_to_sta_vht_cap, ieee80211_he_mcs_intersection);
 * *nss is the number of spatial streams left.
 */
static uint16_t
rtwb_mcs_map_intersect(uint16_t own_tx, uint16_t peer_rx, int *nss)
{
	uint16_t map = 0, own, peer;
	int i;

	*nss = 0;
	for (i = 0; i < 8; i++) {
		own = (own_tx >> (2 * i)) & 0x3;
		peer = (peer_rx >> (2 * i)) & 0x3;
		if (peer != 0x3) {
			if (own == 0x3)
				peer = 0x3;
			else if (own < peer)
				peer = own;
		}
		if (peer != 0x3)
			*nss = i + 1;
		map |= peer << (2 * i);
	}
	return map;
}

/*
 * The AP's capabilities as mac80211 keeps them for the station, in
 * common with ours (ieee80211_ht_cap_ie_to_sta_ht_cap,
 * ieee80211_vht_cap_ie_to_sta_vht_cap, ieee80211_he_cap_ie_to_sta_he_cap,
 * ieee80211_sta_nss_capability), for the HT, VHT and HE net80211
 * negotiated. Of the VHT capabilities only those rtwb reads are kept;
 * the HE capabilities are the AP's own, as in mac80211, but for the
 * 160 and 80+80 MHz widths that we lack. The AP's PPE thresholds come
 * from the association response (rtwb_recv_mgmt).
 */
void
rtwb_sta_set_caps(struct rtwb_softc *sc, struct ieee80211_node *ni)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct rtwb_sta *sta = &sc->sc_sta;
	uint32_t own;
	int i, ht_nss = 0, vht_nss = 0, he_nss = 0;

	sta->supp_rates = rtwb_rate_bitmap(ic, ni, 0);

	sta->ht = (ni->ni_flags & IEEE80211_NODE_HT) != 0;
	if (sta->ht) {
		own = ic->ic_htcaps;
		sta->ht_cap = ni->ni_htcaps & (own |
		    ~(IEEE80211_HTCAP_LDPC | IEEE80211_HTCAP_CBW20_40 |
		    IEEE80211_HTCAP_GF | IEEE80211_HTCAP_SGI20 |
		    IEEE80211_HTCAP_SGI40 | IEEE80211_HTCAP_DSSSCCK40));
		if (!(own & IEEE80211_HTCAP_TXSTBC))
			sta->ht_cap &= ~IEEE80211_HTCAP_RXSTBC_MASK;
		if (!(own & IEEE80211_HTCAP_RXSTBC_MASK))
			sta->ht_cap &= ~IEEE80211_HTCAP_TXSTBC;
		for (i = 0; i < nitems(sta->ht_rx_mask); i++) {
			sta->ht_rx_mask[i] = ic->ic_sup_mcs[i] & ni->ni_rxmcs[i];
			if (sta->ht_rx_mask[i])
				ht_nss++;
		}
	}

	sta->vht = (ni->ni_flags & IEEE80211_NODE_VHT) != 0;
	if (sta->vht) {
		own = ic->ic_vhtcaps;
		sta->vht_cap = ni->ni_vhtcaps & (IEEE80211_VHTCAP_RX_LDPC |
		    (own & IEEE80211_VHTCAP_SGI80));
		if (own & IEEE80211_VHTCAP_SU_BEAMFORMEE)
			sta->vht_cap |= ni->ni_vhtcaps &
			    (IEEE80211_VHTCAP_SU_BEAMFORMER |
			    IEEE80211_VHTCAP_NUM_STS_MASK);
		if (own & IEEE80211_VHTCAP_MU_BEAMFORMEE)
			sta->vht_cap |= ni->ni_vhtcaps &
			    IEEE80211_VHTCAP_MU_BEAMFORMER;
		if (own & IEEE80211_VHTCAP_TX_STBC)
			sta->vht_cap |= ni->ni_vhtcaps &
			    IEEE80211_VHTCAP_RX_STBC_SS_MASK;

		sta->vht_rx_mcs_map = rtwb_mcs_map_intersect(ic->ic_vht_txmcs,
		    ni->ni_vht_rxmcs, &vht_nss);
		/* An all-unsupported map (AR9462) disables VHT. */
		if (sta->vht_rx_mcs_map == 0xffff) {
			sta->vht = 0;
			vht_nss = 0;
		}
	}

	/*
	 * agg.max_amsdu_len (ieee80211_vht_cap_ie_to_sta_vht_cap,
	 * ieee80211_ht_cap_ie_to_sta_ht_cap): the largest MPDU the AP takes.
	 */
	if (sta->vht)
		switch (ni->ni_vhtcaps & IEEE80211_VHTCAP_MAX_MPDU_LENGTH_MASK) {
		case IEEE80211_VHTCAP_MAX_MPDU_LENGTH_11454:
			sta->max_amsdu_len = 11454;
			break;
		case IEEE80211_VHTCAP_MAX_MPDU_LENGTH_7991:
			sta->max_amsdu_len = 7991;
			break;
		default:
			sta->max_amsdu_len = 3895;
			break;
		}
	else if (sta->ht)
		sta->max_amsdu_len = (ni->ni_htcaps & IEEE80211_HTCAP_AMSDU7935) ?
		    7935 : 3839;
	else
		sta->max_amsdu_len = 0;

	sta->he = (ni->ni_flags & IEEE80211_NODE_HE) != 0;
	if (sta->he) {
		memcpy(sta->he_phy_cap, ni->ni_he_phy_cap,
		    sizeof(sta->he_phy_cap));
		sta->he_phy_cap[0] &= ~(IEEE80211_HE_PHYCAP0_CHAN_WIDTH_160_IN_5G |
		    IEEE80211_HE_PHYCAP0_CHAN_WIDTH_8080_IN_5G);
		sta->he_rx_mcs_80 = rtwb_mcs_map_intersect(ic->ic_he_txmcs_80,
		    ni->ni_he_rxmcs_80, &he_nss);
	}

	sta->rx_nss = MAX(1, MAX(MAX(ht_nss, vht_nss), he_nss));
}

/*
 * rtw89_core_get_no_ul_ofdma_htc: the 8852B (dis_2g_40m_ul_ofdma) sends
 * an Operating Mode A-Control instead of the CAS one when on 40 MHz in
 * the 2.4 GHz band, which turns UL OFDMA off. Zero: the CAS default.
 */
static uint32_t
rtwb_core_get_no_ul_ofdma_htc(struct rtwb_softc *sc)
{
	const struct rtwb_chan *chan = &sc->sc_chan;

	if (chan->band_type != RTW89_BAND_2G ||
	    chan->band_width != RTW89_CHANNEL_WIDTH_40)
		return 0;
	return htole32(
	    FIELD_PREP(RTW89_HTC_MASK_VARIANT, RTW89_HTC_VARIANT_HE) |
	    FIELD_PREP(RTW89_HTC_MASK_CTL_ID, RTW89_HTC_VARIANT_HE_CID_OM) |
	    FIELD_PREP(RTW89_HTC_MASK_HTC_OM_RX_NSS, sc->sc_rx_nss - 1) |
	    FIELD_PREP(RTW89_HTC_MASK_HTC_OM_CH_WIDTH,
	    HTC_OM_CHANNEL_WIDTH_40) |
	    FIELD_PREP(RTW89_HTC_MASK_HTC_OM_UL_MU_DIS, 1) |
	    FIELD_PREP(RTW89_HTC_MASK_HTC_OM_TX_NSTS, sc->sc_tx_nss - 1));
}

/*
 * rtw89_core_sta_link_assoc for the AP. As in rtw89, the first rate
 * adaptation parameters go out before er_cap is known, so they have the
 * extended range only from the next update.
 */
int
rtwb_core_sta_link_assoc(struct rtwb_softc *sc, struct ieee80211_node *ni)
{
	struct rtwb_sta *sta = &sc->sc_sta;
	uint32_t he_oper;
	int error;

	if ((error = rtwb_fw_h2c_assoc_cmac_tbl(sc)) != 0 ||
	    (error = rtwb_fw_h2c_join_info(sc, 0)) != 0 ||
	    (error = rtwb_fw_h2c_cam(sc)) != 0)	/* aid, mac_id, net_type */
		return error;

	rtwb_phy_ra_assoc(sc);
	rtwb_mac_bf_assoc(sc);
	rtwb_mac_bf_monitor_calc(sc, 0);
	/* rtw89_sta_link_can_er */
	he_oper = ni->ni_he_oper_params[0] | ni->ni_he_oper_params[1] << 8 |
	    ni->ni_he_oper_params[2] << 16 |
	    (uint32_t)ni->ni_he_oper_params[3] << 24;
	sta->er_cap = sta->he && !(he_oper & RTWB_HE_OPER_ER_SU_DISABLE);
	rtwb_coex_ntfy_role_info(sc, BTC_ROLE_MSTS_STA_CONN_END);
	sta->htc_template = rtwb_core_get_no_ul_ofdma_htc(sc);
	rtwb_dm_ul_tb_assoc(sc);
	if ((error = rtwb_fw_h2c_general_pkt(sc, ni)) != 0)
		return error;
	rtwb_fw_h2c_set_bcn_fltr_cfg(sc, 1);
	rtwb_dm_dig_resume(sc, 0);
	sc->sc_sta.assoc = 1;
	return 0;
}

/*
 * Associated (net80211 RUN): mac80211's BSS_CHANGED_ASSOC, for which
 * rtw89 sets up the station (rtw89_station_mode_sta_assoc) and the port
 * (__rtw89_ops_bss_link_assoc). Not ported from the latter:
 * rtw89_mac_set_he_obss_narrow_bw_ru, which on radar channels keeps us
 * from 26-tone RUs when an overlapping BSS does not tolerate them, and
 * rtw89_mac_set_he_tb, which is for later chips.
 */
void
rtwb_bss_assoc(struct rtwb_softc *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_node *ni = ic->ic_bss;
	struct rtwb_vif *vif = &sc->sc_vif;
	int error;

	rtwb_sta_set_caps(sc, ni);
	rtwb_bss_rechan(sc);	/* as negotiated; rtwb_bss_join expected */
	vif->aid = ni->ni_associd & 0x7ff;	/* as mac80211 keeps it */
	vif->dtim_period = ni->ni_dtimperiod;
	/* bss_conf->he_bss_color, from the HE Operation element */
	vif->bss_color = sc->sc_sta.he ? ni->ni_he_oper_params[3] &
	    (RTWB_HE_OPER_BSS_COLOR_MASK >> RTWB_HE_OPER_BSS_COLOR_SHIFT) : 0;

	rtwb_mac_vif_type_mapping(sc, 1);
	if ((error = rtwb_core_sta_link_assoc(sc, ni)) != 0)
		printf("%s: could not set up station (%d)\n", DEVNAME(sc),
		    error);
	rtwb_phy_set_bss_color(sc);
	rtwb_phy_cfg_txpwr_ul_tb_offset(sc);
	rtwb_mac_port_update(sc);

	/* cfg80211's connect result: the regulatory hint, from the BSS */
	sc->sc_bss_country_done = 0;
	sc->sc_have_beacon = 0;
}

/*
 * Undo a connection from net80211 state ostate (AUTH: authenticating;
 * ASSOC: authenticated, associating; RUN), as mac80211 does when it
 * disconnects: flush the station's frames (rtw89_ops_flush with drop),
 * end its Block Ack sessions (IEEE80211_AMPDU_RX_STOP, _TX_STOP_FLUSH),
 * take it down from associated (rtw89_core_sta_link_disassoc),
 * authenticated
 * (rtw89_core_sta_link_disconnect) and existing
 * (rtw89_core_sta_link_remove), then clear the BSSID.
 *
 * Unlike rtw89, which then has mac80211 power the chip off (idle power
 * save), rtwb keeps the chip running with the port as rtw89 leaves it.
 */
void
rtwb_bss_leave(struct rtwb_softc *sc, enum ieee80211_state ostate)
{
	struct rtwb_vif *vif = &sc->sc_vif;
	struct rtwb_sta *sta = &sc->sc_sta;
	int tid;

	if (ostate == IEEE80211_S_RUN) {
		/* rtw89_ops_flush; mac80211 clears vif->cfg.ps */
		sc->sc_lps_enabled = 0;
		rtwb_leave_lps(sc);
		rtwb_fw_pkt_drop_sta(sc);
		for (tid = 0; tid < IEEE80211_NUM_TID; tid++)
			rtwb_fw_h2c_ba_cam(sc, 0, tid, 0, 0);
		if (sta->ampdu_map != 0) {
			sta->ampdu_map = 0;
			rtwb_phy_ra_recalc_agg_limit(sc);
		}
		rtwb_fw_h2c_set_bcn_fltr_cfg(sc, 0);
		/* sta_info_destroy: the station's key (DISABLE_KEY) */
		rtwb_cam_reset_keys(sc, 0, 1);
		sta->assoc = 0;
	}
	if (ostate >= IEEE80211_S_ASSOC) {
		rtwb_mac_bf_monitor_calc(sc, 1);
		rtwb_mac_bf_disassoc(sc);
		rtwb_mac_vif_type_mapping(sc, 0);
		rtwb_fw_release_general_pkt_list(sc);
		rtwb_fw_h2c_assoc_cmac_tbl(sc);
		rtwb_fw_h2c_join_info(sc, 1);
		rtwb_fw_h2c_cam(sc);
	}
	rtwb_coex_ntfy_role_info(sc, BTC_ROLE_MSTS_STA_DIS_CONN);
	sta->added = 0;

	memset(vif->bssid, 0, sizeof(vif->bssid));
	IEEE80211_ADDR_COPY(vif->bssid_cam.bssid, vif->bssid);
	rtwb_fw_h2c_cam(sc);
	/* ieee80211_set_disassoc: then the vif's group keys */
	rtwb_cam_reset_keys(sc, 1, 1);

	if (ostate == IEEE80211_S_RUN) {
		/*
		 * ieee80211_set_disassoc: back to the defaults, after
		 * mac80211 has reset the slot time to long.
		 */
		rtwb_set_wmm_default(sc,
		    rtwb_bss_use_11b(sc, sc->sc_ic.ic_bss), 0, 0);

		/* cfg80211: disconnected */
		rtwb_regd_hint_disconnect(sc);
	}
	rtwb_bss_he_restore(sc);
}

/*
 * EDCA parameters (rtw89_ops_conf_tx) and the slot time
 * (BSS_CHANGED_ERP_SLOT) both lead to rtw89_conf_tx, which sends them to
 * the firmware. net80211 announces them while processing the
 * association response, before RUN, as mac80211 does.
 */
void
rtwb_updateedca(struct ieee80211com *ic)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;

	task_add(sc->sc_taskq, &sc->sc_conf_tx_task);
}

void
rtwb_updateslot(struct ieee80211com *ic)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;

	task_add(sc->sc_taskq, &sc->sc_conf_tx_task);
}

/* rtw89_aifsn_to_aifs: AIFS in microseconds */
static uint8_t
rtwb_aifsn_to_aifs(struct rtwb_softc *sc, uint8_t aifsn, int short_slot)
{
	uint8_t slot_time = short_slot ? 9 : 20;
	uint8_t sifs = sc->sc_chan.band_type == RTW89_BAND_2G ? 10 : 16;

	return aifsn * slot_time + sifs;
}

/*
 * ____rtw89_conf_tx_edca for one access category (net80211's EDCA_AC_*,
 * which is the firmware's numbering, ac_to_fw_idx): its EDCA parameters,
 * with ECW and TXOP limit in mac80211's units.
 */
void
rtwb_conf_tx_ac(struct rtwb_softc *sc, uint8_t ac, uint8_t aifsn,
    uint8_t ecwmin, uint8_t ecwmax, uint16_t txop, int short_slot)
{
	uint32_t val;

	val = FIELD_PREP(FW_EDCA_PARAM_TXOPLMT_MSK, txop) |
	    FIELD_PREP(FW_EDCA_PARAM_CWMAX_MSK, ecwmax) |
	    FIELD_PREP(FW_EDCA_PARAM_CWMIN_MSK, ecwmin) |
	    FIELD_PREP(FW_EDCA_PARAM_AIFS_MSK,
	    rtwb_aifsn_to_aifs(sc, aifsn, short_slot));
	rtwb_fw_h2c_set_edca(sc, ac, val);
}

/*
 * ____rtw89_conf_tx_mu_edca: the MU EDCA parameters of an HE AP for one
 * access category, which the hardware contends with for the MU EDCA
 * timer after a trigger-based uplink. mac80211 takes them on an HE
 * connection (rtwb_bss_he_select), known before RUN, when sta->he is not
 * set yet. As in rtw89, MU EDCA stays enabled once set, until the chip is
 * powered off.
 */
static void
rtwb_conf_tx_mu_edca(struct rtwb_softc *sc, uint8_t ac, int short_slot)
{
	static const uint32_t regs[EDCA_NUM_AC] = {
		[EDCA_AC_BE] = R_AX_MUEDCA_BE_PARAM_0,
		[EDCA_AC_BK] = R_AX_MUEDCA_BK_PARAM_0,
		[EDCA_AC_VI] = R_AX_MUEDCA_VI_PARAM_0,
		[EDCA_AC_VO] = R_AX_MUEDCA_VO_PARAM_0,
	};
	struct ieee80211com *ic = &sc->sc_ic;
	const struct rtwb_sta *sta = &sc->sc_sta;
	const uint8_t *rec = sta->mu_edca[ac];
	uint8_t aifsn = rec[0] & 0x0f;

	if (!(ic->ic_flags & IEEE80211_F_HEON) ||
	    !ieee80211_node_supports_he(ic->ic_bss) || sta->mu_edca_count < 0)
		return;
	rtwb_write32(sc, regs[ac],
	    FIELD_PREP(B_AX_MUEDCA_BE_PARAM_0_TIMER_MASK, rec[2] << 8) |
	    FIELD_PREP(B_AX_MUEDCA_BE_PARAM_0_CW_MASK, rec[1]) |
	    FIELD_PREP(B_AX_MUEDCA_BE_PARAM_0_AIFS_MASK,
	    aifsn ? rtwb_aifsn_to_aifs(sc, aifsn, short_slot) : 0));
	/* rtw89_mac_set_hw_muedca_ctrl */
	rtwb_write16_set(sc, R_AX_MUEDCA_EN,
	    B_AX_MUEDCA_EN_0 | B_AX_SET_MUEDCATIMER_TF_0);
}

/*
 * mac80211's ieee80211_set_wmm_default: the 802.11-2007 Table 7-37
 * defaults, the same for every access category (DCF) unless QoS is
 * enabled. In mac80211's access category order; the world regulatory
 * rules have no WMM limits.
 */
void
rtwb_set_wmm_default(struct rtwb_softc *sc, int use_11b, int enable_qos,
    int short_slot)
{
	uint8_t ecwmin = use_11b ? 5 : 4;	/* aCWmin 31 or 15 */
	uint8_t ecwmax = 10;			/* aCWmax 1023 */

	if (!enable_qos) {
		rtwb_conf_tx_ac(sc, EDCA_AC_VO, 2, ecwmin, ecwmax, 0,
		    short_slot);
		rtwb_conf_tx_ac(sc, EDCA_AC_VI, 2, ecwmin, ecwmax, 0,
		    short_slot);
		rtwb_conf_tx_ac(sc, EDCA_AC_BE, 2, ecwmin, ecwmax, 0,
		    short_slot);
		rtwb_conf_tx_ac(sc, EDCA_AC_BK, 2, ecwmin, ecwmax, 0,
		    short_slot);
		return;
	}
	rtwb_conf_tx_ac(sc, EDCA_AC_VO, 2, ecwmin - 2, ecwmin - 1,
	    use_11b ? 3264 / 32 : 1504 / 32, short_slot);
	rtwb_conf_tx_ac(sc, EDCA_AC_VI, 2, ecwmin - 1, ecwmin,
	    use_11b ? 6016 / 32 : 3008 / 32, short_slot);
	rtwb_conf_tx_ac(sc, EDCA_AC_BE, 3, ecwmin, ecwmax, 0, short_slot);
	rtwb_conf_tx_ac(sc, EDCA_AC_BK, 7, ecwmin, ecwmax, 0, short_slot);
}

/*
 * mac80211's use_11b: on 2 GHz, unless the BSS has a rate above
 * 11 Mbit/s (operating_11g_mode).
 */
int
rtwb_bss_use_11b(struct rtwb_softc *sc, struct ieee80211_node *ni)
{
	int i;

	if (sc->sc_chan.band_type != RTW89_BAND_2G)
		return 0;
	for (i = 0; i < ni->ni_rates.rs_nrates; i++)
		if ((ni->ni_rates.rs_rates[i] & IEEE80211_RATE_VAL) > 22)
			return 0;
	return 1;
}

/*
 * rtw89_conf_tx: the BSS's EDCA parameters, by mac80211's access
 * category order. Without them (no WMM), mac80211 uses its defaults
 * with QoS enabled (ieee80211_assoc_config_link).
 */
void
rtwb_conf_tx_task(void *arg)
{
	static const uint8_t acs[EDCA_NUM_AC] = {
		EDCA_AC_VO, EDCA_AC_VI, EDCA_AC_BE, EDCA_AC_BK
	};
	struct rtwb_softc *sc = arg;
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_node *ni = ic->ic_bss;
	const struct ieee80211_edca_ac_params *ac;
	int i, short_slot;

	rw_enter_write(&sc->sc_ioctl_rwl);
	if (!(ic->ic_if.if_flags & IFF_RUNNING) ||
	    ic->ic_opmode != IEEE80211_M_STA ||
	    ic->ic_state < IEEE80211_S_ASSOC)
		goto out;
	rtwb_leave_ps_mode(sc);	/* rtw89_ops_conf_tx */

	/*
	 * bss_conf->use_short_slot, which mac80211 always sets on 5 GHz
	 * (ieee80211_handle_bss_capability).
	 */
	if (sc->sc_chan.band_type == RTW89_BAND_2G)
		short_slot = (ic->ic_flags & IEEE80211_F_SHSLOT) != 0;
	else
		short_slot = 1;

	if (!(ni->ni_flags & IEEE80211_NODE_QOS)) {
		rtwb_set_wmm_default(sc, rtwb_bss_use_11b(sc, ni), 1,
		    short_slot);
		goto out;
	}
	for (i = 0; i < nitems(acs); i++) {
		ac = &ic->ic_edca_ac[acs[i]];
		rtwb_conf_tx_ac(sc, acs[i], ac->ac_aifsn, ac->ac_ecwmin,
		    ac->ac_ecwmax, ac->ac_txoplimit, short_slot);
		rtwb_conf_tx_mu_edca(sc, acs[i], short_slot);
	}
out:
	rw_exit_write(&sc->sc_ioctl_rwl);
}

/*
 * RX Block Ack sessions (rtw89_ops_ampdu_action, IEEE80211_AMPDU_RX_START
 * and _STOP): a BA CAM entry for the TID. net80211 reorders; the
 * agreement is accepted once the firmware has the entry, as mac80211
 * answers after the driver.
 */
int
rtwb_ampdu_rx_start(struct ieee80211com *ic, struct ieee80211_node *ni,
    uint8_t tid)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;
	struct ieee80211_rx_ba *ba = &ni->ni_rx_ba[tid];

	if (ic->ic_state != IEEE80211_S_RUN || ni != ic->ic_bss)
		return ENXIO;

	sc->sc_ba_ssn[tid] = ba->ba_winstart;
	sc->sc_ba_winsize[tid] = ba->ba_winsize;
	sc->sc_ba_stop_tidmask &= ~(1 << tid);
	sc->sc_ba_start_tidmask |= 1 << tid;
	task_add(sc->sc_taskq, &sc->sc_ba_task);
	return EBUSY;
}

void
rtwb_ampdu_rx_stop(struct ieee80211com *ic, struct ieee80211_node *ni,
    uint8_t tid)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;

	if (ic->ic_state != IEEE80211_S_RUN || ni != ic->ic_bss)
		return;

	sc->sc_ba_start_tidmask &= ~(1 << tid);
	sc->sc_ba_stop_tidmask |= 1 << tid;
	task_add(sc->sc_taskq, &sc->sc_ba_task);
}

/*
 * TX Block Ack sessions (rtw89_ops_ampdu_action, IEEE80211_AMPDU_TX_
 * OPERATIONAL and _STOP_*): the hardware aggregates a TID's QoS data
 * frames once its bit is set in ampdu_map (rtwb_tx.c), up to the window
 * size; rate adaptation gets the smallest window as its limit. net80211
 * keeps the window it requested (64) rather than the responder's buffer
 * size, so that is the window used. The agreement is confirmed once the
 * limit register is written, from the task.
 */
int
rtwb_ampdu_tx_start(struct ieee80211com *ic, struct ieee80211_node *ni,
    uint8_t tid)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;

	if (ic->ic_state != IEEE80211_S_RUN || ni != ic->ic_bss)
		return ENXIO;

	sc->sc_txba_stop_tidmask &= ~(1 << tid);
	sc->sc_txba_start_tidmask |= 1 << tid;
	task_add(sc->sc_taskq, &sc->sc_ba_task);
	return EBUSY;
}

void
rtwb_ampdu_tx_stop(struct ieee80211com *ic, struct ieee80211_node *ni,
    uint8_t tid)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;

	if (ic->ic_state != IEEE80211_S_RUN || ni != ic->ic_bss)
		return;

	/* Frames queued from now on are not aggregated. */
	sc->sc_sta.ampdu_map &= ~(1 << tid);
	sc->sc_txba_start_tidmask &= ~(1 << tid);
	sc->sc_txba_stop_tidmask |= 1 << tid;
	task_add(sc->sc_taskq, &sc->sc_ba_task);
}

void
rtwb_ba_task(void *arg)
{
	struct rtwb_softc *sc = arg;
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_node *ni;
	struct rtwb_sta *sta = &sc->sc_sta;
	int s, tid;

	rw_enter_write(&sc->sc_ioctl_rwl);
	s = splnet();
	if (!(ic->ic_if.if_flags & IFF_RUNNING) ||
	    ic->ic_state != IEEE80211_S_RUN)
		goto out;
	ni = ic->ic_bss;
	rtwb_leave_ps_mode(sc);	/* rtw89_ops_ampdu_action */

	for (tid = 0; tid < IEEE80211_NUM_TID; tid++) {
		if (sc->sc_ba_start_tidmask & (1 << tid)) {
			sc->sc_ba_start_tidmask &= ~(1 << tid);
			/* rtw89_core_tid_rx_stats_ctrl */
			sta->rx_pn_started |= 1 << tid;
			sta->rx_last_pn[tid] = -1;
			sta->rx_last_sn[tid] = RTWB_SN_MASK;
			rtwb_fw_h2c_ba_cam(sc, 1, tid, sc->sc_ba_ssn[tid],
			    sc->sc_ba_winsize[tid]);
			ieee80211_addba_req_accept(ic, ni, tid);
		} else if (sc->sc_ba_stop_tidmask & (1 << tid)) {
			sc->sc_ba_stop_tidmask &= ~(1 << tid);
			sta->rx_pn_started &= ~(1 << tid);
			rtwb_fw_h2c_ba_cam(sc, 0, tid, 0, 0);
		}
		if (sc->sc_txba_start_tidmask & (1 << tid)) {
			sc->sc_txba_start_tidmask &= ~(1 << tid);
			sta->ampdu_agg_num[tid] = ni->ni_tx_ba[tid].ba_winsize;
			sta->ampdu_map |= 1 << tid;
			rtwb_phy_ra_recalc_agg_limit(sc);
			ieee80211_addba_resp_accept(ic, ni, tid);
		} else if (sc->sc_txba_stop_tidmask & (1 << tid)) {
			sc->sc_txba_stop_tidmask &= ~(1 << tid);
			rtwb_phy_ra_recalc_agg_limit(sc);
		}
	}
out:
	splx(s);
	rw_exit_write(&sc->sc_ioctl_rwl);
}

/*
 * The PPE Thresholds field of the AP's HE Capabilities element (`he':
 * after the Element ID Extension), which mac80211 keeps with the
 * station's HE capabilities and net80211 does not
 * (_ieee80211_he_cap_ie_to_sta_he_cap, ieee80211_he_ppe_size). Without
 * a valid field the thresholds stay 0.
 */
static void
rtwb_sta_set_he_ppe(struct rtwb_softc *sc, const uint8_t *he, u_int len)
{
	struct rtwb_sta *sta = &sc->sc_sta;
	const uint8_t *phy = he + IEEE80211_HE_MAC_CAPS_LEN;
	u_int off, n;

	if (len < IEEE80211_HE_CAPS_FIXED_LEN ||
	    !(phy[6] & RTWB_HE_PHY6_PPE_THRESHOLD_PRESENT))
		return;
	off = IEEE80211_HE_CAPS_FIXED_LEN + IEEE80211_HE_MCS_NSS_SIZE(phy[0]);
	if (len <= off)
		return;
	n = rtwb_hweight8(he[off] & RTWB_HE_PPE_THRES_RU_INDEX_MASK) *
	    (1 + (he[off] & RTWB_HE_PPE_THRES_NSS_MASK));
	n = howmany(n * RTWB_HE_PPE_THRES_INFO_PPET_SIZE * 2 + 7, 8);
	if (len < off + n || n > sizeof(sta->he_ppe_thres))
		return;
	memcpy(sta->he_ppe_thres, he + off, n);
}

/*
 * ieee80211_sta_set_max_amsdu_subframes: the AP's Extended Capabilities
 * may limit the MSDUs in an A-MSDU to 32, 16 or 8.
 */
static void
rtwb_sta_set_max_amsdu_subframes(struct rtwb_softc *sc, const uint8_t *ext,
    u_int len)
{
	uint8_t val;

	sc->sc_sta.max_amsdu_subframes = 0;
	if (len < 8)
		return;
	/* bits 63 (octet 7, bit 7) and 64 (octet 8, bit 0) */
	val = ext[7] >> 7;
	if (len >= 9)
		val |= (ext[8] & 1) << 1;
	if (val)
		sc->sc_sta.max_amsdu_subframes = 4 << (4 - val);
}

/*
 * ieee80211_parse_elems (WLAN_EID_EXT_HE_MU_EDCA) and the MU EDCA part of
 * _ieee80211_sta_wmm_params: the MU EDCA Parameter Set among elements
 * `frm' to `efrm', QoS Info then the records of BE, BK, VI and VO. Returns
 * whether its parameter set count changed (or it came or went).
 */
static int
rtwb_sta_update_mu_edca(struct rtwb_softc *sc, const uint8_t *frm,
    const uint8_t *efrm)
{
	static const uint8_t acs[EDCA_NUM_AC] = {
		EDCA_AC_BE, EDCA_AC_BK, EDCA_AC_VI, EDCA_AC_VO
	};
	struct rtwb_sta *sta = &sc->sc_sta;
	const uint8_t *set = NULL;
	int count, i;

	for (; frm + 2 <= efrm && frm + 2 + frm[1] <= efrm;
	    frm += 2 + frm[1]) {
		if (frm[0] == IEEE80211_ELEMID_EXTENSION &&
		    frm[1] >= 1 + 1 + sizeof(sta->mu_edca) &&
		    frm[2] == RTWB_ELEMID_EXT_MU_EDCA) {
			set = frm + 3;
			break;
		}
	}
	count = set != NULL ? (set[0] & 0x0f) : -1;
	if (count == sta->mu_edca_count)
		return 0;
	sta->mu_edca_count = count;
	for (i = 0; set != NULL && i < nitems(acs); i++)
		memcpy(sta->mu_edca[acs[i]], set + 1 + 3 * i,
		    sizeof(sta->mu_edca[0]));
	return 1;
}

/*
 * net80211's management frame input. When a station has connected,
 * cfg80211 passes the Country element of the BSS to the regulatory code
 * (__cfg80211_connect_result); here that is the first beacon or probe
 * response from the BSS after association. The association response
 * has the AP's PPE thresholds (rtwb_sta_set_he_ppe), its A-MSDU subframe
 * limit and its MU EDCA parameters, which beacons may update; its ADDBA
 * responses say whether our TX Block Ack agreements may carry A-MSDUs
 * (rtwb_tx_amsdu).
 */
void
rtwb_recv_mgmt(struct ieee80211com *ic, struct mbuf *m,
    struct ieee80211_node *ni, struct ieee80211_rxinfo *rxi, int subtype)
{
	struct rtwb_softc *sc = ic->ic_if.if_softc;
	const struct ieee80211_frame *wh;
	const uint8_t *frm, *efrm;

	if (ic->ic_opmode != IEEE80211_M_STA)
		goto input;
	wh = mtod(m, const struct ieee80211_frame *);
	if (m->m_len < sizeof(*wh) ||
	    !IEEE80211_ADDR_EQ(wh->i_addr3, ic->ic_bss->ni_bssid))
		goto input;

	if (ic->ic_state == IEEE80211_S_ASSOC &&
	    (subtype == IEEE80211_FC0_SUBTYPE_ASSOC_RESP ||
	    subtype == IEEE80211_FC0_SUBTYPE_REASSOC_RESP)) {
		/* Elements follow capabilities, status and AID. */
		frm = (const uint8_t *)&wh[1] + 6;
		efrm = mtod(m, const uint8_t *) + m->m_len;
		memset(sc->sc_sta.he_ppe_thres, 0,
		    sizeof(sc->sc_sta.he_ppe_thres));
		/* net80211 then announces the EDCA parameters (conf_tx) */
		rtwb_sta_update_mu_edca(sc, frm, efrm);
		while (frm + 2 <= efrm && frm + 2 + frm[1] <= efrm) {
			if (frm[0] == IEEE80211_ELEMID_EXTENSION &&
			    frm[1] >= 1 &&
			    frm[2] == IEEE80211_ELEMID_EXT_HECAPS)
				rtwb_sta_set_he_ppe(sc, frm + 3, frm[1] - 1);
			else if (frm[0] == IEEE80211_ELEMID_XCAPS)
				rtwb_sta_set_max_amsdu_subframes(sc, frm + 2,
				    frm[1]);
			frm += 2 + frm[1];
		}
		goto input;
	}

	/* ieee80211_process_addba_resp: amsdu (IEEE80211_TXQ_NO_AMSDU) */
	if (ic->ic_state == IEEE80211_S_RUN &&
	    subtype == IEEE80211_FC0_SUBTYPE_ACTION &&
	    !(wh->i_fc[1] & IEEE80211_FC1_PROTECTED) &&
	    m->m_len >= sizeof(*wh) + 7) {
		/* category, action, token, status, parameters */
		frm = (const uint8_t *)&wh[1];
		if (frm[0] == IEEE80211_CATEG_BA &&
		    frm[1] == IEEE80211_ACTION_ADDBA_RESP &&
		    (frm[3] | frm[4] << 8) == IEEE80211_STATUS_SUCCESS) {
			uint16_t params = frm[5] | frm[6] << 8;
			uint16_t bit = 1 << ((params >> 2) & 0xf);

			if (params & IEEE80211_ADDBA_AMSDU)
				sc->sc_sta.amsdu_tidmask |= bit;
			else
				sc->sc_sta.amsdu_tidmask &= ~bit;
		}
		goto input;
	}

	if (ic->ic_state != IEEE80211_S_RUN ||
	    (subtype != IEEE80211_FC0_SUBTYPE_BEACON &&
	    subtype != IEEE80211_FC0_SUBTYPE_PROBE_RESP) ||
	    m->m_len < sizeof(*wh) + 12)
		goto input;
	/* Elements follow timestamp, beacon interval and capabilities. */
	frm = (const uint8_t *)&wh[1] + 12;
	efrm = mtod(m, const uint8_t *) + m->m_len;
	if (subtype == IEEE80211_FC0_SUBTYPE_BEACON) {
		/* mac80211's have_beacon, which power save waits for */
		sc->sc_have_beacon = 1;
		/* ieee80211_rx_mgmt_beacon: new MU EDCA parameters */
		if (rtwb_sta_update_mu_edca(sc, frm, efrm))
			task_add(sc->sc_taskq, &sc->sc_conf_tx_task);
	}
	if (sc->sc_bss_country_done)
		goto input;
	sc->sc_bss_country_done = 1;

	while (frm + 2 <= efrm && frm + 2 + frm[1] <= efrm) {
		if (frm[0] == IEEE80211_ELEMID_COUNTRY) {
			rtwb_regd_hint_country_ie(sc, frm);
			break;
		}
		frm += 2 + frm[1];
	}

input:
	sc->sc_recv_mgmt(ic, m, ni, rxi, subtype);
}

/*
 * rtw89_core_start. rtw89_chip_bb_preinit/postinit are NULL for the
 * 8852B and the firmware file has no AFE element for
 * rtw89_phy_init_bb_afe; rtw89_btc_ntfy_poweron only counts the event.
 * Unlike rtw89, the chip is powered off again if a step fails.
 */
int
rtwb_core_start(struct rtwb_softc *sc)
{
	int error;

	/* rtw89_mac_preinit + rtw89_mac_init */
	if ((error = rtwb_mac_init(sc)) != 0)
		return error;

	/* pre-config BB/RF, BB reset/RFC reset */
	if ((error = rtwb_mac_reset_bb_rf(sc)) != 0 ||
	    (error = rtwb_phy_init_bb_reg(sc)) != 0 ||
	    (error = rtwb_phy_init_rf_reg(sc)) != 0) {
		rtwb_mac_pwr_off(sc);
		return error;
	}

	rtwb_coex_ntfy_init(sc, BTC_MODE_NORMAL);
	rtwb_phy_dm_init(sc);

	/* rtw89 ignores the result of the _bands variant. */
	rtwb_mac_cfg_ppdu_status(sc, 1);
	rtwb_mac_update_rts_threshold(sc);

	/* rtw89_hci_start */
	rtwb_pci_start(sc);

	timeout_add_sec(&sc->sc_track_to, RTWB_TRACK_WORK_PERIOD);
	timeout_add_msec(&sc->sc_track_ps_to, RTWB_TRACK_PS_WORK_PERIOD);
	sc->sc_flags |= RTWB_F_RUNNING;

	/* rtw89_chip_rfk_init_late is NULL for the 8852B. */
	rtwb_coex_ntfy_radio_state(sc, BTC_RFCTRL_WL_ON);
	rtwb_fw_h2c_fw_log(sc);
	/*
	 * rtw89_fw_h2c_init_ba_cam does nothing with the 8852B's BA CAM
	 * (RTW89_BACAM_V0), nor rtw89_tas_fw_timer_enable on AX chips.
	 */
	return 0;
}

/*
 * rtw89_core_stop. rtw89_tas_fw_timer_enable does nothing on AX chips.
 */
void
rtwb_core_stop(struct rtwb_softc *sc)
{
	if (!(sc->sc_flags & RTWB_F_RUNNING))
		return;

	rtwb_coex_ntfy_radio_state(sc, BTC_RFCTRL_WL_OFF);

	sc->sc_flags &= ~RTWB_F_RUNNING;
	/* With sc_ioctl_rwl held: a running task will find us stopped. */
	task_del(sc->sc_taskq, &sc->sc_c2h_task);
	timeout_del(&sc->sc_track_to);
	task_del(sc->sc_taskq, &sc->sc_track_task);
	timeout_del(&sc->sc_track_ps_to);
	task_del(sc->sc_taskq, &sc->sc_track_ps_task);
	timeout_del(&sc->sc_cfo_to);
	task_del(sc->sc_taskq, &sc->sc_cfo_task);
	rtwb_coex_stop(sc);
	mq_purge(&sc->sc_c2h_queue);

	rtwb_coex_ntfy_poweroff(sc);
	rtwb_pci_flush_queues(sc);
	rtwb_mac_flush_txq(sc);
	rtwb_pci_stop(sc);
	rtwb_pci_deinit(sc);
	rtwb_mac_pwr_off(sc);
	rtwb_pci_reset(sc);

	DPRINTF(("%s: stopped: %u intr, rx: %u c2h (%u rec ack, %u done ack, "
	    "%u log, %u coex, %u other, %u dropped), %u ppdu sts, %u wifi, %u other, "
	    "%u err, %u crc/icv, %u pn/sn drops, %u desc unavailable; "
	    "%u tx release reports\n", DEVNAME(sc),
	    sc->sc_stats.intr, sc->sc_stats.rx_c2h, sc->sc_stats.c2h_rec_ack,
	    sc->sc_stats.c2h_done_ack, sc->sc_stats.c2h_log,
	    sc->sc_stats.c2h_btc, sc->sc_stats.c2h_other, sc->sc_stats.c2h_drop,
	    sc->sc_stats.rx_ppdu_sts, sc->sc_stats.rx_wifi,
	    sc->sc_stats.rx_other, sc->sc_stats.rx_err, sc->sc_stats.rx_crc,
	    sc->sc_stats.rx_pn_drop, sc->sc_stats.rx_rdu, sc->sc_stats.rpp));
	rtwb_print_link_stats(sc);
}

/* The link statistics, for debugging (rtw89 has them in debugfs). */
void
rtwb_print_link_stats(struct rtwb_softc *sc)
{
#ifdef RTWB_DEBUG
	struct rtwb_stats *ss = &sc->sc_stats;
	struct rtwb_sta *sta = &sc->sc_sta;
	struct rtwb_ra_report *ra = &sta->ra_report;
	int i, nss;

	printf("%s: rx data: %u legacy, %u HT, %u short GI; VHT", DEVNAME(sc),
	    ss->rx_legacy, ss->rx_ht, ss->rx_sgi);
	for (nss = 0; nss < 2; nss++) {
		printf(" %dSS:", nss + 1);
		for (i = 0; i < nitems(ss->rx_vht[0]); i++)
			printf(" %u", ss->rx_vht[nss][i]);
	}
	printf("; HE");
	for (nss = 0; nss < 2; nss++) {
		printf(" %dSS:", nss + 1);
		for (i = 0; i < nitems(ss->rx_he[0]); i++)
			printf(" %u", ss->rx_he[nss][i]);
	}
	printf("\n%s: rx trigger frames: %u from the BSS, %u for us",
	    DEVNAME(sc), ss->rx_tf_bss, ss->rx_tf_us);
	printf("\n%s: rx MPDUs/PPDU 1,2,4,..,64+:", DEVNAME(sc));
	for (i = 0; i < nitems(ss->rx_ampdu_hist); i++)
		printf(" %u", ss->rx_ampdu_hist[i]);
	printf("\n%s: tx: %u acked, %u retry limit, %u lifetime, %u dropped; "
	    "last RA report: %s mode %u mcs %u nss %u gi %u bw %u\n",
	    DEVNAME(sc), ss->tx_acked, ss->tx_retry_lmt, ss->tx_life_time,
	    ss->tx_mac_id_drop, ra->valid ? "valid" : "none", ra->mode,
	    ra->mcs, ra->nss, ra->gi_ltf, ra->bw);
	printf("%s: crypto: rx %u hw %u sw, tx %u hw %u sw\n", DEVNAME(sc),
	    ss->rx_hwdec, ss->rx_swdec, ss->tx_hwenc, ss->tx_swenc);
	printf("%s: tx A-MSDU: %u, %u MSDUs; limits %u bytes (rate %u), "
	    "%u subframes, TIDs %#x\n", DEVNAME(sc), ss->tx_amsdu,
	    ss->tx_amsdu_msdu, sta->max_amsdu_len, sta->max_rc_amsdu_len,
	    sta->max_amsdu_subframes, sta->amsdu_tidmask);
	/* As `iw' prints them on Linux (signal avg), and rtw89's debugfs. */
	printf("%s: signal avg %d dBm; rtw89 RSSI %d dBm, SNR %u\n",
	    DEVNAME(sc), -(int)(sta->avg_signal >> 10),
	    RTWB_RSSI_RAW_TO_DBM(sta->avg_rssi >> 10), sta->avg_snr >> 10);
	printf("%s: cfo: xcap %#x (default %#x), adjusting %d, "
	    "divergence lock %d, state %u\n", DEVNAME(sc),
	    sc->sc_cfo.crystal_cap, sc->sc_cfo.crystal_cap_default,
	    sc->sc_cfo.is_adjust, sc->sc_cfo.divergence_lock_en,
	    sc->sc_cfo.phy_cfo_status);
#endif
}

/*
 * rtw89_traffic_stats_accu: count a unicast data frame, as mac80211
 * hands it over (802.11 header included; on receive, FCS included).
 * rtw89 keeps device and per-interface statistics; with one interface
 * they count the same frames, so rtwb keeps one set for track_work, and
 * the interface's set for track_ps_work (stats_ps).
 */
void
rtwb_traffic_stats_accu(struct rtwb_softc *sc, struct mbuf *m, int tx)
{
	const struct ieee80211_frame *wh;
	uint32_t len = m->m_pkthdr.len;

	if (m->m_len < sizeof(*wh))
		return;
	wh = mtod(m, const struct ieee80211_frame *);
	if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) !=
	    IEEE80211_FC0_TYPE_DATA || IEEE80211_IS_MULTICAST(wh->i_addr1))
		return;

	if (tx) {
		sc->sc_tfc.tx_cnt++;
		sc->sc_tfc.tx_unicast += len;
		sc->sc_tfc_ps.tx_cnt++;
		sc->sc_tfc_ps.tx_unicast += len;
	} else {
		sc->sc_tfc.rx_cnt++;
		sc->sc_tfc.rx_unicast += len;
		sc->sc_tfc_ps.rx_cnt++;
		sc->sc_tfc_ps.rx_unicast += len;
	}
}

/* rtw89_get_traffic_level */
static uint8_t
rtwb_traffic_level(uint32_t throughput, uint32_t cnt, int interval)
{
	if (cnt < (interval == RTW89_TFC_INTERVAL_2SEC ? 100 : 5))
		return RTW89_TFC_IDLE;
	if (throughput > 50)
		return RTW89_TFC_HIGH;
	if (throughput > 10)
		return RTW89_TFC_MID;
	if (throughput > 2)
		return RTW89_TFC_LOW;
	return RTW89_TFC_ULTRA_LOW;
}

/* rtw89_bytes_to_mbps */
static uint32_t
rtwb_bytes_to_mbps(uint64_t bytes, int interval)
{
	if (interval == RTW89_TFC_INTERVAL_2SEC)
		return bytes >> 18;		/* bytes/2s --> Mbps */
	return (bytes * 10) >> 17;		/* bytes/100ms --> Mbps */
}

/*
 * ewma_tp_add of DECLARE_EWMA(tp, 10, 2): fixed point with 10 fraction
 * bits, each sample weighted 1/2; the first sample seeds the average.
 */
static uint32_t
rtwb_ewma_tp_add(unsigned long *avg, uint32_t val)
{
	if (*avg == 0)
		*avg = (unsigned long)val << 10;
	else
		*avg = (*avg + ((unsigned long)val << 10)) >> 1;
	return *avg >> 10;
}

/*
 * rtw89_traffic_stats_calc: the period's throughput and traffic levels.
 * Returns whether a level changed. (The active histogram rtw89 keeps per
 * interface only matters for the 8852A.)
 */
int
rtwb_traffic_stats_calc(struct rtwb_softc *sc, struct rtwb_traffic_stats *stats,
    int interval)
{
	uint8_t tx_lv = stats->tx_tfc_lv, rx_lv = stats->rx_tfc_lv;
	int s;

	s = splnet();	/* the TX and RX paths count at IPL_NET */
	stats->tx_throughput = rtwb_ewma_tp_add(&stats->tx_ewma_tp,
	    rtwb_bytes_to_mbps(stats->tx_unicast, interval));
	stats->rx_throughput = rtwb_ewma_tp_add(&stats->rx_ewma_tp,
	    rtwb_bytes_to_mbps(stats->rx_unicast, interval));
	stats->tx_tfc_lv = rtwb_traffic_level(stats->tx_throughput,
	    stats->tx_cnt, interval);
	stats->rx_tfc_lv = rtwb_traffic_level(stats->rx_throughput,
	    stats->rx_cnt, interval);
	stats->tx_unicast = stats->rx_unicast = 0;
	stats->tx_cnt = stats->rx_cnt = 0;
	stats->rx_tf_periodic = stats->rx_tf_acc;
	stats->rx_tf_acc = 0;
	splx(s);

	return tx_lv != stats->tx_tfc_lv || rx_lv != stats->rx_tfc_lv;
}

void
rtwb_track_timeout(void *arg)
{
	struct rtwb_softc *sc = arg;

	task_add(sc->sc_taskq, &sc->sc_track_task);
}

/*
 * rtw89_track_work, every RTW89_TRACK_WORK_PERIOD while the core runs.
 * Ported so far: traffic statistics and their offload, interrupt
 * mitigation, coex WL status, BF monitor, PHY statistics, environment
 * monitor, DIG, RF calibration (DPK) tracking, rate adaptation update,
 * CFO, UL TB control, EDCCA, SAR. Not ported: TX path diversity (needs
 * a one-stream TX PHY capability) and antenna diversity (one-path
 * chips); the hardware rfkill switch poll; channel context and MLO
 * tracking (no counterpart); beacon tracking (a firmware feature of
 * later versions). LPS is left before the work and entered again after
 * it if traffic allows (rtwb_ps.c).
 */
void
rtwb_track_task(void *arg)
{
	struct rtwb_softc *sc = arg;
	struct ieee80211com *ic = &sc->sc_ic;
	int tfc_changed;

	rw_enter_write(&sc->sc_ioctl_rwl);
	if (!(sc->sc_flags & RTWB_F_RUNNING))
		goto out;

	timeout_add_sec(&sc->sc_track_to, RTWB_TRACK_WORK_PERIOD);

	/* rtw89_traffic_stats_track */
	tfc_changed = rtwb_traffic_stats_calc(sc, &sc->sc_tfc,
	    RTW89_TFC_INTERVAL_2SEC);
	rtwb_fw_h2c_tp_offload(sc);

	if (ic->ic_state == IEEE80211_S_SCAN)	/* rtwdev->scanning */
		goto out;

	rtwb_leave_lps(sc);

	if (tfc_changed) {
		rtwb_pci_recalc_int_mit(sc);
		rtwb_coex_ntfy_wl_sta(sc);
	}
	rtwb_mac_bf_monitor_track(sc);
	/* rtw89_core_bcn_track: no BEACON_TRACKING before 0.29.128.0 */
	rtwb_dm_stat_track(sc);
	rtwb_dm_env_monitor_track(sc);
	rtwb_dm_dig(sc);
	rtwb_rfk_dpk_track(sc);	/* rtw89_core_rfk_track */
	rtwb_phy_ra_update(sc);
	rtwb_dm_cfo_track(sc);
	rtwb_dm_ul_tb_ctrl_track(sc);
	rtwb_dm_edcca_track(sc);
	if (rtwb_sar_track(sc))
		rtwb_core_set_chip_txpwr(sc);

	rtwb_enter_lps_track(sc);
out:
	rw_exit_write(&sc->sc_ioctl_rwl);
}

/*
 * rtw89_core_query_rxdesc (AX): parse the RX descriptor at
 * data + data_offset. rtw89 never sets `shift' on AX chips, so the
 * payload follows the driver info directly.
 */
void
rtwb_query_rxdesc(struct rtwb_rx_desc_info *desc, const uint8_t *data,
    uint32_t data_offset)
{
	const uint32_t *rxd = (const uint32_t *)(data + data_offset);
	uint32_t dw0, dw1, dw3, dw4, dw5, dw7;

	dw0 = lemtoh32(&rxd[0]);
	dw1 = lemtoh32(&rxd[1]);
	dw3 = lemtoh32(&rxd[3]);
	desc->pkt_size = FIELD_GET(AX_RXD_RPKT_LEN_MASK, dw0);
	desc->drv_info_size = FIELD_GET(AX_RXD_DRV_INFO_SIZE_MASK, dw0);
	desc->long_rxdesc = (dw0 & AX_RXD_LONG_RXD) != 0;
	desc->pkt_type = FIELD_GET(AX_RXD_RPKT_TYPE_MASK, dw0);
	desc->mac_info_valid = (dw0 & AX_RXD_MAC_INFO_VLD) != 0;
	desc->bw = FIELD_GET(AX_RXD_BW_MASK, dw1);
	desc->data_rate = FIELD_GET(AX_RXD_RX_DATARATE_MASK, dw1);
	desc->gi_ltf = FIELD_GET(AX_RXD_RX_GI_LTF_MASK, dw1);
	desc->user_id = FIELD_GET(AX_RXD_USER_ID_MASK, dw1);
	desc->sr_en = (dw1 & AX_RXD_SR_EN) != 0;
	desc->ppdu_cnt = FIELD_GET(AX_RXD_PPDU_CNT_MASK, dw1);
	desc->ppdu_type = FIELD_GET(AX_RXD_PPDU_TYPE_MASK, dw1);
	desc->free_run_cnt = lemtoh32(&rxd[2]);
	desc->icv_err = (dw3 & AX_RXD_ICV_ERR) != 0;
	desc->crc32_err = (dw3 & AX_RXD_CRC32_ERR) != 0;
	desc->hw_dec = (dw3 & AX_RXD_HW_DEC) != 0;
	desc->sw_dec = (dw3 & AX_RXD_SW_DEC) != 0;
	desc->addr1_match = (dw3 & AX_RXD_A1_MATCH) != 0;
	desc->ampdu = (dw3 & AX_RXD_AMPDU) != 0;

	/* drv_info_size is in 8-byte units */
	desc->offset = data_offset + (desc->drv_info_size << 3);
	if (desc->long_rxdesc)
		desc->rxd_len = RTWB_RXD_LONG_SIZE;
	else
		desc->rxd_len = RTWB_RXD_SHORT_SIZE;
	desc->ready = 1;

	if (!desc->long_rxdesc)
		return;

	dw4 = lemtoh32(&rxd[4]);
	dw5 = lemtoh32(&rxd[5]);
	dw7 = lemtoh32(&rxd[7]);
	desc->frame_type = FIELD_GET(AX_RXD_TYPE_MASK, dw4);
	desc->addr_cam_valid = (dw5 & AX_RXD_ADDR_CAM_VLD) != 0;
	desc->addr_cam_id = FIELD_GET(AX_RXD_ADDR_CAM_MASK, dw5);
	desc->sec_cam_id = FIELD_GET(AX_RXD_SEC_CAM_IDX_MASK, dw5);
	desc->mac_id = FIELD_GET(AX_RXD_MAC_ID_MASK, dw5);
	desc->rx_pl_id = FIELD_GET(AX_RXD_RX_PL_ID_MASK, dw5);
	desc->sec_type = FIELD_GET(AX_RXD_SEC_TYPE_MASK, dw7);
}
