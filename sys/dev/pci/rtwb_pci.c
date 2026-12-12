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
 * PCIe host interface: DMA rings, PCIe PHY/MAC setup and the firmware
 * command (H2C) queue. Ported from rtw89 pci.c, AX generation, 8852BE only.
 *
 * All rings live below 4GB: the descriptors we write carry 32-bit
 * addresses with the high bits zero, as rtw89 does without 36-bit DMA.
 *
 * The DMA maps are deliberately created without BUS_DMA_64BIT. On amd64
 * with memory above 4GB, mbufs can live there: the kernel lifts their
 * constraint in cpu_configure (mbuf_dma_64bit_enable) if every interface
 * attached by then is 64-bit capable, and rtwb attaches its interface
 * later, from a mountroot hook. bus_dma then bounces those mbufs through
 * pages below 4GB, which it reserves when each map is created.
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

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include <dev/pci/if_rtwbreg.h>
#include <dev/pci/if_rtwbvar.h>

/* rtw89_pci_ch_dma_addr_set (AX), channels the 8852BE uses. */
static const struct rtwb_ch_regs rtwb_txch_regs[RTWB_TXCH_NUM] = {
	[RTWB_TXCH_ACH0] = { R_AX_ACH0_TXBD_NUM, R_AX_ACH0_TXBD_IDX,
	    R_AX_ACH0_BDRAM_CTRL, R_AX_ACH0_TXBD_DESA_L },
	[RTWB_TXCH_ACH1] = { R_AX_ACH1_TXBD_NUM, R_AX_ACH1_TXBD_IDX,
	    R_AX_ACH1_BDRAM_CTRL, R_AX_ACH1_TXBD_DESA_L },
	[RTWB_TXCH_ACH2] = { R_AX_ACH2_TXBD_NUM, R_AX_ACH2_TXBD_IDX,
	    R_AX_ACH2_BDRAM_CTRL, R_AX_ACH2_TXBD_DESA_L },
	[RTWB_TXCH_ACH3] = { R_AX_ACH3_TXBD_NUM, R_AX_ACH3_TXBD_IDX,
	    R_AX_ACH3_BDRAM_CTRL, R_AX_ACH3_TXBD_DESA_L },
	[RTWB_TXCH_CH8] = { R_AX_CH8_TXBD_NUM, R_AX_CH8_TXBD_IDX,
	    R_AX_CH8_BDRAM_CTRL, R_AX_CH8_TXBD_DESA_L },
	[RTWB_TXCH_CH9] = { R_AX_CH9_TXBD_NUM, R_AX_CH9_TXBD_IDX,
	    R_AX_CH9_BDRAM_CTRL, R_AX_CH9_TXBD_DESA_L },
	[RTWB_TXCH_CH12] = { R_AX_CH12_TXBD_NUM, R_AX_CH12_TXBD_IDX,
	    R_AX_CH12_BDRAM_CTRL, R_AX_CH12_TXBD_DESA_L },
};

static const struct rtwb_ch_regs rtwb_rxch_regs[RTWB_RXCH_NUM] = {
	[RTWB_RXCH_RXQ] = { R_AX_RXQ_RXBD_NUM, R_AX_RXQ_RXBD_IDX, 0,
	    R_AX_RXQ_RXBD_DESA_L },
	[RTWB_RXCH_RPQ] = { R_AX_RPQ_RXBD_NUM, R_AX_RPQ_RXBD_IDX, 0,
	    R_AX_RPQ_RXBD_DESA_L },
};

/*
 * TX channels in use, with rtw89_bd_ram_table_single: start index, max
 * and min number of BDs cached on chip.
 */
static const struct {
	uint8_t		ch, start, max, min;
} rtwb_txch[RTWB_TXCH_USED] = {
	{ RTWB_TXCH_ACH0,  0, 5, 2 },
	{ RTWB_TXCH_ACH1,  5, 5, 2 },
	{ RTWB_TXCH_ACH2, 10, 5, 2 },
	{ RTWB_TXCH_ACH3, 15, 5, 2 },
	{ RTWB_TXCH_CH8,  20, 4, 1 },
	{ RTWB_TXCH_CH9,  24, 4, 1 },
	{ RTWB_TXCH_CH12, 28, 4, 1 },
};

/* rtw8852b_pci_info */
#define RTWB_PCI_TX_BURST	MAC_AX_TX_BURST_2048B
#define RTWB_PCI_RX_BURST	MAC_AX_RX_BURST_128B
#define RTWB_PCI_WD_DMA_INTVL	MAC_AX_WD_DMA_INTVL_256NS
#define RTWB_PCI_TAG_NUM	MAC_AX_TAG_NUM_8
#define RTWB_PCI_LBC_TMR	MAC_AX_LBC_TMR_2MS

/*
 * DMA memory helpers.
 */
static int
rtwb_dmamem_alloc(struct rtwb_softc *sc, struct rtwb_dmamem *dm,
    bus_size_t size, bus_size_t align)
{
	int nsegs;

	dm->size = size;
	if (bus_dmamap_create(sc->sc_dmat, size, 1, size, 0,
	    BUS_DMA_NOWAIT | BUS_DMA_ALLOCNOW, &dm->map) != 0)
		return ENOMEM;
	if (bus_dmamem_alloc(sc->sc_dmat, size, align, 0, &dm->seg, 1, &nsegs,
	    BUS_DMA_NOWAIT | BUS_DMA_ZERO) != 0)
		goto destroy;
	if (bus_dmamem_map(sc->sc_dmat, &dm->seg, nsegs, size, &dm->kva,
	    BUS_DMA_NOWAIT | BUS_DMA_COHERENT) != 0)
		goto free;
	if (bus_dmamap_load(sc->sc_dmat, dm->map, dm->kva, size, NULL,
	    BUS_DMA_NOWAIT) != 0)
		goto unmap;
	if (RTWB_DMA_PA(dm) + size > (1ULL << 32))
		goto unload;
	return 0;

unload:
	bus_dmamap_unload(sc->sc_dmat, dm->map);
unmap:
	bus_dmamem_unmap(sc->sc_dmat, dm->kva, size);
free:
	bus_dmamem_free(sc->sc_dmat, &dm->seg, 1);
destroy:
	bus_dmamap_destroy(sc->sc_dmat, dm->map);
	dm->map = NULL;
	return ENOMEM;
}

static void
rtwb_dmamem_free(struct rtwb_softc *sc, struct rtwb_dmamem *dm)
{
	if (dm->map == NULL)
		return;
	bus_dmamap_unload(sc->sc_dmat, dm->map);
	bus_dmamem_unmap(sc->sc_dmat, dm->kva, dm->size);
	bus_dmamem_free(sc->sc_dmat, &dm->seg, 1);
	bus_dmamap_destroy(sc->sc_dmat, dm->map);
	dm->map = NULL;
}

/* rtw89_pci_init_rx_bd: attach a fresh receive buffer to BD `idx'. */
static int
rtwb_rx_buf_alloc(struct rtwb_softc *sc, struct rtwb_rx_ring *ring, int idx)
{
	struct rtwb_rx_data *data = &ring->data[idx];
	struct rtwb_rx_bd *bd = &ring->bd[idx];
	struct mbuf *m;
	bus_addr_t pa;

	m = MCLGETL(NULL, M_DONTWAIT, RTWB_RX_BUF_SIZE);
	if (m == NULL)
		return ENOBUFS;
	m->m_len = m->m_pkthdr.len = RTWB_RX_BUF_SIZE;
	memset(mtod(m, void *), 0, RTWB_RX_BUF_SIZE);
	if (bus_dmamap_load_mbuf(sc->sc_dmat, data->map, m,
	    BUS_DMA_NOWAIT | BUS_DMA_READ) != 0) {
		m_freem(m);
		return ENOBUFS;
	}
	pa = data->map->dm_segs[0].ds_addr;
	if (pa + RTWB_RX_BUF_SIZE > (1ULL << 32)) {
		bus_dmamap_unload(sc->sc_dmat, data->map);
		m_freem(m);
		return ENOBUFS;
	}
	bus_dmamap_sync(sc->sc_dmat, data->map, 0, RTWB_RX_BUF_SIZE,
	    BUS_DMASYNC_PREREAD);
	data->m = m;

	bd->buf_size = htole16(RTWB_RX_BUF_SIZE);
	bd->opt = 0;			/* RTW89_PCI_RXBD_OPT_DMA_HI = 0 */
	bd->dma = htole32(pa);
	return 0;
}

/*
 * rtw89_pci_alloc_tx_wd_ring: the WD pages of a data ring, all free, and
 * a DMA map per page for the frame it carries.
 */
static int
rtwb_pci_alloc_tx_wd_ring(struct rtwb_softc *sc, struct rtwb_tx_ring *ring)
{
	int i;

	if (rtwb_dmamem_alloc(sc, &ring->wd_pool,
	    RTW89_PCI_TXWD_NUM_MAX * RTWB_TXWD_PAGE_SIZE, PAGE_SIZE) != 0)
		return ENOMEM;
	ring->wd = mallocarray(RTW89_PCI_TXWD_NUM_MAX, sizeof(*ring->wd),
	    M_DEVBUF, M_NOWAIT | M_ZERO);
	ring->free_wd = mallocarray(RTW89_PCI_TXWD_NUM_MAX,
	    sizeof(*ring->free_wd), M_DEVBUF, M_NOWAIT);
	if (ring->wd == NULL || ring->free_wd == NULL)
		return ENOMEM;
	for (i = 0; i < RTW89_PCI_TXWD_NUM_MAX; i++) {
		if (bus_dmamap_create(sc->sc_dmat, RTWB_TX_MAXSIZE, 1,
		    RTWB_TX_MAXSIZE, 0, BUS_DMA_NOWAIT, &ring->wd[i].map) != 0)
			return ENOMEM;
		ring->free_wd[i] = i;
	}
	ring->free_head = 0;
	ring->free_num = RTW89_PCI_TXWD_NUM_MAX;
	return 0;
}

static void
rtwb_pci_free_tx_wd_ring(struct rtwb_softc *sc, struct rtwb_tx_ring *ring)
{
	int i;

	if (ring->wd != NULL) {
		for (i = 0; i < RTW89_PCI_TXWD_NUM_MAX; i++) {
			if (ring->wd[i].map != NULL)
				bus_dmamap_destroy(sc->sc_dmat,
				    ring->wd[i].map);
		}
		free(ring->wd, M_DEVBUF,
		    RTW89_PCI_TXWD_NUM_MAX * sizeof(*ring->wd));
		ring->wd = NULL;
	}
	free(ring->free_wd, M_DEVBUF,
	    RTW89_PCI_TXWD_NUM_MAX * sizeof(*ring->free_wd));
	ring->free_wd = NULL;
	rtwb_dmamem_free(sc, &ring->wd_pool);
}

static void
rtwb_pci_free(struct rtwb_softc *sc)
{
	struct rtwb_rx_ring *ring;
	struct rtwb_rx_data *data;
	int i, j;

	for (i = 0; i < RTWB_TXCH_USED; i++)
		rtwb_pci_free_tx_wd_ring(sc, &sc->sc_tx[rtwb_txch[i].ch]);
	for (i = 0; i < RTWB_RXCH_NUM; i++) {
		ring = &sc->sc_rx[i];
		for (j = 0; j < RTWB_RXBD_NUM; j++) {
			data = &ring->data[j];
			if (data->m != NULL) {
				bus_dmamap_unload(sc->sc_dmat, data->map);
				m_freem(data->m);
				data->m = NULL;
			}
			if (data->map != NULL) {
				bus_dmamap_destroy(sc->sc_dmat, data->map);
				data->map = NULL;
			}
		}
	}
	rtwb_dmamem_free(sc, &sc->sc_h2c_buf);
	rtwb_dmamem_free(sc, &sc->sc_rxbd_pool);
	rtwb_dmamem_free(sc, &sc->sc_txbd_pool);
}

/*
 * rtw89_pci_ops_read32_cmac: a CMAC register reads as RTW89_R32_DEAD while
 * the CMAC clocks are gated; enable them and retry.
 */
uint32_t
rtwb_pci_read32_cmac(struct rtwb_softc *sc, uint32_t reg)
{
	uint32_t val = bus_space_read_4(sc->sc_st, sc->sc_sh, reg);
	int count;

	for (count = 0; ; count++) {
		if (val != RTW89_R32_DEAD)
			return val;
		if (count >= MAC_REG_POOL_COUNT) {
			printf("%s: addr %#x = %#x\n", DEVNAME(sc), reg, val);
			return RTW89_R32_DEAD;
		}
		rtwb_write32(sc, R_AX_CK_EN, B_AX_CMAC_ALLCKEN);
		val = bus_space_read_4(sc->sc_st, sc->sc_sh, reg);
	}
}

/*
 * rtw89_pci_alloc_trx_rings: one BD pool per direction, carved into
 * 256-entry rings; every RX BD gets a buffer up front.
 */
int
rtwb_pci_alloc(struct rtwb_softc *sc)
{
	struct rtwb_tx_ring *txr;
	struct rtwb_rx_ring *rxr;
	bus_size_t txsz = RTWB_TXBD_NUM * sizeof(struct rtwb_tx_bd);
	bus_size_t rxsz = RTWB_RXBD_NUM * sizeof(struct rtwb_rx_bd);
	int i, j, ch;

	if (rtwb_dmamem_alloc(sc, &sc->sc_txbd_pool, txsz * RTWB_TXCH_USED,
	    PAGE_SIZE) != 0 ||
	    rtwb_dmamem_alloc(sc, &sc->sc_rxbd_pool, rxsz * RTWB_RXCH_NUM,
	    PAGE_SIZE) != 0 ||
	    rtwb_dmamem_alloc(sc, &sc->sc_h2c_buf,
	    RTWB_TXBD_NUM * RTWB_H2C_SLOT_SIZE, PAGE_SIZE) != 0)
		goto fail;

	for (i = 0; i < RTWB_TXCH_USED; i++) {
		ch = rtwb_txch[i].ch;
		txr = &sc->sc_tx[ch];
		txr->regs = &rtwb_txch_regs[ch];
		txr->bdram_val = FIELD_PREP(BDRAM_SIDX_MASK, rtwb_txch[i].start) |
		    FIELD_PREP(BDRAM_MAX_MASK, rtwb_txch[i].max) |
		    FIELD_PREP(BDRAM_MIN_MASK, rtwb_txch[i].min);
		txr->bd_off = i * txsz;
		txr->bd = (struct rtwb_tx_bd *)(sc->sc_txbd_pool.kva +
		    txr->bd_off);
		txr->bd_pa = RTWB_DMA_PA(&sc->sc_txbd_pool) + txr->bd_off;
		if (ch != RTWB_TXCH_CH12 &&
		    rtwb_pci_alloc_tx_wd_ring(sc, txr) != 0)
			goto fail;
	}

	for (i = 0; i < RTWB_RXCH_NUM; i++) {
		rxr = &sc->sc_rx[i];
		rxr->regs = &rtwb_rxch_regs[i];
		rxr->bd_off = i * rxsz;
		rxr->bd = (struct rtwb_rx_bd *)(sc->sc_rxbd_pool.kva +
		    rxr->bd_off);
		rxr->bd_pa = RTWB_DMA_PA(&sc->sc_rxbd_pool) + rxr->bd_off;
		for (j = 0; j < RTWB_RXBD_NUM; j++) {
			if (bus_dmamap_create(sc->sc_dmat, RTWB_RX_BUF_SIZE, 1,
			    RTWB_RX_BUF_SIZE, 0, BUS_DMA_NOWAIT,
			    &rxr->data[j].map) != 0)
				goto fail;
			if (rtwb_rx_buf_alloc(sc, rxr, j) != 0)
				goto fail;
		}
	}
	bus_dmamap_sync(sc->sc_dmat, sc->sc_rxbd_pool.map, 0,
	    sc->sc_rxbd_pool.size, BUS_DMASYNC_PREWRITE);
	return 0;

fail:
	printf("%s: could not allocate DMA rings\n", DEVNAME(sc));
	rtwb_pci_free(sc);
	return ENOMEM;
}

/*
 * PCIe configuration space, byte access (rtw89_pci_{read,write}_config_byte).
 * rtw89's registers here are in the extended space, which the host
 * bridge reaches only through ECAM; refuse offsets beyond what this
 * device's config space access covers, as the legacy access mechanism
 * would alias them onto another function. pci_conf_write writes whole
 * dwords, so a byte write is a read-modify-write of its dword; it is
 * skipped when the device does not answer the read.
 */
static int
rtwb_pci_cfg_read8(struct rtwb_softc *sc, int off, uint8_t *val)
{
	pcireg_t v;

	if (off >= pci_conf_size(sc->sc_pc, sc->sc_tag))
		return EINVAL;
	v = pci_conf_read(sc->sc_pc, sc->sc_tag, off & ~3);
	if (v == 0xffffffff)
		return EIO;
	*val = (v >> ((off & 3) * 8)) & 0xff;
	return 0;
}

static int
rtwb_pci_cfg_write8(struct rtwb_softc *sc, int off, uint8_t val)
{
	pcireg_t v;
	int shift = (off & 3) * 8;

	if (off >= pci_conf_size(sc->sc_pc, sc->sc_tag))
		return EINVAL;
	v = pci_conf_read(sc->sc_pc, sc->sc_tag, off & ~3);
	if (v == 0xffffffff)
		return EIO;
	v = (v & ~(0xffU << shift)) | ((pcireg_t)val << shift);
	pci_conf_write(sc->sc_pc, sc->sc_tag, off & ~3, v);
	return 0;
}

/*
 * PCIe PHY registers over MDIO (rtw89_pci_check_mdio and friends).
 */
static int
rtwb_mdio_cmd(struct rtwb_softc *sc, uint8_t addr, int gen, uint16_t rw_bit)
{
	uint16_t v;
	int i;

	rtwb_write8(sc, R_AX_MDIO_CFG, addr & 0x1f);

	v = rtwb_read16(sc, R_AX_MDIO_CFG);
	v &= ~B_AX_MDIO_PHY_ADDR_MASK;
	if (gen == PCIE_PHY_GEN1)
		v |= FIELD_PREP(B_AX_MDIO_PHY_ADDR_MASK,
		    addr < 0x20 ? MDIO_PG0_G1 : MDIO_PG1_G1);
	else
		v |= FIELD_PREP(B_AX_MDIO_PHY_ADDR_MASK,
		    addr < 0x20 ? MDIO_PG0_G2 : MDIO_PG1_G2);
	rtwb_write16(sc, R_AX_MDIO_CFG, v);
	rtwb_write16_set(sc, R_AX_MDIO_CFG, rw_bit);

	for (i = 0; i <= 2000; i += 10) {
		if ((rtwb_read16(sc, R_AX_MDIO_CFG) & rw_bit) == 0)
			return 0;
		delay(10);
	}
	printf("%s: MDIO 0x%x timeout\n", DEVNAME(sc), addr);
	return ETIMEDOUT;
}

static int
rtwb_mdio_read16(struct rtwb_softc *sc, uint8_t addr, int gen, uint16_t *val)
{
	int error;

	if ((error = rtwb_mdio_cmd(sc, addr, gen, B_AX_MDIO_RFLAG)) != 0)
		return error;
	*val = rtwb_read16(sc, R_AX_MDIO_RDATA);
	return 0;
}

static int
rtwb_mdio_write16(struct rtwb_softc *sc, uint8_t addr, int gen, uint16_t val)
{
	rtwb_write16(sc, R_AX_MDIO_WDATA, val);
	return rtwb_mdio_cmd(sc, addr, gen, B_AX_MDIO_WFLAG);
}

static int
rtwb_mdio_write16_mask(struct rtwb_softc *sc, uint8_t addr, int gen,
    uint16_t mask, uint16_t data)
{
	uint16_t v;
	int error;

	if ((error = rtwb_mdio_read16(sc, addr, gen, &v)) != 0)
		return error;
	v = (v & ~mask) | ((data << __builtin_ctz(mask)) & mask);
	return rtwb_mdio_write16(sc, addr, gen, v);
}

/*
 * rtw89_pci_auto_refclk_cal(rtwdev, false): the 8852BE has autok_en
 * disabled, so this only makes sure the reference clock calibration is
 * off, with L1 temporarily disabled around the PHY access.
 */
static int
rtwb_pci_auto_refclk_cal_off(struct rtwb_softc *sc)
{
	uint8_t rate, l1;
	uint16_t v;
	int gen, l1_cleared = 0, error;

	if ((error = rtwb_pci_cfg_read8(sc, RTW89_PCIE_PHY_RATE, &rate)) != 0)
		return error;
	switch (FIELD_GET(RTW89_PCIE_PHY_RATE_MASK, rate)) {
	case 1:
		gen = PCIE_PHY_GEN1;
		break;
	case 2:
		gen = PCIE_PHY_GEN2;
		break;
	default:
		printf("%s: PCIe PHY rate 0x%x not supported\n", DEVNAME(sc),
		    rate);
		return ENOTSUP;
	}

	if ((error = rtwb_pci_cfg_read8(sc, RTW89_PCIE_L1_CTRL, &l1)) != 0)
		return error;
	if (l1 & RTW89_PCIE_BIT_L1) {
		rtwb_pci_cfg_write8(sc, RTW89_PCIE_L1_CTRL,
		    l1 & ~RTW89_PCIE_BIT_L1);
		l1_cleared = 1;
	}

	error = rtwb_mdio_read16(sc, RAC_CTRL_PPR_V1, gen, &v);
	if (error == 0 && (v & B_AX_CALIB_EN))
		error = rtwb_mdio_write16(sc, RAC_CTRL_PPR_V1, gen,
		    v & ~B_AX_CALIB_EN);

	if (l1_cleared)
		rtwb_pci_cfg_write8(sc, RTW89_PCIE_L1_CTRL, l1);
	return error;
}

/* rtw89_pci_set_lbc: enable the PCIe link watchdog. */
static void
rtwb_pci_set_lbc(struct rtwb_softc *sc)
{
	uint32_t lbc;

	lbc = rtwb_read32(sc, R_AX_LBC_WATCHDOG);
	lbc = (lbc & ~B_AX_LBC_TIMER) |
	    FIELD_PREP(B_AX_LBC_TIMER, RTWB_PCI_LBC_TMR);
	lbc |= B_AX_LBC_FLAG | B_AX_LBC_EN;
	rtwb_write32(sc, R_AX_LBC_WATCHDOG, lbc);
	rtwb_write32_set(sc, R_AX_LBC_WATCHDOG, lbc);
}

/* rtw89_pci_set_dbg */
static void
rtwb_pci_set_dbg(struct rtwb_softc *sc)
{
	rtwb_write32_set(sc, R_AX_PCIE_DBG_CTRL,
	    B_AX_ASFF_FULL_NO_STK | B_AX_EN_STUCK_DBG);
	/* Same field semantics as rtw89_write32_mask() here. */
	rtwb_write32_mask(sc, R_AX_PCIE_EXP_CTRL,
	    B_AX_EN_STUCK_DBG | B_AX_ASFF_FULL_NO_STK, B_AX_EN_STUCK_DBG);
}

/* rtw89_pci_ctrl_dma_all: PCIe I/O and the host TX/RX DMA engines. */
static void
rtwb_pci_ctrl_dma_all(struct rtwb_softc *sc, int enable)
{
	if (enable) {
		rtwb_write32_clr(sc, R_AX_PCIE_DMA_STOP1, B_AX_STOP_PCIEIO);
		rtwb_write32_set(sc, R_AX_PCIE_INIT_CFG1,
		    B_AX_RXHCI_EN | B_AX_TXHCI_EN);
	} else {
		rtwb_write32_set(sc, R_AX_PCIE_DMA_STOP1, B_AX_STOP_PCIEIO);
		rtwb_write32_clr(sc, R_AX_PCIE_INIT_CFG1,
		    B_AX_RXHCI_EN | B_AX_TXHCI_EN);
	}
}

/* rtw89_pci_poll_dma_all_idle */
static int
rtwb_pci_poll_dma_all_idle(struct rtwb_softc *sc)
{
	if (rtwb_poll32(sc, R_AX_PCIE_DMA_BUSY1, DMA_BUSY1_CHECK_V1, 0,
	    10, 100, NULL)) {
		printf("%s: TX DMA busy\n", DEVNAME(sc));
		return ETIMEDOUT;
	}
	if (rtwb_poll32(sc, R_AX_PCIE_DMA_BUSY1, B_AX_RXQ_BUSY | B_AX_RPQ_BUSY,
	    0, 10, 100, NULL)) {
		printf("%s: RX DMA busy\n", DEVNAME(sc));
		return ETIMEDOUT;
	}
	return 0;
}

/* rtw89_pci_clr_idx_all_ax */
static void
rtwb_pci_clr_idx_all(struct rtwb_softc *sc)
{
	rtwb_write32_set(sc, R_AX_TXBD_RWPTR_CLR1,
	    B_AX_CLR_ACH0_IDX | B_AX_CLR_ACH1_IDX | B_AX_CLR_ACH2_IDX |
	    B_AX_CLR_ACH3_IDX | B_AX_CLR_CH8_IDX | B_AX_CLR_CH9_IDX |
	    B_AX_CLR_CH12_IDX);
	rtwb_write32_set(sc, R_AX_RXBD_RWPTR_CLR,
	    B_AX_CLR_RXQ_IDX | B_AX_CLR_RPQ_IDX);
}

/*
 * rtw89_pci_mode_op, with rtw8852b_pci_info: truncated (8-byte address
 * info) TX BDs, packet-mode RX BDs, multi-tag DMA.
 */
static void
rtwb_pci_mode_op(struct rtwb_softc *sc)
{
	/* TX/RX BD truncation: only 8852A CBV needs the explicit bits. */
	rtwb_write32_clr(sc, R_AX_PCIE_INIT_CFG1, B_AX_RXBD_MODE);
	rtwb_write32_mask(sc, R_AX_PCIE_INIT_CFG1, B_AX_PCIE_MAX_TXDMA_MASK,
	    RTWB_PCI_TX_BURST);
	rtwb_write32_mask(sc, R_AX_PCIE_INIT_CFG1, B_AX_PCIE_MAX_RXDMA_MASK,
	    RTWB_PCI_RX_BURST);
	rtwb_write32(sc, R_AX_PCIE_INIT_CFG1,
	    rtwb_read32(sc, R_AX_PCIE_INIT_CFG1) | B_AX_LATENCY_CONTROL);
	rtwb_write32_mask(sc, R_AX_PCIE_EXP_CTRL, B_AX_MAX_TAG_NUM,
	    RTWB_PCI_TAG_NUM);
	rtwb_write32_mask(sc, R_AX_PCIE_INIT_CFG2, B_AX_WD_ITVL_IDLE,
	    RTWB_PCI_WD_DMA_INTVL);
	rtwb_write32_mask(sc, R_AX_PCIE_INIT_CFG2, B_AX_WD_ITVL_ACT,
	    RTWB_PCI_WD_DMA_INTVL);
	rtwb_write32_set(sc, R_AX_TX_ADDRESS_INFO_MODE_SETTING,
	    B_AX_HOST_ADDR_INFO_8B_SEL);
	rtwb_write32_clr(sc, R_AX_PKTIN_SETTING, B_AX_WD_ADDR_INFO_LENGTH);
}

/* rtw89_pci_enqueue_txwd: back to the tail of the free list. */
static void
rtwb_pci_enqueue_txwd(struct rtwb_tx_ring *ring, int idx)
{
	ring->free_wd[(ring->free_head + ring->free_num) %
	    RTW89_PCI_TXWD_NUM_MAX] = idx;
	ring->free_num++;
}

/* rtw89_pci_dequeue_txwd: the head of the free list, or -1. */
static int
rtwb_pci_dequeue_txwd(struct rtwb_tx_ring *ring)
{
	int idx;

	if (ring->free_num == 0)
		return -1;
	idx = ring->free_wd[ring->free_head];
	ring->free_head = (ring->free_head + 1) % RTW89_PCI_TXWD_NUM_MAX;
	ring->free_num--;
	return idx;
}

/* The frame of a WD page is done with: unmap and free it. */
static void
rtwb_pci_free_txwd_mbuf(struct rtwb_softc *sc, struct rtwb_tx_wd *txwd)
{
	bus_dmamap_sync(sc->sc_dmat, txwd->map, 0, txwd->map->dm_mapsize,
	    BUS_DMASYNC_POSTWRITE);
	bus_dmamap_unload(sc->sc_dmat, txwd->map);
	m_freem(txwd->m);
	txwd->m = NULL;
	ieee80211_release_node(&sc->sc_ic, txwd->ni);
	txwd->ni = NULL;
}

/*
 * rtw89_pci_release_tx_ring (rtw89_pci_release_busy_txwd and
 * rtw89_pci_release_pending_txwd_skb): drop every frame still queued and
 * return all WD pages to the free list.
 */
static void
rtwb_pci_release_tx_ring(struct rtwb_softc *sc, struct rtwb_tx_ring *ring)
{
	struct rtwb_tx_wd *txwd;
	int i;

	for (i = 0; i < RTW89_PCI_TXWD_NUM_MAX; i++) {
		txwd = &ring->wd[i];
		if (!txwd->busy && txwd->m == NULL)
			continue;	/* on the free list */
		txwd->busy = 0;
		if (txwd->m != NULL)
			rtwb_pci_free_txwd_mbuf(sc, txwd);
		rtwb_pci_enqueue_txwd(ring, i);
	}
}

/*
 * rtw89_pci_ops_reset / rtw89_pci_reset_trx_rings: program ring sizes,
 * BD cache allocation and base addresses; restart all indexes at 0. The
 * RX buffers stay attached to their BDs. Queued frames are dropped
 * (rtw89_pci_release_tx_ring); H2C slots need no release
 * (rtw89_pci_release_fwcmd): they are fixed per BD.
 */
void
rtwb_pci_reset(struct rtwb_softc *sc)
{
	struct rtwb_tx_ring *txr;
	struct rtwb_rx_ring *rxr;
	int i;

	for (i = 0; i < RTWB_TXCH_USED; i++) {
		txr = &sc->sc_tx[rtwb_txch[i].ch];
		txr->wp = txr->rp = 0;
		if (txr->wd != NULL)
			rtwb_pci_release_tx_ring(sc, txr);
		rtwb_write16(sc, txr->regs->num, RTWB_TXBD_NUM);
		rtwb_write32(sc, txr->regs->bdram, txr->bdram_val);
		rtwb_write32(sc, txr->regs->desa_l, (uint32_t)txr->bd_pa);
		rtwb_write32(sc, txr->regs->desa_l + 4, 0);
	}
	for (i = 0; i < RTWB_RXCH_NUM; i++) {
		rxr = &sc->sc_rx[i];
		rxr->wp = rxr->rp = 0;
		m_freem(rxr->deliver_m);
		rxr->deliver_m = NULL;
		rxr->deliver_desc.ready = 0;
		rtwb_write16(sc, rxr->regs->num, RTWB_RXBD_NUM);
		rtwb_write32(sc, rxr->regs->desa_l, (uint32_t)rxr->bd_pa);
		rtwb_write32(sc, rxr->regs->desa_l + 4, 0);
	}
}

/* rtw89_pci_rst_bdram_ax */
static int
rtwb_pci_rst_bdram(struct rtwb_softc *sc)
{
	rtwb_write32_set(sc, R_AX_PCIE_INIT_CFG1, B_AX_RST_BDRAM);
	return rtwb_poll32(sc, R_AX_PCIE_INIT_CFG1, B_AX_RST_BDRAM, 0,
	    1, RTW89_PCI_POLL_BDRAM_RST_CNT, NULL);
}

/* rtw89_pci_ops_mac_pre_init_ax, steps that apply to the 8852BE. */
int
rtwb_pci_mac_pre_init(struct rtwb_softc *sc)
{
	int error;

	/* rtw89_pci_l1off_pwroff */
	rtwb_write32_clr(sc, R_AX_PCIE_PS_CTRL, B_AX_L1OFF_PWR_OFF_EN);
	/* rtw89_pci_aphy_pwrcut */
	rtwb_write32_clr(sc, R_AX_SYS_PW_CTRL, B_AX_PSUS_OFF_CAPC_EN);
	/* rtw89_pci_hci_ldo */
	rtwb_write32_set(sc, R_AX_SYS_SDIO_CTRL, B_AX_PCIE_DIS_L2_CTRL_LDO_HCI);
	rtwb_write32_clr(sc, R_AX_SYS_SDIO_CTRL, B_AX_PCIE_DIS_WLSUS_AFT_PDN);

	/* rtw89_pci_dphy_delay */
	error = rtwb_mdio_write16_mask(sc, RAC_REG_REV2, PCIE_PHY_GEN1,
	    BAC_CMU_EN_DLY_MASK, PCIE_DPHY_DLY_25US);
	if (error)
		return error;
	/* rtw89_pci_autok_x */
	error = rtwb_mdio_write16_mask(sc, RAC_REG_FLD_0, PCIE_PHY_GEN1,
	    BAC_AUTOK_N_MASK, PCIE_AUTOK_4);
	if (error)
		return error;
	if ((error = rtwb_pci_auto_refclk_cal_off(sc)) != 0) {
		printf("%s: PCIe refclk calibration failed (%d)\n",
		    DEVNAME(sc), error);
		return error;
	}

	/* rtw89_pci_power_wake_ax(rtwdev, true) */
	rtwb_write32_set(sc, R_AX_HCI_OPT_CTRL, BIT_WAKE_CTRL);
	/* rtw89_pci_set_sic */
	rtwb_write32_clr(sc, R_AX_PCIE_EXP_CTRL, B_AX_SIC_EN_FORCE_CLKREQ);
	rtwb_pci_set_lbc(sc);
	rtwb_pci_set_dbg(sc);
	/* rtw89_pci_set_keep_reg */
	rtwb_write32_set(sc, R_AX_PCIE_INIT_CFG1,
	    B_AX_PCIE_TXRST_KEEP_REG | B_AX_PCIE_RXRST_KEEP_REG);

	rtwb_write32_set(sc, R_AX_PCIE_DMA_STOP1, B_AX_STOP_WPDMA);

	/* Stop DMA, reprogram the rings, then restart with only CH12 on. */
	rtwb_pci_ctrl_dma_all(sc, 0);
	if ((error = rtwb_pci_poll_dma_all_idle(sc)) != 0)
		return error;
	rtwb_pci_clr_idx_all(sc);
	rtwb_pci_mode_op(sc);
	rtwb_pci_reset(sc);
	if ((error = rtwb_pci_rst_bdram(sc)) != 0) {
		printf("%s: BD RAM reset timeout\n", DEVNAME(sc));
		return error;
	}
	/* rtw89_pci_ctrl_txdma_ch_ax(false), _fw_ch_ax(true) */
	rtwb_write32_set(sc, R_AX_PCIE_DMA_STOP1, B_AX_TX_STOP1_MASK_V1);
	rtwb_write32_clr(sc, R_AX_PCIE_DMA_STOP1, B_AX_STOP_CH12);
	rtwb_pci_ctrl_dma_all(sc, 1);
	return 0;
}

/* rtw89_pci_ops_mac_pre_deinit_ax */
void
rtwb_pci_mac_pre_deinit(struct rtwb_softc *sc)
{
	rtwb_write32_clr(sc, R_AX_HCI_OPT_CTRL, BIT_WAKE_CTRL);
}

/* rtw89_pci_dev_ltr_enabled: LTR as enabled by the host in DEVCTL2. */
static int
rtwb_pci_dev_ltr_enabled(struct rtwb_softc *sc)
{
	pcireg_t v;
	int off;

	if (!pci_get_capability(sc->sc_pc, sc->sc_tag, PCI_CAP_PCIEXPRESS,
	    &off, NULL))
		return 0;
	v = pci_conf_read(sc->sc_pc, sc->sc_tag, off + PCI_PCIE_DCSR2);
	return (v & PCI_PCIE_DCSR2_LTREN) != 0;
}

/* rtw89_pci_ltr_is_err_reg_val */
static int
rtwb_pci_ltr_is_err_reg_val(uint32_t v)
{
	return v == 0xffffffff || v == 0xeaeaeaea;
}

/* rtw89_pci_ltr_set(rtwdev, true) */
static int
rtwb_pci_ltr_set(struct rtwb_softc *sc)
{
	if (!rtwb_pci_dev_ltr_enabled(sc))
		return 0;

	if (rtwb_pci_ltr_is_err_reg_val(rtwb_read32(sc, R_AX_LTR_CTRL_0)) ||
	    rtwb_pci_ltr_is_err_reg_val(rtwb_read32(sc, R_AX_LTR_CTRL_1)) ||
	    rtwb_pci_ltr_is_err_reg_val(rtwb_read32(sc,
	    R_AX_LTR_IDLE_LATENCY)) ||
	    rtwb_pci_ltr_is_err_reg_val(rtwb_read32(sc,
	    R_AX_LTR_ACTIVE_LATENCY)))
		return EINVAL;

	rtwb_write32_set(sc, R_AX_LTR_CTRL_0,
	    B_AX_LTR_HW_EN | B_AX_LTR_EN | B_AX_LTR_WD_NOEMP_CHK);
	rtwb_write32_mask(sc, R_AX_LTR_CTRL_0, B_AX_LTR_SPACE_IDX_MASK,
	    PCI_LTR_SPC_500US);
	rtwb_write32_mask(sc, R_AX_LTR_CTRL_0, B_AX_LTR_IDLE_TIMER_IDX_MASK,
	    PCI_LTR_IDLE_TIMER_3_2MS);
	rtwb_write32_mask(sc, R_AX_LTR_CTRL_1, B_AX_LTR_RX0_TH_MASK, 0x28);
	rtwb_write32_mask(sc, R_AX_LTR_CTRL_1, B_AX_LTR_RX1_TH_MASK, 0x28);
	rtwb_write32(sc, R_AX_LTR_IDLE_LATENCY, 0x90039003);
	rtwb_write32(sc, R_AX_LTR_ACTIVE_LATENCY, 0x880b880b);
	return 0;
}

/*
 * rtw89_pci_ops_mac_post_init_ax: once the MAC is initialized, open all
 * TX DMA channels and release PCIe I/O.
 */
int
rtwb_pci_mac_post_init(struct rtwb_softc *sc)
{
	int error;

	if ((error = rtwb_pci_ltr_set(sc)) != 0) {
		printf("%s: PCIe LTR setup failed\n", DEVNAME(sc));
		return error;
	}

	/* ADDR info 8-byte mode */
	rtwb_write32_set(sc, R_AX_TX_ADDRESS_INFO_MODE_SETTING,
	    B_AX_HOST_ADDR_INFO_8B_SEL);
	rtwb_write32_clr(sc, R_AX_PKTIN_SETTING, B_AX_WD_ADDR_INFO_LENGTH);

	/* rtw89_pci_ctrl_txdma_ch_ax(rtwdev, true) */
	rtwb_write32_clr(sc, R_AX_PCIE_DMA_STOP1, B_AX_TX_STOP1_MASK_V1);

	rtwb_write32_clr(sc, R_AX_PCIE_DMA_STOP1,
	    B_AX_STOP_WPDMA | B_AX_STOP_PCIEIO);
	return 0;
}

/*
 * rtw89_pci_suspend (the 8852B branch), with the chip already powered
 * off: let the PCIe registers survive the PERST and link training of
 * the resume.
 */
void
rtwb_pci_suspend(struct rtwb_softc *sc)
{
	rtwb_write32_set(sc, R_AX_RSV_CTRL, B_AX_WLOCK_1C_BIT6);
	rtwb_write32_set(sc, R_AX_RSV_CTRL, B_AX_R_DIS_PRST);
	rtwb_write32_clr(sc, R_AX_RSV_CTRL, B_AX_WLOCK_1C_BIT6);
	rtwb_write32_clr(sc, R_AX_SYS_SDIO_CTRL, B_AX_PCIE_DIS_L2_CTRL_LDO_HCI);
	rtwb_write32_set(sc, R_AX_PCIE_INIT_CFG1,
	    B_AX_PCIE_PERST_KEEP_REG | B_AX_PCIE_TRAIN_KEEP_REG);
}

/*
 * rtw89_pci_resume (the 8852B branch): undo rtwb_pci_suspend and
 * restore the HCI LDO settings. rtw89 then runs rtw89_pci_basic_cfg,
 * as at probe; rtwb leaves the PCIe link settings (ASPM, L1 substates,
 * TLP filter, completion timeout) at their defaults at attach, so it
 * does at resume too. The PCI layer restores the configuration header
 * and MSI before this (pci_resume).
 */
void
rtwb_pci_resume(struct rtwb_softc *sc)
{
	rtwb_write32_set(sc, R_AX_RSV_CTRL, B_AX_WLOCK_1C_BIT6);
	rtwb_write32_clr(sc, R_AX_RSV_CTRL, B_AX_R_DIS_PRST);
	rtwb_write32_clr(sc, R_AX_RSV_CTRL, B_AX_WLOCK_1C_BIT6);
	rtwb_write32_set(sc, R_AX_SYS_SDIO_CTRL, B_AX_PCIE_DIS_L2_CTRL_LDO_HCI);
	rtwb_write32_clr(sc, R_AX_PCIE_INIT_CFG1,
	    B_AX_PCIE_PERST_KEEP_REG | B_AX_PCIE_TRAIN_KEEP_REG);

	/* rtw89_pci_hci_ldo */
	rtwb_write32_set(sc, R_AX_SYS_SDIO_CTRL, B_AX_PCIE_DIS_L2_CTRL_LDO_HCI);
	rtwb_write32_clr(sc, R_AX_SYS_SDIO_CTRL, B_AX_PCIE_DIS_WLSUS_AFT_PDN);

	/*
	 * rtw89_pci_l2_hci_ldo: "Hardware need write the reg twice to
	 * ensure the setting work".
	 */
	if (rtwb_pci_cfg_write8(sc, RTW89_PCIE_RST_MSTATE,
	    RTW89_PCIE_BIT_CFG_RST_MSTATE) != 0 ||
	    rtwb_pci_cfg_write8(sc, RTW89_PCIE_RST_MSTATE,
	    RTW89_PCIE_BIT_CFG_RST_MSTATE) != 0)
		printf("%s: could not reset the PCIe master state\n",
		    DEVNAME(sc));
}

/*
 * Firmware command queue (rtw89_pci_fwcmd_submit). Each CH12 BD owns a
 * fixed buffer slot holding the WD body and the payload. Slots are reused
 * only RTWB_MULTITAG BDs after the hardware reports them done, since
 * multi-tag DMA may still be reading them (rtw89_pci_release_fwcmd).
 */
int
rtwb_pci_h2c_tx(struct rtwb_softc *sc, const void *buf, size_t len, int fwdl)
{
	struct rtwb_tx_ring *ring = &sc->sc_tx[RTWB_TXCH_CH12];
	struct rtwb_tx_bd *bd;
	uint32_t *wd;
	uint8_t *slot;
	bus_addr_t pa;
	int avail;

	if (len > RTWB_H2C_MAX_LEN)
		return EINVAL;

	/* rtw89_pci_reclaim_tx_fwcmd: hardware read index. */
	ring->rp = FIELD_GET(TXBD_HW_IDX_MASK,
	    rtwb_read32(sc, ring->regs->idx));
	if (ring->rp >= RTWB_TXBD_NUM)
		return EIO;
	if (ring->rp > ring->wp)
		avail = ring->rp - ring->wp - 1;
	else
		avail = RTWB_TXBD_NUM - (ring->wp - ring->rp) - 1;
	if (avail <= RTWB_MULTITAG)
		return ENOBUFS;

	slot = sc->sc_h2c_buf.kva + ring->wp * RTWB_H2C_SLOT_SIZE;
	pa = RTWB_DMA_PA(&sc->sc_h2c_buf) + ring->wp * RTWB_H2C_SLOT_SIZE;

	/* rtw89_core_fill_txdesc for an H2C (rtw89_core_tx_update_h2c_info) */
	wd = (uint32_t *)slot;
	memset(wd, 0, RTWB_H2C_DESC_SIZE);
	wd[0] = htole32(FIELD_PREP(RTW89_TXWD_BODY0_CHANNEL_DMA,
	    RTW89_DMA_H2C) | (fwdl ? RTW89_TXWD_BODY0_FW_DL : 0));
	wd[2] = htole32(FIELD_PREP(RTW89_TXWD_BODY2_TXPKT_SIZE, len));
	memcpy(slot + RTWB_H2C_DESC_SIZE, buf, len);
	bus_dmamap_sync(sc->sc_dmat, sc->sc_h2c_buf.map,
	    ring->wp * RTWB_H2C_SLOT_SIZE, RTWB_H2C_SLOT_SIZE,
	    BUS_DMASYNC_PREWRITE);

	bd = &ring->bd[ring->wp];
	bd->length = htole16(RTWB_H2C_DESC_SIZE + len);
	bd->opt = htole16(RTW89_PCI_TXBD_OPT_LS);
	bd->dma = htole32((uint32_t)pa);
	bus_dmamap_sync(sc->sc_dmat, sc->sc_txbd_pool.map,
	    ring->bd_off + ring->wp * sizeof(*bd), sizeof(*bd),
	    BUS_DMASYNC_PREWRITE);

	/* rtw89_pci_tx_bd_ring_update + __rtw89_pci_tx_kick_off */
	ring->wp = (ring->wp + 1) % RTWB_TXBD_NUM;
	rtwb_write16(sc, ring->regs->idx, ring->wp);
	return 0;
}

/* rtw89_pci_get_avail_txbd_num: one BD stays unused to tell full from empty. */
static int
rtwb_pci_get_avail_txbd_num(struct rtwb_tx_ring *ring)
{
	if (ring->rp > ring->wp)
		return ring->rp - ring->wp - 1;
	return RTWB_TXBD_NUM - (ring->wp - ring->rp) - 1;
}

/*
 * rtw89_pci_tx_write and rtw89_pci_txbd_submit for a data ring (all but
 * CH12): take a free WD page, fill it (rtw89_pci_txwd_submit) and point
 * the next BD at it. The frame stays queued on the page until its release
 * report. Called at IPL_NET; on error the caller still owns `m' and `ni'.
 */
int
rtwb_pci_tx_write(struct rtwb_softc *sc, struct mbuf *m,
    struct ieee80211_node *ni, const struct rtwb_tx_desc_info *desc)
{
	struct rtwb_tx_ring *ring = &sc->sc_tx[desc->ch_dma];
	struct rtwb_tx_wd *txwd;
	struct rtwb_tx_bd *bd;
	uint8_t *vaddr;
	uint16_t *txwp;
	struct rtwb_tx_addr_info *txaddr;
	bus_addr_t dma, wd_pa;
	uint32_t txwd_len;
	int idx, error;

	if (ring->wd == NULL)
		return EINVAL;	/* only firmware commands use CH12 */
	if (rtwb_pci_get_avail_txbd_num(ring) == 0) {
		printf("%s: no available TXBD\n", DEVNAME(sc));
		return ENOSPC;
	}
	if ((idx = rtwb_pci_dequeue_txwd(ring)) < 0) {
		printf("%s: no available TXWD\n", DEVNAME(sc));
		return ENOSPC;
	}
	txwd = &ring->wd[idx];

	/*
	 * rtw89_pci_txwd_submit. The address info describes one buffer
	 * (rtw89_pci_fill_txaddr_info), so the frame must be contiguous.
	 */
	error = bus_dmamap_load_mbuf(sc->sc_dmat, txwd->map, m,
	    BUS_DMA_NOWAIT | BUS_DMA_WRITE);
	if (error == EFBIG && m_defrag(m, M_DONTWAIT) == 0)
		error = bus_dmamap_load_mbuf(sc->sc_dmat, txwd->map, m,
		    BUS_DMA_NOWAIT | BUS_DMA_WRITE);
	if (error) {
		printf("%s: failed to map skb dma data\n", DEVNAME(sc));
		rtwb_pci_enqueue_txwd(ring, idx);
		return error;
	}
	dma = txwd->map->dm_segs[0].ds_addr;
	if (dma + m->m_pkthdr.len > (1ULL << 32)) {
		bus_dmamap_unload(sc->sc_dmat, txwd->map);
		rtwb_pci_enqueue_txwd(ring, idx);
		return EFBIG;
	}
	bus_dmamap_sync(sc->sc_dmat, txwd->map, 0, txwd->map->dm_mapsize,
	    BUS_DMASYNC_PREWRITE);

	vaddr = ring->wd_pool.kva + idx * RTWB_TXWD_PAGE_SIZE;
	wd_pa = RTWB_DMA_PA(&ring->wd_pool) + idx * RTWB_TXWD_PAGE_SIZE;
	memset(vaddr, 0, RTWB_TXWD_PAGE_SIZE);

	txwd_len = RTWB_TXWD_BODY_SIZE;
	if (desc->en_wd_info)
		txwd_len += RTWB_TXWD_INFO_SIZE;

	/* struct rtw89_pci_tx_wp_info: seq0 names the page */
	txwp = (uint16_t *)(vaddr + txwd_len);
	txwp[0] = htole16(idx | RTW89_PCI_TXWP_VALID);

	/* rtw89_pci_fill_txaddr_info */
	txaddr = (struct rtwb_tx_addr_info *)(vaddr + txwd_len +
	    RTWB_TXWP_INFO_SIZE);
	txaddr->length = htole16(m->m_pkthdr.len);
	txaddr->option = htole16(RTW89_PCI_ADDR_MSDU_LS | RTW89_PCI_ADDR_NUM(1));
	txaddr->dma = htole32((uint32_t)dma);

	txwd->len = txwd_len + RTWB_TXWP_INFO_SIZE + sizeof(*txaddr);
	rtwb_core_fill_txdesc(desc, vaddr);
	bus_dmamap_sync(sc->sc_dmat, ring->wd_pool.map,
	    idx * RTWB_TXWD_PAGE_SIZE, RTWB_TXWD_PAGE_SIZE,
	    BUS_DMASYNC_PREWRITE);
	txwd->m = m;
	txwd->ni = ni;

	/* rtw89_pci_txbd_submit: the page joins busy_pages */
	txwd->busy = 1;
	ring->bd_wd[ring->wp] = idx;
	bd = &ring->bd[ring->wp];
	bd->opt = htole16(RTW89_PCI_TXBD_OPT_LS);
	bd->length = htole16(txwd->len);
	bd->dma = htole32((uint32_t)wd_pa);
	bus_dmamap_sync(sc->sc_dmat, sc->sc_txbd_pool.map,
	    ring->bd_off + ring->wp * sizeof(*bd), sizeof(*bd),
	    BUS_DMASYNC_PREWRITE);

	/* rtw89_pci_tx_bd_ring_update */
	ring->wp = (ring->wp + 1) % RTWB_TXBD_NUM;
	return 0;
}

/* rtw89_pci_ops_tx_kick_off: hand the filled BDs to the hardware. */
void
rtwb_pci_tx_kick_off(struct rtwb_softc *sc, int txch)
{
	struct rtwb_tx_ring *ring = &sc->sc_tx[txch];

	rtwb_write16(sc, ring->regs->idx, ring->wp);
}

/*
 * rtw89_pci_reclaim_txbd: BDs the hardware has fetched since the last
 * call (rtw89_pci_txbd_recalc). Their WD pages leave busy_pages and are
 * freed if the firmware has already released their frames.
 */
static void
rtwb_pci_reclaim_txbd(struct rtwb_softc *sc, struct rtwb_tx_ring *ring)
{
	struct rtwb_tx_wd *txwd;
	uint32_t cur_rp;
	int cnt, idx;

	cur_rp = FIELD_GET(TXBD_HW_IDX_MASK, rtwb_read32(sc, ring->regs->idx));
	if (cur_rp >= RTWB_TXBD_NUM)
		return;
	if ((int)cur_rp >= ring->rp)
		cnt = cur_rp - ring->rp;
	else
		cnt = RTWB_TXBD_NUM - (ring->rp - cur_rp);

	for (; cnt > 0; cnt--) {
		idx = ring->bd_wd[ring->rp];
		ring->rp = (ring->rp + 1) % RTWB_TXBD_NUM;
		txwd = &ring->wd[idx];
		if (!txwd->busy) {
			printf("%s: No busy txwd pages available\n",
			    DEVNAME(sc));
			ring->rp = cur_rp;
			break;
		}
		txwd->busy = 0;

		/* this skb has been freed by RPP */
		if (txwd->m == NULL)
			rtwb_pci_enqueue_txwd(ring, idx);
	}
}

/*
 * rtw89_pci_ops_flush_queues(drop = true): wait briefly for the hardware
 * to fetch every data BD queued so far (__pci_flush_txch). The firmware
 * command queue is skipped, as in rtw89.
 */
void
rtwb_pci_flush_queues(struct rtwb_softc *sc)
{
	struct rtwb_tx_ring *ring;
	uint32_t cur_rp;
	int i, n;

	for (i = 0; i < RTWB_TXCH_USED; i++) {
		if (rtwb_txch[i].ch == RTWB_TXCH_CH12)
			continue;
		ring = &sc->sc_tx[rtwb_txch[i].ch];
		for (n = 0; n < 60; n++) {
			cur_rp = FIELD_GET(TXBD_HW_IDX_MASK,
			    rtwb_read32(sc, ring->regs->idx));
			if (cur_rp == ring->wp)
				break;
			delay(1);
		}
	}
}

/*
 * rtw89_pci_ops_deinit: let the chip sleep, stop the DMA engines and
 * clear all ring indexes. rtw89_pci_ltr_set(false) does nothing.
 */
void
rtwb_pci_deinit(struct rtwb_softc *sc)
{
	/* rtw89_pci_power_wake_ax(rtwdev, false) */
	rtwb_write32_clr(sc, R_AX_HCI_OPT_CTRL, BIT_WAKE_CTRL);
	rtwb_pci_ctrl_dma_all(sc, 0);
	rtwb_pci_clr_idx_all(sc);
}

/*
 * Interrupts (rtw89_pci_config_intr_mask, rtw89_pci_enable_intr,
 * rtw89_pci_disable_intr, rtw89_pci_recognize_intrs).
 */

/* rtw89_pci_config_intr_mask, outside of error recovery */
void
rtwb_pci_config_intr_mask(struct rtwb_softc *sc)
{
	sc->sc_halt_c2h_intrs = B_AX_HALT_C2H_INT_EN;
	sc->sc_intrs[0] = B_AX_TXDMA_STUCK_INT_EN | B_AX_RXDMA_INT_EN |
	    B_AX_RXP1DMA_INT_EN | B_AX_RPQDMA_INT_EN |
	    B_AX_RXDMA_STUCK_INT_EN | B_AX_RDU_INT_EN |
	    B_AX_RPQBD_FULL_INT_EN | B_AX_HS0ISR_IND_INT_EN;
	sc->sc_intrs[1] = B_AX_HC10ISR_IND_INT_EN;
}

static void
rtwb_pci_enable_intr(struct rtwb_softc *sc)
{
	rtwb_write32(sc, R_AX_HIMR0, sc->sc_halt_c2h_intrs);
	rtwb_write32(sc, R_AX_PCIE_HIMR00, sc->sc_intrs[0]);
	rtwb_write32(sc, R_AX_PCIE_HIMR10, sc->sc_intrs[1]);
}

static void
rtwb_pci_disable_intr(struct rtwb_softc *sc)
{
	rtwb_write32(sc, R_AX_HIMR0, 0);
	rtwb_write32(sc, R_AX_PCIE_HIMR00, 0);
	rtwb_write32(sc, R_AX_PCIE_HIMR10, 0);
}

/* rtw89_pci_ops_start: rtw89_pci_enable_intr_lock */
void
rtwb_pci_start(struct rtwb_softc *sc)
{
	int s = splnet();

	sc->sc_intr_running = 1;
	rtwb_pci_enable_intr(sc);
	splx(s);
}

/*
 * rtw89_pci_ops_stop: rtw89_pci_disable_intr_lock, then wait for a
 * handler that may still be running (synchronize_irq).
 */
void
rtwb_pci_stop(struct rtwb_softc *sc)
{
	int s = splnet();

	sc->sc_intr_running = 0;
	rtwb_pci_disable_intr(sc);
	splx(s);
	intr_barrier(sc->sc_ih);
}

/* rtw89_pci_isr_rxd_unavail */
static void
rtwb_pci_isr_rxd_unavail(struct rtwb_softc *sc)
{
	struct rtwb_rx_ring *ring;
	uint32_t reg_idx, hw_idx, host_idx;
	int i;

	for (i = 0; i < RTWB_RXCH_NUM; i++) {
		ring = &sc->sc_rx[i];
		reg_idx = rtwb_read32(sc, ring->regs->idx);
		hw_idx = FIELD_GET(TXBD_HW_IDX_MASK, reg_idx);
		host_idx = FIELD_GET(TXBD_HOST_IDX_MASK, reg_idx);
		if ((hw_idx + 1) % RTWB_RXBD_NUM == host_idx)
			DPRINTF(("%s: %d RXD unavailable\n", DEVNAME(sc), i));
		DPRINTF(("%s: %d RXD unavailable, idx=0x%08x, len=%d\n",
		    DEVNAME(sc), i, reg_idx, RTWB_RXBD_NUM));
	}
}

/*
 * Receive rings (rtw89_pci_poll_rxq_dma, rtw89_pci_poll_rpq_dma). On the
 * 8852BE the RX BDs are in packet mode: the hardware writes a 4-byte
 * struct rtw89_pci_rxbd_info at the start of each buffer, followed by the
 * RX descriptor and the payload. check_rx_tag, no_rxbd_fs and
 * rx_ring_eq_is_full are all false (rtw8852b_pci_info).
 */
#define RTWB_RXBD_INFO_SIZE	4	/* struct rtw89_pci_rxbd_info */
#define RTWB_RPP_SIZE		4	/* struct rtw89_pci_rpp_fmt */

struct rtwb_rxbd_info {			/* struct rtw89_pci_rx_info */
	int		fs;
	int		ls;
	uint32_t	len;
};

/*
 * rtw89_pci_rxbd_recalc: BDs the hardware has filled since `wp'. An
 * index beyond the ring (a dead register reads all-ones) counts as none.
 */
static uint32_t
rtwb_pci_rxbd_recalc(struct rtwb_softc *sc, struct rtwb_rx_ring *ring)
{
	uint32_t cur_rp;

	cur_rp = FIELD_GET(TXBD_HW_IDX_MASK, rtwb_read32(sc, ring->regs->idx));
	if (cur_rp >= RTWB_RXBD_NUM)
		return 0;
	ring->rp = cur_rp;
	if (cur_rp >= ring->wp)
		return cur_rp - ring->wp;
	return RTWB_RXBD_NUM - (ring->wp - cur_rp);
}

/* rtw89_pci_rxbd_increase */
static void
rtwb_pci_rxbd_increase(struct rtwb_rx_ring *ring, uint32_t cnt)
{
	ring->wp = (ring->wp + cnt) % RTWB_RXBD_NUM;
}

/*
 * rtw89_pci_sync_skb_for_cpu + rtw89_pci_rxbd_info_update: returns the
 * buffer of BD `wp' and its RX BD info.
 */
static const uint8_t *
rtwb_pci_rx_sync_for_cpu(struct rtwb_softc *sc, struct rtwb_rx_ring *ring,
    struct rtwb_rxbd_info *ri)
{
	struct rtwb_rx_data *data = &ring->data[ring->wp];
	const uint8_t *buf;
	uint32_t info;

	bus_dmamap_sync(sc->sc_dmat, data->map, 0, RTWB_RX_BUF_SIZE,
	    BUS_DMASYNC_POSTREAD);
	buf = mtod(data->m, const uint8_t *);
	info = lemtoh32((const uint32_t *)buf);
	ri->fs = (info & RTW89_PCI_RXBD_FS) != 0;
	ri->ls = (info & RTW89_PCI_RXBD_LS) != 0;
	ri->len = FIELD_GET(RTW89_PCI_RXBD_WRITE_SIZE, info);
	return buf;
}

/* rtw89_pci_sync_skb_for_device */
static void
rtwb_pci_rx_sync_for_device(struct rtwb_softc *sc, struct rtwb_rx_ring *ring)
{
	bus_dmamap_sync(sc->sc_dmat, ring->data[ring->wp].map, 0,
	    RTWB_RX_BUF_SIZE, BUS_DMASYNC_PREREAD);
}

/*
 * rtw89_skb_put_rx_data: append the BD's data, from `offset' on, to the
 * frame being assembled. Unlike rtw89, refuses to read past the buffer.
 */
static int
rtwb_pci_put_rx_data(struct rtwb_softc *sc, const struct rtwb_rxbd_info *ri,
    struct mbuf *m, const uint8_t *buf, uint32_t offset,
    const struct rtwb_rx_desc_info *desc)
{
	uint32_t copy_len = ri->len - offset;

	if ((uint32_t)m_trailingspace(m) < copy_len) {
		DPRINTF(("%s: invalid rx data length bd_len=%u desc_len=%u "
		    "offset=%u (fs=%d ls=%d)\n", DEVNAME(sc), ri->len,
		    desc->pkt_size, offset, ri->fs, ri->ls));
		/* The length of a single segment frame is pkt_size. */
		if (!ri->fs || !ri->ls) {
			printf("%s: drop rx data due to invalid length\n",
			    DEVNAME(sc));
			return EINVAL;
		}
		copy_len = desc->pkt_size;
	}
	if (offset > RTWB_RX_BUF_SIZE || copy_len > RTWB_RX_BUF_SIZE - offset ||
	    (uint32_t)m_trailingspace(m) < copy_len)
		return EINVAL;

	memcpy(mtod(m, uint8_t *) + m->m_len, buf + offset, copy_len);
	m->m_len += copy_len;
	m->m_pkthdr.len += copy_len;
	return 0;
}

/*
 * rtw89_pci_rxbd_deliver_skbs: consume one BD. The first segment of a
 * frame carries the RX descriptor; the last hands the frame to rtwb_rx().
 */
static void
rtwb_pci_rxbd_deliver_one(struct rtwb_softc *sc, struct rtwb_rx_ring *ring)
{
	struct rtwb_rx_desc_info *desc = &ring->deliver_desc;
	struct mbuf *new = ring->deliver_m;
	struct rtwb_rxbd_info ri;
	const uint8_t *buf;
	uint32_t offset;

	buf = rtwb_pci_rx_sync_for_cpu(sc, ring, &ri);

	if (!ri.fs || !ri.ls)
		DPRINTF(("%s: unexpected fs/ls=%d/%d len=%u new->len=%d\n",
		    DEVNAME(sc), ri.fs, ri.ls, ri.len,
		    new != NULL ? new->m_len : 0));

	if (ri.fs) {
		if (new != NULL) {
			DPRINTF(("%s: frame should not be ready before first "
			    "segment start\n", DEVNAME(sc)));
			goto err_sync;
		}
		if (desc->ready) {
			printf("%s: desc info should not be ready before "
			    "first segment start\n", DEVNAME(sc));
			goto err_sync;
		}
		rtwb_query_rxdesc(desc, buf, RTWB_RXBD_INFO_SIZE);

		new = MCLGETL(NULL, M_DONTWAIT, desc->pkt_size);
		if (new == NULL)
			goto err_sync;
		new->m_len = 0;		/* m_gethdr leaves it unset */
		ring->deliver_m = new;

		/* first segment has RX desc */
		offset = desc->offset + desc->rxd_len;
	} else {
		offset = RTWB_RXBD_INFO_SIZE;
		if (new == NULL) {
			DPRINTF(("%s: no last frame\n", DEVNAME(sc)));
			goto err_sync;
		}
	}
	if (rtwb_pci_put_rx_data(sc, &ri, new, buf, offset, desc) != 0)
		goto err_sync;
	rtwb_pci_rx_sync_for_device(sc, ring);
	rtwb_pci_rxbd_increase(ring, 1);

	if (!desc->ready) {
		printf("%s: no rx desc information\n", DEVNAME(sc));
		goto err_free;
	}
	if (ri.ls) {
		rtwb_rx(sc, desc, new);
		ring->deliver_m = NULL;
		desc->ready = 0;
	}
	return;

err_sync:
	rtwb_pci_rx_sync_for_device(sc, ring);
	rtwb_pci_rxbd_increase(ring, 1);
err_free:
	sc->sc_stats.rx_err++;
	m_freem(new);
	ring->deliver_m = NULL;
	desc->ready = 0;
}

/*
 * rtw89_pci_poll_rxq_dma / rtw89_pci_rxbd_deliver: everything the
 * hardware has filled is processed at once (NAPI would stop at its
 * budget and poll again), then the BDs are returned to the hardware.
 */
static uint32_t
rtwb_pci_poll_rxq(struct rtwb_softc *sc)
{
	struct rtwb_rx_ring *ring = &sc->sc_rx[RTWB_RXCH_RXQ];
	uint32_t cnt, n;

	n = cnt = rtwb_pci_rxbd_recalc(sc, ring);
	if (cnt == 0)
		return 0;
	while (cnt--)
		rtwb_pci_rxbd_deliver_one(sc, ring);
	rtwb_write16(sc, ring->regs->idx, ring->wp);
	rtwb_rx_input(sc);
	return n;
}

/*
 * rtw89_pci_recalc_int_mit: under high traffic outside scans, an RX
 * interrupt waits for half a ring of frames or 2 ms; otherwise every
 * frame interrupts.
 */
void
rtwb_pci_recalc_int_mit(struct rtwb_softc *sc)
{
	struct rtwb_traffic_stats *stats = &sc->sc_tfc;
	uint32_t val = 0;

	if (!sc->sc_scan.scanning &&
	    (stats->tx_tfc_lv >= RTW89_TFC_HIGH ||
	    stats->rx_tfc_lv >= RTW89_TFC_HIGH))
		val = B_AX_RXMIT_RXP2_SEL | B_AX_RXMIT_RXP1_SEL |
		    FIELD_PREP(B_AX_RXCOUNTER_MATCH_MASK, RTWB_RXBD_NUM / 2) |
		    FIELD_PREP(B_AX_RXTIMER_UNIT_MASK, AX_RXTIMER_UNIT_64US) |
		    FIELD_PREP(B_AX_RXTIMER_MATCH_MASK, 2048 / 64);

	rtwb_write32(sc, R_AX_INT_MIT_RX, val);
}

/*
 * rtw89_pci_release_txwd_skb: the firmware is done with the frame on a WD
 * page. The page is freed now, or when its BD is reclaimed.
 */
static void
rtwb_pci_release_txwd_skb(struct rtwb_softc *sc, struct rtwb_tx_ring *ring,
    int txch, uint16_t seq, uint8_t tx_status)
{
	struct ifnet *ifp = &sc->sc_ic.ic_if;
	struct rtwb_tx_wd *txwd = &ring->wd[seq];

	if (txwd->busy) {
		rtwb_pci_reclaim_txbd(sc, ring);
		if (txwd->busy)
			printf("%s: queue %d txwd %d is not idle\n",
			    DEVNAME(sc), txch, seq);
	}

	/* A page that is free already has no frame to release. */
	if (txwd->m == NULL)
		return;

	/* rtw89_pci_tx_status */
	if (tx_status == RTW89_TX_DONE)
		sc->sc_stats.tx_acked++;
	else {
		ifp->if_oerrors++;
		switch (tx_status) {
		case RTW89_TX_RETRY_LIMIT:
			sc->sc_stats.tx_retry_lmt++;
			break;
		case RTW89_TX_LIFE_TIME:
			sc->sc_stats.tx_life_time++;
			break;
		case RTW89_TX_MACID_DROP:
			sc->sc_stats.tx_mac_id_drop++;
			break;
		default:
			printf("%s: invalid TX status %x\n", DEVNAME(sc),
			    tx_status);
			break;
		}
	}
	rtwb_pci_free_txwd_mbuf(sc, txwd);

	if (!txwd->busy)
		rtwb_pci_enqueue_txwd(ring, seq);
}

/* rtw89_pci_release_rpp: a TX release report (struct rtw89_pci_rpp_fmt). */
static void
rtwb_pci_release_rpp(struct rtwb_softc *sc, const uint8_t *rpp)
{
	uint32_t w = lemtoh32((const uint32_t *)rpp);
	uint16_t seq = FIELD_GET(RTW89_PCI_RPP_SEQ, w);
	int txch = rtwb_core_get_ch_dma(sc, FIELD_GET(RTW89_PCI_RPP_QSEL, w));

	sc->sc_stats.rpp++;
	if (txch >= RTWB_TXCH_NUM || sc->sc_tx[txch].wd == NULL) {
		printf("%s: should no release report on txch %d\n",
		    DEVNAME(sc), txch);
		return;
	}
	if (seq >= RTW89_PCI_TXWD_NUM_MAX) {
		printf("%s: invalid seq %d\n", DEVNAME(sc), seq);
		return;
	}
	rtwb_pci_release_txwd_skb(sc, &sc->sc_tx[txch], txch, seq,
	    FIELD_GET(RTW89_PCI_RPP_TX_STATUS, w));
}

/*
 * rtw89_pci_release_tx_skbs: one RPQ BD holds an RX descriptor and a
 * series of release reports. Returns the number of BDs consumed.
 */
static int
rtwb_pci_release_tx_one(struct rtwb_softc *sc, struct rtwb_rx_ring *ring)
{
	struct rtwb_rx_desc_info desc;
	struct rtwb_rxbd_info ri;
	const uint8_t *buf;
	uint32_t offset;

	buf = rtwb_pci_rx_sync_for_cpu(sc, ring, &ri);
	if (!ri.fs || !ri.ls || ri.len > RTWB_RX_BUF_SIZE) {
		printf("%s: cannot process RP frame not set FS/LS\n",
		    DEVNAME(sc));
		rtwb_pci_rx_sync_for_device(sc, ring);
		return 0;
	}

	memset(&desc, 0, sizeof(desc));
	rtwb_query_rxdesc(&desc, buf, RTWB_RXBD_INFO_SIZE);

	/* first segment has RX desc */
	for (offset = desc.offset + desc.rxd_len;
	    offset + RTWB_RPP_SIZE <= ri.len; offset += RTWB_RPP_SIZE)
		rtwb_pci_release_rpp(sc, buf + offset);

	rtwb_pci_rx_sync_for_device(sc, ring);
	rtwb_pci_rxbd_increase(ring, 1);
	return 1;
}

/*
 * rtw89_pci_poll_rpq_dma / rtw89_pci_release_tx. Returns the number of
 * BDs that were pending.
 */
static uint32_t
rtwb_pci_poll_rpq(struct rtwb_softc *sc)
{
	struct rtwb_rx_ring *ring = &sc->sc_rx[RTWB_RXCH_RPQ];
	uint32_t cnt, n;

	n = cnt = rtwb_pci_rxbd_recalc(sc, ring);
	if (cnt == 0)
		return 0;
	while (cnt) {
		if (rtwb_pci_release_tx_one(sc, ring) == 0) {
			printf("%s: failed to release TX skbs\n", DEVNAME(sc));
			/* skip the rest RXBD bufs */
			rtwb_pci_rxbd_increase(ring, cnt);
			break;
		}
		cnt--;
	}
	rtwb_write16(sc, ring->regs->idx, ring->wp);
	return n;
}

/*
 * __rtw89_pci_check_and_reclaim_tx_resource: how many more frames a data
 * ring takes. When it is out of BDs or WD pages, pending release reports
 * and fetched BDs are processed first. Called at IPL_NET.
 */
int
rtwb_pci_check_and_reclaim_tx_resource(struct rtwb_softc *sc, int txch)
{
	struct rtwb_tx_ring *ring = &sc->sc_tx[txch];
	int bd_cnt, wd_cnt;

	bd_cnt = rtwb_pci_get_avail_txbd_num(ring);
	wd_cnt = ring->free_num;
	if (wd_cnt == 0 || bd_cnt == 0) {
		if (rtwb_pci_poll_rpq(sc) == 0 && wd_cnt == 0)
			return 0;
		if (rtwb_pci_get_avail_txbd_num(ring) == 0)
			rtwb_pci_reclaim_txbd(sc, ring);
	}
	return MIN(rtwb_pci_get_avail_txbd_num(ring), ring->free_num);
}

/*
 * Interrupt handler: rtw89_pci_interrupt_handler masks the interrupts,
 * rtw89_pci_interrupt_threadfn acknowledges them and rtw89_pci_napi_poll
 * drains both RX rings and unmasks them again. Here the three run in one
 * go at IPL_NET. The interrupt is claimed only if the chip raised it or
 * a ring had work.
 */
int
rtwb_pci_intr(void *arg)
{
	struct rtwb_softc *sc = arg;
	uint32_t halt_c2h, isrs0, isrs1, work;

	if (!sc->sc_intr_running)
		return 0;
	/* All ones: the device no longer answers (removed or powered off). */
	if (rtwb_read32(sc, R_AX_HISR0) == 0xffffffff)
		return 0;
	rtwb_pci_disable_intr(sc);
	sc->sc_stats.intr++;

	/* rtw89_pci_recognize_intrs */
	halt_c2h = rtwb_read32(sc, R_AX_HISR0) & sc->sc_halt_c2h_intrs;
	isrs0 = rtwb_read32(sc, R_AX_PCIE_HISR00) & sc->sc_intrs[0];
	isrs1 = rtwb_read32(sc, R_AX_PCIE_HISR10) & sc->sc_intrs[1];
	rtwb_write32(sc, R_AX_HISR0, halt_c2h);
	rtwb_write32(sc, R_AX_PCIE_HISR00, isrs0);
	rtwb_write32(sc, R_AX_PCIE_HISR10, isrs1);

	if (isrs0 & B_AX_RDU_INT) {
		sc->sc_stats.rx_rdu++;
		rtwb_pci_isr_rxd_unavail(sc);
	}
	/*
	 * Error recovery (rtw89_ser_notify) is not ported. The watchdog
	 * timeout rtw89 also tests for is not in the mask on AX chips.
	 */
	if (halt_c2h & B_AX_HALT_C2H_INT_EN)
		printf("%s: firmware halted, error 0x%08x\n", DEVNAME(sc),
		    rtwb_read32(sc, R_AX_HALT_C2H));

	/* rtw89_pci_napi_poll */
	rtwb_write32(sc, R_AX_PCIE_HISR00,
	    B_AX_RPQDMA_INT | B_AX_RPQBD_FULL_INT);
	work = rtwb_pci_poll_rpq(sc);
	if (work != 0)
		rtwb_tx_resume(sc);
	rtwb_write32(sc, R_AX_PCIE_HISR00,
	    B_AX_RXP1DMA_INT | B_AX_RXDMA_INT | B_AX_RDU_INT);
	work += rtwb_pci_poll_rxq(sc);

	if (sc->sc_intr_running)
		rtwb_pci_enable_intr(sc);
	return (halt_c2h | isrs0 | isrs1 | work) != 0;
}
