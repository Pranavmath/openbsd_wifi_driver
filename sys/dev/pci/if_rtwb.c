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
 * Milestone 0 stub: matches the device and does nothing else. It exists to
 * validate the build and test pipeline without touching the hardware.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/pci/pcidevs.h>

struct rtwb_softc {
	struct device		sc_dev;
};

int	rtwb_match(struct device *, void *, void *);
void	rtwb_attach(struct device *, struct device *, void *);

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
	printf(": stub\n");
}
