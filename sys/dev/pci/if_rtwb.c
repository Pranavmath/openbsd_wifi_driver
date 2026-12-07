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

#include <machine/bus.h>

#include <net/if.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/pci/pcidevs.h>

#include <dev/pci/if_rtwbreg.h>
#include <dev/pci/if_rtwbvar.h>

int	rtwb_match(struct device *, void *, void *);
void	rtwb_attach(struct device *, struct device *, void *);
void	rtwb_attachhook(struct device *);

const struct cfattach rtwb_ca = {
	sizeof(struct rtwb_softc), rtwb_match, rtwb_attach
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
	pcireg_t memtype, reg;

	sc->sc_pc = pa->pa_pc;
	sc->sc_tag = pa->pa_tag;
	sc->sc_dmat = pa->pa_dmat;	/* 32-bit DMA, as rtw89 in our setup */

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

	printf("\n");

	/* rtw89_entity_init: rtw89_config_default_chandef */
	sc->sc_chan.channel = 1;
	sc->sc_chan.primary_channel = 1;
	sc->sc_chan.band_type = RTW89_BAND_2G;
	sc->sc_chan.band_width = RTW89_CHANNEL_WIDTH_20;
	sc->sc_chan.freq = 2412;
	sc->sc_chan.subband_type = RTW89_CH_2G;

	/* rtw89_pci_setup_resource: DMA rings are allocated once, here. */
	if (rtwb_pci_alloc(sc) != 0)
		return;

	/* Chip bring-up needs firmware from the root filesystem. */
	config_mountroot(self, rtwb_attachhook);
}

/* rtw89_chip_info_setup */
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

out:
	rtwb_mac_pwr_off(sc);
	if (error)
		return;

	sc->sc_flags |= RTWB_F_PROBE_DONE;
	/* rtw89_core_register_hw: rtw89_btc_init */
	rtwb_coex_init(sc);
	printf("%s: CV %u, ACV %u, RFE %u, %uT%uR, firmware %u.%u.%u.%u, "
	    "address %s\n", DEVNAME(sc), sc->sc_cv, sc->sc_acv,
	    sc->sc_efuse.rfe_type, sc->sc_tx_nss, sc->sc_rx_nss,
	    sc->sc_fw.ver[0], sc->sc_fw.ver[1], sc->sc_fw.ver[2],
	    sc->sc_fw.ver[3], ether_sprintf(sc->sc_efuse.addr));
}
