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

#ifndef _IF_RTWBVAR_H_
#define _IF_RTWBVAR_H_

/*
 * Chip constants (Linux rtw89: rtw8852b_chip_info).
 */
#define RTWB_EFUSE_PHY_SIZE	1216
#define RTWB_EFUSE_LOG_SIZE	2048
#define RTWB_EFUSE_SEC_CTRL	4
#define RTWB_EFUSE_DAV_PHY_SIZE	96
#define RTWB_EFUSE_DAV_LOG_SIZE	16
#define RTWB_PHYCAP_ADDR	0x580
#define RTWB_PHYCAP_SIZE	128
#define RTWB_RF_PATH_NUM	2
/* Phycap byte marking a factory power calibration (PWR_K_CHK_*). */
#define RTWB_PWR_K_CHK_OFFSET	0x5e9
#define RTWB_PWR_K_CHK_VALUE	0xaa

/* Chip cut versions (R_AX_SYS_CFG1 B_AX_CHIP_VER_MASK). */
#define RTWB_CHIP_CAV		0
#define RTWB_CHIP_CBV		1

struct rtwb_efuse {
	int		valid;		/* autoload succeeded */
	int		power_k_valid;	/* factory power calibration present */
	uint8_t		addr[ETHER_ADDR_LEN];
	uint8_t		rfe_type;
	uint8_t		xtal_cap;
	uint8_t		country_code[2];
	/* Raw maps, kept for later parsing (TSSI, gain offsets, trims). */
	uint8_t		log_map[RTWB_EFUSE_LOG_SIZE + RTWB_EFUSE_DAV_LOG_SIZE];
	uint8_t		phycap_map[RTWB_PHYCAP_SIZE];
};

struct rtwb_fw_secure {
	int		secure_boot;
};

/*
 * Firmware (rtw89 fw.c). The file is a container ("MFW") holding images
 * for several chip cuts; we keep the whole file and point at the image
 * that matches our cut.
 */
#define RTWB_FW_NAME		"rtw8852b_fw-2.bin"

struct rtwb_fw_section {
	uint32_t	type;
	uint32_t	len;
	uint32_t	dladdr;
	const uint8_t	*addr;
};

/*
 * PHY register table (struct rtw89_phy_table). The register pairs live in
 * a firmware file element and stay little-endian; the file is kept for
 * the lifetime of the device, so tables point into it.
 */
struct rtwb_reg2_def {			/* struct rtw89_reg2_def */
	uint32_t	addr;
	uint32_t	data;
};

struct rtwb_phy_table {
	const struct rtwb_reg2_def *regs;	/* NULL: element absent */
	uint32_t	n_regs;
	int		rf_path;		/* radio tables only */
};

struct rtwb_fw_elm_info {		/* struct rtw89_fw_elm_info */
	struct rtwb_phy_table bb_tbl;
	struct rtwb_phy_table bb_gain;
	struct rtwb_phy_table rf_radio[RTWB_RF_PATH_NUM];
	struct rtwb_phy_table rf_nctl;
};

struct rtwb_fw {
	u_char		*file;		/* whole firmware file */
	size_t		filesize;
	const uint8_t	*img;		/* image for our chip cut */
	size_t		imgsize;
	uint8_t		ver[4];		/* major, minor, sub, idx */
	uint32_t	hdr_len;	/* header incl. dynamic part */
	uint32_t	dyn_hdr_len;
	uint32_t	part_size;	/* download chunk size */
	int		nsections;
	struct rtwb_fw_section sections[10];	/* FWDL_SECTION_MAX_NUM */
	struct rtwb_fw_elm_info elm;	/* PHY tables from file elements */
};

/*
 * PCIe DMA (rtw89 pci.c). Channel numbers follow enum rtw89_tx_channel;
 * the 8852BE has ACH0-3, CH8/9 (band 0 management/high queue) and CH12
 * (firmware command queue).
 */
#define RTWB_TXCH_ACH0		0
#define RTWB_TXCH_ACH1		1
#define RTWB_TXCH_ACH2		2
#define RTWB_TXCH_ACH3		3
#define RTWB_TXCH_CH8		8
#define RTWB_TXCH_CH9		9
#define RTWB_TXCH_CH12		12
#define RTWB_TXCH_NUM		13	/* index space; 7 channels in use */
#define RTWB_TXCH_USED		7

#define RTWB_RXCH_RXQ		0	/* received frames and C2H */
#define RTWB_RXCH_RPQ		1	/* TX completion reports */
#define RTWB_RXCH_NUM		2

#define RTWB_TXBD_NUM		256	/* RTW89_PCI_TXBD_NUM_MAX */
#define RTWB_RXBD_NUM		256	/* RTW89_PCI_RXBD_NUM_MAX */
#define RTWB_RX_BUF_SIZE	(11454 + 40 + 4)	/* RTW89_PCI_RX_BUF_SIZE */
/* Completed buffers the DMA engine may still read (RTW89_PCI_MULTITAG). */
#define RTWB_MULTITAG		8

/* H2C: 24-byte WD body (struct rtw89_txwd_body) + payload, one slot each. */
#define RTWB_H2C_DESC_SIZE	24
#define RTWB_H2C_SLOT_SIZE	2048
#define RTWB_H2C_MAX_LEN	(RTWB_H2C_SLOT_SIZE - RTWB_H2C_DESC_SIZE)

struct rtwb_tx_bd {			/* struct rtw89_pci_tx_bd_32 */
	uint16_t	length;
	uint16_t	opt;
	uint32_t	dma;
} __packed;

struct rtwb_rx_bd {			/* struct rtw89_pci_rx_bd_32 */
	uint16_t	buf_size;
	uint16_t	opt;
	uint32_t	dma;
} __packed;

struct rtwb_dmamem {
	bus_dmamap_t		map;
	bus_dma_segment_t	seg;
	bus_size_t		size;
	caddr_t			kva;
};
#define RTWB_DMA_KVA(dm)	((void *)(dm)->kva)
#define RTWB_DMA_PA(dm)		((dm)->map->dm_segs[0].ds_addr)

struct rtwb_ch_regs {
	uint32_t	num;		/* ring length */
	uint32_t	idx;		/* host write / hw read index */
	uint32_t	bdram;		/* on-chip BD cache allocation (TX) */
	uint32_t	desa_l;		/* ring base address, low (+4: high) */
};

struct rtwb_tx_ring {
	const struct rtwb_ch_regs *regs;
	uint32_t	bdram_val;
	struct rtwb_tx_bd *bd;
	bus_addr_t	bd_pa;
	bus_size_t	bd_off;		/* offset in the TX BD pool */
	int		wp;		/* next BD the host fills */
	int		rp;		/* next BD the hardware completes */
};

struct rtwb_rx_data {
	struct mbuf	*m;
	bus_dmamap_t	map;
};

struct rtwb_rx_ring {
	const struct rtwb_ch_regs *regs;
	struct rtwb_rx_bd *bd;
	bus_addr_t	bd_pa;
	bus_size_t	bd_off;		/* offset in the RX BD pool */
	int		wp;
	int		rp;
	struct rtwb_rx_data data[RTWB_RXBD_NUM];
};

/*
 * PHY (rtw89 phy.c). DBCC is never enabled on AX chips (rtw89_core_init),
 * so there is only PHY_0 / MAC_0 and the *_idx variants of rtw89's
 * accessors reduce to the plain ones.
 */
#define RTWB_PHY_CR_BASE	0x10000	/* rtw89_phy_gen_ax.cr_base */

/* struct rtw89_phy_bb_gain_info, filled from the BB gain table. */
struct rtwb_bb_gain_info {
	int8_t	lna_gain[RTW89_BB_GAIN_BAND_NR][RF_PATH_MAX][LNA_GAIN_NUM];
	int8_t	tia_gain[RTW89_BB_GAIN_BAND_NR][RF_PATH_MAX][TIA_GAIN_NUM];
	int8_t	lna_gain_bypass[RTW89_BB_GAIN_BAND_NR][RF_PATH_MAX]
		    [LNA_GAIN_NUM];
	int8_t	lna_op1db[RTW89_BB_GAIN_BAND_NR][RF_PATH_MAX][LNA_GAIN_NUM];
	int8_t	tia_lna_op1db[RTW89_BB_GAIN_BAND_NR][RF_PATH_MAX]
		    [LNA_GAIN_NUM + 1];		/* TIA0_LNA0~6 + TIA1_LNA6 */
	int8_t	rpl_ofst_20[RTW89_BB_GAIN_BAND_NR][RF_PATH_MAX];
	int8_t	rpl_ofst_40[RTW89_BB_GAIN_BAND_NR][RF_PATH_MAX]
		    [RTW89_BB_RXSC_NUM_40];
	int8_t	rpl_ofst_80[RTW89_BB_GAIN_BAND_NR][RF_PATH_MAX]
		    [RTW89_BB_RXSC_NUM_80];
	int8_t	rpl_ofst_160[RTW89_BB_GAIN_BAND_NR][RF_PATH_MAX]
		    [RTW89_BB_RXSC_NUM_160];
};

/*
 * RF registers written through the table are also handed to the firmware
 * (struct rtw89_fw_h2c_rf_reg_info), in pages of one H2C each.
 */
struct rtwb_rf_reg_info {
	int		rf_path;
	uint32_t	h2c[RTW89_H2C_RF_PAGE_NUM][RTW89_H2C_RF_PAGE_SIZE];
	uint16_t	curr_idx;
};

struct rtwb_softc {
	struct device		sc_dev;

	pci_chipset_tag_t	sc_pc;
	pcitag_t		sc_tag;
	bus_dma_tag_t		sc_dmat;
	bus_space_tag_t		sc_st;
	bus_space_handle_t	sc_sh;
	bus_size_t		sc_sz;

	int			sc_flags;
#define RTWB_F_POWERON		0x0001
#define RTWB_F_PROBE_DONE	0x0002

	uint8_t			sc_cv;		/* chip cut version */
	uint8_t			sc_acv;		/* analog cut version */

	struct rtwb_efuse	sc_efuse;
	struct rtwb_fw_secure	sc_fw_sec;
	struct rtwb_fw		sc_fw;
	uint8_t			sc_h2c_seq;
	uint8_t			sc_h2c_counter;	/* H2C register messages */
	uint8_t			sc_c2h_counter;	/* C2H register messages */

	/* PHY capabilities reported by firmware (rtw89_hal). */
	uint8_t			sc_tx_nss;
	uint8_t			sc_rx_nss;
	uint8_t			sc_antenna_tx;	/* RF_A/RF_B mask, 0: both */
	uint8_t			sc_antenna_rx;
	int			sc_tx_path_div;

	struct rtwb_dmamem	sc_txbd_pool;	/* BD rings of all TX channels */
	struct rtwb_dmamem	sc_rxbd_pool;	/* BD rings of both RX channels */
	struct rtwb_dmamem	sc_h2c_buf;	/* one slot per CH12 BD */
	struct rtwb_tx_ring	sc_tx[RTWB_TXCH_NUM];
	struct rtwb_rx_ring	sc_rx[RTWB_RXCH_NUM];

	/* PHY (rtwb_phy.c) */
	struct rtwb_bb_gain_info sc_bb_gain;
};

#define DEVNAME(sc)	((sc)->sc_dev.dv_xname)

#ifdef RTWB_DEBUG
#define DPRINTF(x)	do { printf x; } while (0)
#else
#define DPRINTF(x)	do { } while (0)
#endif

/* Bitfield helpers, as in Linux <linux/bitfield.h>; mask must be constant. */
#define FIELD_GET(_m, _v)	(((_v) & (_m)) >> (__builtin_ctz(_m)))
#define FIELD_PREP(_m, _v)	(((_v) << (__builtin_ctz(_m))) & (_m))
#define FIELD_PREP_CONST(_m, _v)	FIELD_PREP(_m, _v)

/*
 * MMIO accessors, mirroring rtw89_{read,write}{8,16,32}[_set,_clr,_mask].
 */
static inline uint32_t
rtwb_read32(struct rtwb_softc *sc, uint32_t reg)
{
	return bus_space_read_4(sc->sc_st, sc->sc_sh, reg);
}

static inline uint16_t
rtwb_read16(struct rtwb_softc *sc, uint32_t reg)
{
	return bus_space_read_2(sc->sc_st, sc->sc_sh, reg);
}

static inline uint8_t
rtwb_read8(struct rtwb_softc *sc, uint32_t reg)
{
	return bus_space_read_1(sc->sc_st, sc->sc_sh, reg);
}

static inline void
rtwb_write32(struct rtwb_softc *sc, uint32_t reg, uint32_t val)
{
	bus_space_write_4(sc->sc_st, sc->sc_sh, reg, val);
}

static inline void
rtwb_write16(struct rtwb_softc *sc, uint32_t reg, uint16_t val)
{
	bus_space_write_2(sc->sc_st, sc->sc_sh, reg, val);
}

static inline void
rtwb_write8(struct rtwb_softc *sc, uint32_t reg, uint8_t val)
{
	bus_space_write_1(sc->sc_st, sc->sc_sh, reg, val);
}

static inline uint32_t
rtwb_read32_mask(struct rtwb_softc *sc, uint32_t reg, uint32_t mask)
{
	return (rtwb_read32(sc, reg) & mask) >> __builtin_ctz(mask);
}

static inline void
rtwb_write32_set(struct rtwb_softc *sc, uint32_t reg, uint32_t bits)
{
	rtwb_write32(sc, reg, rtwb_read32(sc, reg) | bits);
}

static inline void
rtwb_write32_clr(struct rtwb_softc *sc, uint32_t reg, uint32_t bits)
{
	rtwb_write32(sc, reg, rtwb_read32(sc, reg) & ~bits);
}

static inline void
rtwb_write32_mask(struct rtwb_softc *sc, uint32_t reg, uint32_t mask,
    uint32_t val)
{
	uint32_t v;

	v = rtwb_read32(sc, reg) & ~mask;
	rtwb_write32(sc, reg, v | ((val << __builtin_ctz(mask)) & mask));
}

static inline void
rtwb_write16_set(struct rtwb_softc *sc, uint32_t reg, uint16_t bits)
{
	rtwb_write16(sc, reg, rtwb_read16(sc, reg) | bits);
}

static inline void
rtwb_write16_clr(struct rtwb_softc *sc, uint32_t reg, uint16_t bits)
{
	rtwb_write16(sc, reg, rtwb_read16(sc, reg) & ~bits);
}

static inline void
rtwb_write16_mask(struct rtwb_softc *sc, uint32_t reg, uint16_t mask,
    uint16_t val)
{
	uint16_t v;

	v = rtwb_read16(sc, reg) & ~mask;
	rtwb_write16(sc, reg, v | ((val << __builtin_ctz(mask)) & mask));
}

static inline void
rtwb_write8_mask(struct rtwb_softc *sc, uint32_t reg, uint8_t mask,
    uint8_t val)
{
	uint8_t v;

	v = rtwb_read8(sc, reg) & ~mask;
	rtwb_write8(sc, reg, v | ((val << __builtin_ctz(mask)) & mask));
}

static inline void
rtwb_write8_set(struct rtwb_softc *sc, uint32_t reg, uint8_t bits)
{
	rtwb_write8(sc, reg, rtwb_read8(sc, reg) | bits);
}

static inline void
rtwb_write8_clr(struct rtwb_softc *sc, uint32_t reg, uint8_t bits)
{
	rtwb_write8(sc, reg, rtwb_read8(sc, reg) & ~bits);
}

/*
 * PHY register accessors (rtw89_phy_{read,write}32*): baseband registers
 * are addressed relative to the PHY CR base.
 */
static inline uint32_t
rtwb_phy_read32(struct rtwb_softc *sc, uint32_t addr)
{
	return rtwb_read32(sc, addr + RTWB_PHY_CR_BASE);
}

static inline uint32_t
rtwb_phy_read32_mask(struct rtwb_softc *sc, uint32_t addr, uint32_t mask)
{
	return rtwb_read32_mask(sc, addr + RTWB_PHY_CR_BASE, mask);
}

static inline void
rtwb_phy_write32(struct rtwb_softc *sc, uint32_t addr, uint32_t data)
{
	rtwb_write32(sc, addr + RTWB_PHY_CR_BASE, data);
}

static inline void
rtwb_phy_write32_set(struct rtwb_softc *sc, uint32_t addr, uint32_t bits)
{
	rtwb_write32_set(sc, addr + RTWB_PHY_CR_BASE, bits);
}

static inline void
rtwb_phy_write32_clr(struct rtwb_softc *sc, uint32_t addr, uint32_t bits)
{
	rtwb_write32_clr(sc, addr + RTWB_PHY_CR_BASE, bits);
}

static inline void
rtwb_phy_write32_mask(struct rtwb_softc *sc, uint32_t addr, uint32_t mask,
    uint32_t data)
{
	rtwb_write32_mask(sc, addr + RTWB_PHY_CR_BASE, mask, data);
}

/* rtwb_mac.c */
int	rtwb_poll32(struct rtwb_softc *, uint32_t, uint32_t, uint32_t, int,
	    int, uint32_t *);
void	rtwb_read_chip_ver(struct rtwb_softc *);
int	rtwb_write_xtal_si(struct rtwb_softc *, uint8_t, uint8_t, uint8_t);
int	rtwb_read_xtal_si(struct rtwb_softc *, uint8_t, uint8_t *);
int	rtwb_mac_pwr_on(struct rtwb_softc *);
void	rtwb_mac_pwr_off(struct rtwb_softc *);

int	rtwb_mac_partial_init(struct rtwb_softc *);
int	rtwb_mac_init(struct rtwb_softc *);
void	rtwb_mac_disable_cpu(struct rtwb_softc *);
int	rtwb_mac_enable_cpu(struct rtwb_softc *, uint8_t, int);
int	rtwb_mac_fwdl_check_path_ready(struct rtwb_softc *, int);
int	rtwb_mac_reset_bb_rf(struct rtwb_softc *);
int	rtwb_mac_txpwr_write32(struct rtwb_softc *, uint32_t, uint32_t);

/* rtwb_pci.c */
int	rtwb_pci_alloc(struct rtwb_softc *);
int	rtwb_pci_mac_pre_init(struct rtwb_softc *);
void	rtwb_pci_mac_pre_deinit(struct rtwb_softc *);
int	rtwb_pci_mac_post_init(struct rtwb_softc *);
int	rtwb_pci_h2c_tx(struct rtwb_softc *, const void *, size_t, int);

/* rtwb_fw.c */
int	rtwb_fw_load(struct rtwb_softc *);
int	rtwb_fw_download(struct rtwb_softc *);
int	rtwb_fw_setup_phycap(struct rtwb_softc *);
int	rtwb_fw_h2c_send(struct rtwb_softc *, uint8_t, uint8_t, uint8_t, int,
	    int, const void *, size_t);
int	rtwb_fw_h2c_set_ofld_cfg(struct rtwb_softc *);
int	rtwb_fw_h2c_rf_reg(struct rtwb_softc *, const struct rtwb_rf_reg_info *,
	    uint16_t, uint8_t);

/* rtwb_phy.c */
uint32_t rtwb_phy_read_rf_v1(struct rtwb_softc *, int, uint32_t, uint32_t);
int	rtwb_phy_write_rf_v1(struct rtwb_softc *, int, uint32_t, uint32_t,
	    uint32_t);
int	rtwb_phy_init_bb_reg(struct rtwb_softc *);
int	rtwb_phy_init_rf_reg(struct rtwb_softc *);

/* rtwb_efuse.c */
int	rtwb_efuse_read_fw_secure(struct rtwb_softc *);
int	rtwb_efuse_parse(struct rtwb_softc *);

#endif /* _IF_RTWBVAR_H_ */
