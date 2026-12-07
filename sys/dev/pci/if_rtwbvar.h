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

/* Chip cut versions (R_AX_SYS_CFG1 B_AX_CHIP_VER_MASK). */
#define RTWB_CHIP_CAV		0
#define RTWB_CHIP_CBV		1

struct rtwb_efuse {
	int		valid;		/* autoload succeeded */
	int		power_k_valid;	/* always 0 on this chip generation */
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
rtwb_write8_set(struct rtwb_softc *sc, uint32_t reg, uint8_t bits)
{
	rtwb_write8(sc, reg, rtwb_read8(sc, reg) | bits);
}

static inline void
rtwb_write8_clr(struct rtwb_softc *sc, uint32_t reg, uint8_t bits)
{
	rtwb_write8(sc, reg, rtwb_read8(sc, reg) & ~bits);
}

/* rtwb_mac.c */
int	rtwb_poll32(struct rtwb_softc *, uint32_t, uint32_t, uint32_t, int,
	    int, uint32_t *);
void	rtwb_read_chip_ver(struct rtwb_softc *);
int	rtwb_write_xtal_si(struct rtwb_softc *, uint8_t, uint8_t, uint8_t);
int	rtwb_read_xtal_si(struct rtwb_softc *, uint8_t, uint8_t *);
int	rtwb_mac_pwr_on(struct rtwb_softc *);
void	rtwb_mac_pwr_off(struct rtwb_softc *);

/* rtwb_efuse.c */
int	rtwb_efuse_read_fw_secure(struct rtwb_softc *);
int	rtwb_efuse_parse(struct rtwb_softc *);

#endif /* _IF_RTWBVAR_H_ */
